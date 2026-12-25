/*
 * OpenGL render back end for the NV2A pushbuffer executor.
 *
 * A port of nv2a_d3d11_backend.c (stefredcore's Direct3D 11 back end) to
 * OpenGL 4.1 core, the profile both macOS and Mesa (nouveau, on the Switch's
 * Tegra X1) offer: GLSL 410, no compute shaders, no SSBOs, no buffer storage,
 * no glClipControl. Same contract (nv2a_backend.h), same behaviour, same
 * structure; where a function here has a twin there, the two keep in step.
 *
 * The executor (xboxrecomp src/kernel/nv2a_pb_exec.c) decodes the title's GPU
 * work and, by default, rasterises it on the CPU. That is what holds 3D scenes
 * to a few frames per second -- on the Switch's A57s, to none worth playing.
 * Registered with nv2a_backend_register(), this file draws the same triangles
 * on the host GPU instead, with the register combiners as a pixel shader and
 * the title's vertex programs as vertex shaders (NV2A_BACKEND_CAP_PROGRAM).
 *
 * Coherence with guest memory is kept at surface granularity rather than per
 * draw. A colour surface lives in a texture attached to a framebuffer object
 * while it is the one being drawn; when the title moves to another surface,
 * and at every flip, it is copied back to guest memory. When a surface becomes
 * current again it is uploaded from guest memory first. So the window (which
 * shows guest memory), render-to-texture (textures are decoded from guest
 * memory) and anything the CPU writes into a surface all see what they would
 * without this back end.
 *
 * Surfaces are kept the right way up: surface row y is row y of its texture,
 * and so of guest memory, of glReadPixels and of glTexSubImage2D. The vertex
 * shaders map surface row 0 to clip y = -1 (the bottom of GL's window), the
 * opposite of D3D, and the scissor takes surface rows as they are. Depth is
 * D3D's [0, 1] written as GL's [-w, w] (z * 2 - w), with depth clamping for
 * D3D's DepthClipEnable = FALSE.
 *
 * The context comes from the platform glue (nightfire.h): nf_gl_init() makes
 * one current on the NV2A thread the first time this file draws, and on any
 * platform but macOS -- whose OpenGL.framework exports the 4.1 core profile --
 * nf_gl_proc() loads every entry point. If either fails, or a shader does not
 * build, the back end unregisters itself and the CPU rasteriser draws from the
 * next batch on. Where the platform gives the context a window (the Switch,
 * nf_gl_window), the back end also shows each flipped frame there itself,
 * with the overlay (be_present); on macOS the SDL window shows guest memory.
 * Linked programs are kept on disk between runs (build, the program cache).
 *
 * Left out of the D3D11 file, which drew for a Windows window:
 *   - RECOMP_GPUBE_SCALE / _SIZE / _SCALE_X and RECOMP_GPUBE_NO_AA (drawing
 *     above the title's resolution): the large surface only ever reached the
 *     screen through xbox_FramebufferWindowSetGpu's shared DXGI texture; here
 *     the window shows guest memory, which is at the title's size whatever is
 *     drawn. Everything is drawn at the title's size.
 *   - Wider than 16:9, and the menu boxes the title gives for it
 *     (nf_backend_menu_box): RECOMP_DISPLAY_ASPECT=16:9 is the only other
 *     shape here, and hud_wide.h finds a menu by its frame.
 *   - RECOMP_GPUBE_ANISO, also the enhanced game's, and an extension in 4.1.
 *   - RECOMP_GPUBE_VSH_CHECK, which ran the vertex programs in a compute
 *     shader to compare them with the CPU interpreter.
 *   - The shader_cache\ folder of compiled HLSL: here the driver's own
 *     program binaries are kept instead, where it offers a format (Mesa
 *     does, macOS does not).
 *   - Blend constants: D3D could only offer the constant colour for both
 *     GL_CONSTANT_COLOR and GL_CONSTANT_ALPHA; GL takes the title's factor as
 *     it is.
 *
 * Everything runs on the NV2A poll thread, one call at a time.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* glibc declares dladdr/Dl_info (RECOMP_GPUBE_WATCH) only under it */
#endif
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef __APPLE__
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#else
#include <GL/glcorearb.h>       /* no prototypes: loaded through nf_gl_proc */
#endif

#include "nightfire.h"
#ifndef NIGHTFIRE_DRIVING
#include "hud_wide.h"
#endif
#include "nv2a_backend.h"
#include "nv2a_vsh_interp.h"  /* the interpreter the GPU programs transcribe */
#include "d3d8_swizzle.h"     /* the executor's own swizzle, expand and DXT helpers */

/* A toolkit without swizzled-surface fields or the shadow mode: every surface
 * is linear and there is no comparison. */
#ifdef NV2A_BACKEND_SURFACE_SWIZZLE
#define SURF_SWZ(s)   ((s)->swizzled != 0)
#define SURF_SWZ_W(s) ((s)->swz_w)
#define SURF_SWZ_H(s) ((s)->swz_h)
#else
#define SURF_SWZ(s)   0
#define SURF_SWZ_W(s) 0u
#define SURF_SWZ_H(s) 0u
#endif
#ifndef NV2A_BACKEND_HAS_SHADOW
#define nv2a_backend_shadow() 0
#endif

extern ptrdiff_t g_xbox_mem_offset;
#define GUEST(va) ((uint8_t *)g_xbox_mem_offset + (uint32_t)(va))

/* ---- GL entry points ---------------------------------------------------- */

/* Every GL function this file calls. macOS links them from OpenGL.framework;
 * elsewhere each is a pointer filled by nf_gl_proc (gl_load). */
#define GL_FUNCS(X) \
    X(glGetString, PFNGLGETSTRINGPROC) \
    X(glGetIntegerv, PFNGLGETINTEGERVPROC) \
    X(glGetError, PFNGLGETERRORPROC) \
    X(glEnable, PFNGLENABLEPROC) \
    X(glDisable, PFNGLDISABLEPROC) \
    X(glViewport, PFNGLVIEWPORTPROC) \
    X(glScissor, PFNGLSCISSORPROC) \
    X(glColorMask, PFNGLCOLORMASKPROC) \
    X(glDepthMask, PFNGLDEPTHMASKPROC) \
    X(glDepthFunc, PFNGLDEPTHFUNCPROC) \
    X(glStencilMask, PFNGLSTENCILMASKPROC) \
    X(glStencilFunc, PFNGLSTENCILFUNCPROC) \
    X(glStencilOp, PFNGLSTENCILOPPROC) \
    X(glBlendFunc, PFNGLBLENDFUNCPROC) \
    X(glBlendEquation, PFNGLBLENDEQUATIONPROC) \
    X(glBlendColor, PFNGLBLENDCOLORPROC) \
    X(glPolygonOffset, PFNGLPOLYGONOFFSETPROC) \
    X(glPixelStorei, PFNGLPIXELSTOREIPROC) \
    X(glReadPixels, PFNGLREADPIXELSPROC) \
    X(glClearBufferfv, PFNGLCLEARBUFFERFVPROC) \
    X(glClearBufferiv, PFNGLCLEARBUFFERIVPROC) \
    X(glClearBufferfi, PFNGLCLEARBUFFERFIPROC) \
    X(glGenTextures, PFNGLGENTEXTURESPROC) \
    X(glDeleteTextures, PFNGLDELETETEXTURESPROC) \
    X(glBindTexture, PFNGLBINDTEXTUREPROC) \
    X(glActiveTexture, PFNGLACTIVETEXTUREPROC) \
    X(glTexImage2D, PFNGLTEXIMAGE2DPROC) \
    X(glTexSubImage2D, PFNGLTEXSUBIMAGE2DPROC) \
    X(glTexParameteri, PFNGLTEXPARAMETERIPROC) \
    X(glGenSamplers, PFNGLGENSAMPLERSPROC) \
    X(glBindSampler, PFNGLBINDSAMPLERPROC) \
    X(glSamplerParameteri, PFNGLSAMPLERPARAMETERIPROC) \
    X(glSamplerParameterf, PFNGLSAMPLERPARAMETERFPROC) \
    X(glGenFramebuffers, PFNGLGENFRAMEBUFFERSPROC) \
    X(glBindFramebuffer, PFNGLBINDFRAMEBUFFERPROC) \
    X(glFramebufferTexture2D, PFNGLFRAMEBUFFERTEXTURE2DPROC) \
    X(glFramebufferRenderbuffer, PFNGLFRAMEBUFFERRENDERBUFFERPROC) \
    X(glCheckFramebufferStatus, PFNGLCHECKFRAMEBUFFERSTATUSPROC) \
    X(glGenRenderbuffers, PFNGLGENRENDERBUFFERSPROC) \
    X(glDeleteRenderbuffers, PFNGLDELETERENDERBUFFERSPROC) \
    X(glBindRenderbuffer, PFNGLBINDRENDERBUFFERPROC) \
    X(glRenderbufferStorage, PFNGLRENDERBUFFERSTORAGEPROC) \
    X(glGenBuffers, PFNGLGENBUFFERSPROC) \
    X(glDeleteBuffers, PFNGLDELETEBUFFERSPROC) \
    X(glBindBuffer, PFNGLBINDBUFFERPROC) \
    X(glBindBufferRange, PFNGLBINDBUFFERRANGEPROC) \
    X(glBufferData, PFNGLBUFFERDATAPROC) \
    X(glBufferSubData, PFNGLBUFFERSUBDATAPROC) \
    X(glMapBufferRange, PFNGLMAPBUFFERRANGEPROC) \
    X(glUnmapBuffer, PFNGLUNMAPBUFFERPROC) \
    X(glGenVertexArrays, PFNGLGENVERTEXARRAYSPROC) \
    X(glBindVertexArray, PFNGLBINDVERTEXARRAYPROC) \
    X(glEnableVertexAttribArray, PFNGLENABLEVERTEXATTRIBARRAYPROC) \
    X(glDisableVertexAttribArray, PFNGLDISABLEVERTEXATTRIBARRAYPROC) \
    X(glVertexAttribPointer, PFNGLVERTEXATTRIBPOINTERPROC) \
    X(glCreateShader, PFNGLCREATESHADERPROC) \
    X(glShaderSource, PFNGLSHADERSOURCEPROC) \
    X(glCompileShader, PFNGLCOMPILESHADERPROC) \
    X(glGetShaderiv, PFNGLGETSHADERIVPROC) \
    X(glGetShaderInfoLog, PFNGLGETSHADERINFOLOGPROC) \
    X(glDeleteShader, PFNGLDELETESHADERPROC) \
    X(glCreateProgram, PFNGLCREATEPROGRAMPROC) \
    X(glAttachShader, PFNGLATTACHSHADERPROC) \
    X(glLinkProgram, PFNGLLINKPROGRAMPROC) \
    X(glGetProgramiv, PFNGLGETPROGRAMIVPROC) \
    X(glGetProgramInfoLog, PFNGLGETPROGRAMINFOLOGPROC) \
    X(glDeleteProgram, PFNGLDELETEPROGRAMPROC) \
    X(glUseProgram, PFNGLUSEPROGRAMPROC) \
    X(glGetUniformLocation, PFNGLGETUNIFORMLOCATIONPROC) \
    X(glGetUniformBlockIndex, PFNGLGETUNIFORMBLOCKINDEXPROC) \
    X(glUniformBlockBinding, PFNGLUNIFORMBLOCKBINDINGPROC) \
    X(glUniform1i, PFNGLUNIFORM1IPROC) \
    X(glUniform1ui, PFNGLUNIFORM1UIPROC) \
    X(glUniform4ui, PFNGLUNIFORM4UIPROC) \
    X(glUniform4f, PFNGLUNIFORM4FPROC) \
    X(glProgramParameteri, PFNGLPROGRAMPARAMETERIPROC) \
    X(glProgramBinary, PFNGLPROGRAMBINARYPROC) \
    X(glGetProgramBinary, PFNGLGETPROGRAMBINARYPROC) \
    X(glDrawArrays, PFNGLDRAWARRAYSPROC) \
    X(glDrawElementsBaseVertex, PFNGLDRAWELEMENTSBASEVERTEXPROC) \
    X(glDrawArraysInstanced, PFNGLDRAWARRAYSINSTANCEDPROC) \
    X(glVertexAttribDivisor, PFNGLVERTEXATTRIBDIVISORPROC) \
    X(glGenQueries, PFNGLGENQUERIESPROC) \
    X(glBeginQuery, PFNGLBEGINQUERYPROC) \
    X(glEndQuery, PFNGLENDQUERYPROC) \
    X(glGetQueryObjectiv, PFNGLGETQUERYOBJECTIVPROC) \
    X(glGetQueryObjectui64v, PFNGLGETQUERYOBJECTUI64VPROC) \
    X(glProgramUniform1i, PFNGLPROGRAMUNIFORM1IPROC) \
    X(glGenProgramPipelines, PFNGLGENPROGRAMPIPELINESPROC) \
    X(glBindProgramPipeline, PFNGLBINDPROGRAMPIPELINEPROC) \
    X(glUseProgramStages, PFNGLUSEPROGRAMSTAGESPROC) \
    X(glDetachShader, PFNGLDETACHSHADERPROC) \
    X(glFinish, PFNGLFINISHPROC)

static void glog(const char *fmt, ...);

#ifdef __APPLE__
static int gl_load(void) { return 1; }
#else
#define GL_DECL(name, type) static type name;
GL_FUNCS(GL_DECL)
#undef GL_DECL

static int gl_load(void)
{
    int ok = 1;
#define GL_LOAD(name, type) \
    if (!(name = (type)nf_gl_proc(#name))) { \
        glog("[GPUBE] no %s\n", #name); \
        ok = 0; \
    }
    GL_FUNCS(GL_LOAD)
#undef GL_LOAD
    return ok;
}
#endif

/* RECOMP_GPUBE_CHECK=1: glGetError after every clear, draw, flip and sync,
 * the first 50 logged with where they were seen; every [GPUBE] line goes out
 * at once (glog), and each new texture is logged, so the last lines before
 * the process dies are in the log. */
static int check_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_CHECK");
        on = e && e[0] && e[0] != '0';
    }
    return on;
}

static void glog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (check_on()) {
        fflush(stdout);
        fflush(stderr);
    }
}

static void gl_check(const char *where)
{
    static int shown;
    GLenum e;
    if (!check_on())
        return;
    while ((e = glGetError()) != GL_NO_ERROR)
        if (shown++ < 50)
            glog("[GPUBE] GL error %04X at %s\n", e, where);
}

/* RECOMP_GPUBE_TIMING=1: once a second, where the frames of that second
 * went (tm_report). Counted always, cheap; logged only when asked. */
typedef struct {
    uint32_t frames, draws, clears, switches, syncs, forced, snapshots, dropped, vtx, skipped;
    uint32_t aliased;
    uint32_t reads, uploads, decodes, wraps, maps;
    uint64_t read_bytes, map_bytes;
    double   read_ms, upload_ms, decode_ms, present_ms, swap_ms, in_ms, gpu_ms, wrap_ms;
    uint32_t gpu_frames;
} Timing;
static Timing s_tm;
static double s_tm_t0;

static double texstat_now_ms(void);

static int timing_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_TIMING");
        on = e && e[0] && e[0] != '0';
    }
    return on;
}

/* On the Switch a GL_TIME_ELAPSED query is the wall time between its two ends,
 * the GPU's idle waits included, so one over a whole frame says nothing: the
 * GPU time comes from the passes' queries only (RECOMP_GPUBE_TIMING=2). Mesa
 * returns raw timer ticks, 384 to 625 ns (deko3d.h, dkTimestampToNs). */
#ifdef __SWITCH__
#define TM_WALL 1
#define TM_NS(t) ((t) * 625 / 384)
#else
#define TM_WALL 0
#define TM_NS(t) (t)
#endif

/* GPU time of each frame, from flip to flip: a GL_TIME_ELAPSED query per
 * frame, read back a few frames later so that reading never waits. */
#define TM_Q 8
static GLuint s_tm_q[TM_Q];
static uint32_t s_tm_qn, s_tm_qdone;
static int s_tm_qopen;

static int td_on(void);

static void tm_gpu_frame(void)
{
    if (!timing_on())
        return;
    if (td_on()) {                      /* the passes' queries instead */
        s_tm.gpu_frames++;
        return;
    }
    if (TM_WALL)
        return;
    if (!s_tm_q[0])
        glGenQueries(TM_Q, s_tm_q);
    if (s_tm_qopen) {
        glEndQuery(GL_TIME_ELAPSED);
        s_tm_qopen = 0;
        s_tm_qn++;
    }
    while (s_tm_qdone < s_tm_qn) {
        GLint ready = 0;
        GLuint64 ns = 0;
        GLuint q = s_tm_q[s_tm_qdone % TM_Q];
        if (s_tm_qn - s_tm_qdone < TM_Q) {
            glGetQueryObjectiv(q, GL_QUERY_RESULT_AVAILABLE, &ready);
            if (!ready)
                break;
        }
        glGetQueryObjectui64v(q, GL_QUERY_RESULT, &ns);   /* waits only when all are busy */
        s_tm.gpu_ms += (double)ns / 1e6;
        s_tm.gpu_frames++;
        s_tm_qdone++;
    }
    glBeginQuery(GL_TIME_ELAPSED, s_tm_q[s_tm_qn % TM_Q]);
    s_tm_qopen = 1;
}

static void td_collect(int report, uint32_t frames);

static void tm_report(void)
{
    double now = texstat_now_ms(), wall;
    Timing *t = &s_tm;
    char gpu[32] = "not measured";
    uint32_t f;

    if (!timing_on())
        return;
    if (!s_tm_t0)
        s_tm_t0 = now;
    if (now - s_tm_t0 < 1000.0) {
        td_collect(0, 0);
        return;
    }
    wall = now - s_tm_t0;
    f = t->frames ? t->frames : 1;
    td_collect(1, t->frames);
    if (t->gpu_frames)
        snprintf(gpu, sizeof gpu, "%.1f ms/frame", t->gpu_ms / t->gpu_frames);
    glog("[GPUBE-TIME] %u frames in %.0f ms (%.1f ms/frame): back end %.1f ms/frame, of which "
         "waiting on GL %.1f (readback %.1f, swap %.1f); GPU %s | per frame: "
         "%.1f draws (%.1f left out, %.1f filters copied), %.1f clears, %.1f surface switches, "
         "%.1f syncs; readbacks %.1f "
         "(%.0f KB, %.1f ms; %.1f at once for a texture, %.1f for vertices, %.1f dropped for a "
         "CPU write), "
         "target copies %.1f, uploads %.1f (%.1f ms), texture decodes %.1f (%.1f ms), "
         "present %.1f ms, buffers orphaned %.1f (%.1f ms), mapped %.0f (%.0f KB)\n",
         t->frames, wall, wall / f, t->in_ms / f, (t->read_ms + t->swap_ms) / f,
         t->read_ms / f, t->swap_ms / f, gpu,
         (double)t->draws / f, (double)t->skipped / f, (double)t->aliased / f,
         (double)t->clears / f, (double)t->switches / f,
         (double)t->syncs / f, (double)t->reads / f, (double)t->read_bytes / 1024.0 / f,
         t->read_ms / f, (double)t->forced / f, (double)t->vtx / f, (double)t->dropped / f,
         (double)t->snapshots / f,
         (double)t->uploads / f, t->upload_ms / f, (double)t->decodes / f,
         t->decode_ms / f, t->present_ms / f, (double)t->wraps / f, t->wrap_ms / f,
         (double)t->maps / f, (double)t->map_bytes / 1024.0 / f);
    memset(t, 0, sizeof *t);
    s_tm_t0 = now;
}

/* RECOMP_GPUBE_TIMING=2: also the GPU time of each kind of pass, once a
 * second (td_collect): every draw, clear, copy, readback and upload in a
 * GL_TIME_ELAPSED query of its own (macOS moves GL_TIMESTAMP only between
 * command buffers), read back a few frames later, summed by what it drew
 * into and how; the frame's own query is off then, its GPU time the sum.
 * The queries cost time of their own: compare kinds, not totals. On the
 * Switch a readback's query stays open until the next submission, whatever
 * the CPU does before it: listed, not summed. Draws of a quad (6 indices, 4
 * vertices, or 6 vertices) are counted apart from meshes: the full-screen
 * passes are among them. */
#define TD_Q 8192               /* query pairs in flight; power of two */
static GLuint   s_td_q[TD_Q][2];
static uint8_t  s_td_cat[TD_Q];
static uint32_t s_td_in, s_td_out;
static int      s_td_open = -1;
typedef struct { char name[64]; double ms; uint32_t n; } TdCat;
static TdCat    s_td[128];
static int      s_ntd;

static int td_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_TIMING");
        on = e && e[0] == '2';
    }
    return on;
}

static int td_cat(const char *name)
{
    int i;
    for (i = 0; i < s_ntd; i++)
        if (!strcmp(s_td[i].name, name))
            return i;
    if (s_ntd == 128)
        return 127;
    snprintf(s_td[s_ntd].name, sizeof s_td[s_ntd].name, "%s", name);
    return s_ntd++;
}

static void td_begin(const char *name)
{
    uint32_t k;
    if (!td_on() || s_td_in - s_td_out >= TD_Q)
        return;
    k = s_td_in % TD_Q;
    if (!s_td_q[0][0])
        glGenQueries(TD_Q * 2, &s_td_q[0][0]);
    s_td_cat[k] = (uint8_t)td_cat(name);
    glBeginQuery(GL_TIME_ELAPSED, s_td_q[k][0]);
    s_td_open = (int)k;
}

static void td_end(void)
{
    if (s_td_open < 0)
        return;
    glEndQuery(GL_TIME_ELAPSED);
    s_td_open = -1;
    s_td_in++;
}

/* The pairs the GPU has finished, into their kinds; logged once a second. */
static void td_collect(int report, uint32_t frames)
{
    int i;
    while (s_td_out < s_td_in) {
        uint32_t k = s_td_out % TD_Q;
        GLint ready = 0;
        GLuint64 ns = 0;
        glGetQueryObjectiv(s_td_q[k][0], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (!ready)
            break;
        glGetQueryObjectui64v(s_td_q[k][0], GL_QUERY_RESULT, &ns);
        ns = TM_NS(ns);
        s_td[s_td_cat[k]].ms += (double)ns / 1e6;
        if (!TM_WALL || strncmp(s_td[s_td_cat[k]].name, "readback", 8))
            s_tm.gpu_ms += (double)ns / 1e6;
        s_td[s_td_cat[k]].n++;
        s_td_out++;
    }
    if (!report || !frames)
        return;
    for (i = 0; i < s_ntd; i++) {
        int j, best = i;
        for (j = i + 1; j < s_ntd; j++)
            if (s_td[j].ms > s_td[best].ms)
                best = j;
        if (best != i) {
            TdCat t = s_td[i];
            s_td[i] = s_td[best];
            s_td[best] = t;
        }
    }
    for (i = 0; i < s_ntd; i++)
        if (s_td[i].n)
            glog("[GPUBE-PASS] %-44s %6.1f per frame %7.3f ms per frame\n", s_td[i].name,
                 (double)s_td[i].n / frames, s_td[i].ms / frames);
    for (i = 0; i < s_ntd; i++)
        s_td[i].ms = 0, s_td[i].n = 0;
}

/* RECOMP_GPUBE_SAFE=<comma list>|all: leave out what a GL driver may lack or
 * get wrong, one feature at a time, to find which one does.
 *   565       16-bit surfaces drawn in RGBA8, not R5G6B5
 *   unsync    buffers filled with glBufferSubData, not unsynchronised maps
 *   pbo       surfaces read back with a synchronous glReadPixels
 *   bgra      vertex colours swapped to RGBA on the CPU, not GL_BGRA arrays
 *   vsh       vertex programs on the CPU (NV2A_BACKEND_CAP_PROGRAM off)
 *   rc        no register combiners: stage 0 times the diffuse colour (and vsh)
 *   clamp     no GL_DEPTH_CLAMP
 *   seamless  no GL_TEXTURE_CUBE_MAP_SEAMLESS
 *   relayout  swizzle relayout on the CPU (RECOMP_GPUBE_GPU_RELAYOUT=0)
 *   points    points made into squares on the CPU (NV2A_BACKEND_CAP_POINTS off)
 *   vtex      a surface read as vertex data goes through guest memory
 *   rt16      a 16-bit surface read as a texture goes through guest memory
 *   ring      streaming buffers of 8 MB, not RING_BYTES
 *   hash      a surface's memory hashed at every use, not once a sync
 *   map       a program draw's data put whole, with a map for each piece
 *   format    a program draw's vertex arrays pointed at its vertices each time
 * YUY2 and the other formats fast_decode does not list are decoded on the
 * CPU (nv2a_backend_decode_texture) in any case. */
enum { SAFE_565 = 1, SAFE_UNSYNC = 2, SAFE_PBO = 4, SAFE_BGRA = 8, SAFE_VSH = 16,
       SAFE_RC = 32, SAFE_CLAMP = 64, SAFE_SEAMLESS = 128, SAFE_RELAYOUT = 256,
       SAFE_POINTS = 512, SAFE_VTEX = 1024, SAFE_RT16 = 2048, SAFE_RING = 4096,
       SAFE_HASH = 8192, SAFE_MAP = 16384, SAFE_FORMAT = 32768 };

static uint32_t safe(uint32_t what)
{
    static const struct { const char *name; uint32_t bit; } k[] = {
        { "565", SAFE_565 }, { "unsync", SAFE_UNSYNC }, { "pbo", SAFE_PBO },
        { "bgra", SAFE_BGRA }, { "vsh", SAFE_VSH }, { "rc", SAFE_RC | SAFE_VSH },
        { "clamp", SAFE_CLAMP }, { "seamless", SAFE_SEAMLESS },
        { "relayout", SAFE_RELAYOUT }, { "points", SAFE_POINTS },
        { "vtex", SAFE_VTEX }, { "rt16", SAFE_RT16 }, { "ring", SAFE_RING },
        { "hash", SAFE_HASH }, { "map", SAFE_MAP }, { "format", SAFE_FORMAT },
        { "all", ~0u },
    };
    static int read;
    static uint32_t on;
    if (!read) {
        const char *e = getenv("RECOMP_GPUBE_SAFE"), *p = e;
        size_t i, n;
        read = 1;
        while (p && *p) {
            n = strcspn(p, ", ");
            for (i = 0; i < sizeof k / sizeof k[0]; i++)
                if (strlen(k[i].name) == n && !strncmp(p, k[i].name, n))
                    on |= k[i].bit;
            p += n;
            while (*p == ',' || *p == ' ')
                p++;
        }
        if (on) {
            glog("[GPUBE] safe mode:");
            for (i = 0; i + 1 < sizeof k / sizeof k[0]; i++)
                if ((on & k[i].bit) == k[i].bit)
                    glog(" %s", k[i].name);
            glog("\n");
        }
    }
    return on & what;
}

/* ---- Shaders ------------------------------------------------------------ */

static GLuint s_vs_simple, s_fs_simple[4];  /* TEX x WBUF: tex, col, tex W, col W */
static GLuint s_vs_full, s_fs_uber[3];      /* the general full pixel shader, WBUF 0-2 */
static GLuint s_vao, s_fbo, s_rfbo;
static GLint  s_ub_align = 256;
static int    s_565;                    /* GL_RGB565 is colour-renderable here */
static int    s_failed, s_ready;
static uint32_t s_frame = 1;

/* Uniform block bindings and texture units, the same for every program. */
enum { UB_C = 0, UB_F = 1, UB_P = 2 };
#define UNIT_SCRATCH 15                 /* uploads; no program samples it */
#define UNIT_STREAM 8                   /* a surface read as vertex data */

static const char s_glsl_head[] = "#version 410 core\n";

static const char s_glsl_c[] =
"layout(std140) uniform UC {\n"
"  vec4 vp;   /* 2/w, 2/h, 1/zscale, 0 */\n"
"  vec4 tx;   /* 1/tex_w, 1/tex_h, alpha_ref (0..255), alpha_func (0..7) */\n"
"  vec4 wd;   /* W-buffer: clip min, 1/(clip max - clip min) */\n"
"};\n";

/* The alpha test (alpha_test_pass in nv2a_pb_exec.c): alpha in 0..255
 * against SET_ALPHA_REF by SET_ALPHA_FUNC (tx.w, 7 when off). */
static const char s_glsl_atest[] =
"bool apass(float a) {\n"
"  int f = int(tx.w); float v = floor(clamp(a, 0.0, 1.0) * 255.0 + 0.5), r = tx.z;\n"
"  if (f == 0) return false;\n"
"  if (f == 1) return v < r;\n"
"  if (f == 2) return v == r;\n"
"  if (f == 3) return v <= r;\n"
"  if (f == 4) return v > r;\n"
"  if (f == 5) return v != r;\n"
"  if (f == 6) return v >= r;\n"
"  return true;\n"
"}\n";

static const char s_glsl_vs[] =
"layout(location = 0) in vec3 a_p; layout(location = 1) in float a_rhw;\n"
"layout(location = 2) in vec4 a_c; layout(location = 3) in vec2 a_uv;\n"
"out gl_PerVertex { vec4 gl_Position; };\n"
"layout(location = 0) out vec4 v_c; layout(location = 1) out vec2 v_uv;\n"
"layout(location = 2) noperspective out float v_rw;\n"
"void main() {\n"
"  float w = 1.0 / max(a_rhw, 1e-20);\n"
"  float x = a_p.x * vp.x - 1.0, y = a_p.y * vp.y - 1.0, z = clamp(a_p.z * vp.z, 0.0, 1.0);\n"
"  gl_Position = vec4(x * w, y * w, (z * 2.0 - 1.0) * w, w);\n"
"  v_c = a_c; v_uv = a_uv * tx.xy; v_rw = a_rhw;\n"
"}\n";

/* 1/w is linear across the screen, so interpolated without perspective it
 * gives each pixel its own w (wbuf_on). TEX and WBUF select the variant. */
static const char s_glsl_fs[] =
"layout(location = 0) in vec4 v_c; layout(location = 1) in vec2 v_uv;\n"
"layout(location = 2) noperspective in float v_rw;\n"
"uniform sampler2D t0;\n"
"layout(location = 0) out vec4 o_c;\n"
"void main() {\n"
"#if WBUF\n"
"  gl_FragDepth = clamp((1.0 / max(v_rw, 1e-30) - wd.x) * wd.y, 0.0, 1.0);\n"
"#endif\n"
"#if TEX\n"
"  vec4 c = texture(t0, v_uv) * v_c;\n"
"#else\n"
"  vec4 c = v_c;\n"
"#endif\n"
"  if (!apass(c.a)) discard;\n"
"  o_c = c;\n"
"}\n";

typedef struct { float vp[4]; float tx[4]; float wd[4]; } Consts;

/* The full pixel pipeline: a line-for-line port of what the CPU rasteriser
 * does per pixel when the register combiners are in use -- xf_rows and
 * rc_stage_fetch in nv2a_pb_exec.c, nv2a_rc_eval in nv2a_combiner.c (which in
 * turn follow xemu's psh.c). Keep the two in step: when the C changes, this
 * changes the same way. CQ is the colours' and fog's interpolation
 * (persp_color); WBUF 1 takes depth from 1/w, 2 from w (draw_program). */
static const char s_glsl_f[] =
"layout(std140) uniform UF {\n"
"  uvec4 cw[8];      /* color_icw, alpha_icw, color_ocw, alpha_ocw */\n"
"  vec4  fac0[8];\n"
"  vec4  fac1[8];\n"
"  uvec4 fin;        /* final0, final1, control, stage_program */\n"
"  vec4  fc0, fc1;   /* final_c0, final_c1 */\n"
"  vec4  fogc;       /* fog colour rgb */\n"
"  uvec4 stg;        /* clip_plane_mode, stage_valid, cube mask */\n"
"  vec4  tsc[4];     /* per stage: u, v scale to [0,1] */\n"
"};\n";

static const char s_glsl_full_vs[] =
"layout(location = 0) in vec3 a_p; layout(location = 1) in float a_rhw;\n"
"layout(location = 2) in vec4 a_d0; layout(location = 3) in vec4 a_d1;\n"
"layout(location = 4) in float a_fog; layout(location = 5) in vec4 a_t0;\n"
"layout(location = 6) in vec4 a_t1; layout(location = 7) in vec4 a_t2;\n"
"layout(location = 8) in vec4 a_t3;\n"
"out gl_PerVertex { vec4 gl_Position; };\n"
"layout(location = 0) CQ out vec4 v_d0; layout(location = 1) CQ out vec4 v_d1;\n"
"layout(location = 2) CQ out float v_fog;\n"
"layout(location = 3) out vec4 v_t0; layout(location = 4) out vec4 v_t1;\n"
"layout(location = 5) out vec4 v_t2; layout(location = 6) out vec4 v_t3;\n"
"layout(location = 7) noperspective out float v_rw;\n"
"void main() {\n"
"  float w = 1.0 / max(a_rhw, 1e-20);\n"
"  float x = a_p.x * vp.x - 1.0, y = a_p.y * vp.y - 1.0, z = clamp(a_p.z * vp.z, 0.0, 1.0);\n"
"  gl_Position = vec4(x * w, y * w, (z * 2.0 - 1.0) * w, w);\n"
"  v_d0 = a_d0; v_d1 = a_d1; v_fog = a_fog;\n"
"  v_t0 = a_t0; v_t1 = a_t1; v_t2 = a_t2; v_t3 = a_t3; v_rw = a_rhw;\n"
"}\n";

/* The full pixel shader's inputs, shared by the general one below
 * (s_glsl_full_uber) and the ones made for one combiner setup (rc_glsl). */
static const char s_glsl_full_in[] =
"layout(location = 0) CQ in vec4 v_d0; layout(location = 1) CQ in vec4 v_d1;\n"
"layout(location = 2) CQ in float v_fog;\n"
"layout(location = 3) in vec4 v_t0; layout(location = 4) in vec4 v_t1;\n"
"layout(location = 5) in vec4 v_t2; layout(location = 6) in vec4 v_t3;\n"
"layout(location = 7) noperspective in float v_rw;\n"
"#if WBUF == 2\n"
"layout(location = 8) in float v_wv;\n"
"#endif\n"
"uniform sampler2D tx2[4]; uniform samplerCube txc[4];\n"
"layout(location = 0) out vec4 o_c;\n";

static const char s_glsl_full_uber[] =
"bool bit(uint v, uint n) { return ((v >> n) & 1u) != 0u; }\n"
/* sampler arrays by constant index only */
"vec4 tex2(uint s, vec2 uv) {\n"
"  if (s == 0u) return texture(tx2[0], uv); if (s == 1u) return texture(tx2[1], uv);\n"
"  if (s == 2u) return texture(tx2[2], uv); return texture(tx2[3], uv);\n"
"}\n"
"vec4 texc(uint s, vec3 c) {\n"
"  if (s == 0u) return texture(txc[0], c); if (s == 1u) return texture(txc[1], c);\n"
"  if (s == 2u) return texture(txc[2], c); return texture(txc[3], c);\n"
"}\n"
/* rc_texel: a stage with no usable texture reads 1. */
"vec4 texel2d(uint s, vec2 uv) {\n"
"  if (!bit(stg.y, s)) return vec4(1.0);\n"
"  return tex2(s, uv * tsc[s].xy);\n"
"}\n"
/* rc_stage_fetch */
"vec4 fetch(uint s, vec4 c) {\n"
"  uint mode = (fin.w >> (s * 5u)) & 0x1Fu;\n"
"  if (mode == 0u) return vec4(0.0, 0.0, 0.0, 1.0);\n"
"  if (mode == 1u || mode == 2u) { float q = c.w != 0.0 ? c.w : 1.0; return texel2d(s, c.xy / q); }\n"
"  if (mode == 3u) {\n"
"    if (!bit(stg.z, s)) return texel2d(s, c.xy);\n"
"    if (!bit(stg.y, s)) return vec4(1.0);\n"
"    return texc(s, c.xyz);\n"
"  }\n"
"  if (mode == 4u) return clamp(c, 0.0, 1.0);\n"
"  if (mode == 5u) {\n"
"    for (uint j = 0u; j < 4u; j++) {\n"
"      bool ge = bit(stg.x, s * 4u + j);\n"
"      if (ge ? c[j] >= 0.0 : c[j] < 0.0) discard;\n"
"    }\n"
"    return vec4(0.0);\n"
"  }\n"
"  return vec4(0.0);\n"
"}\n"
/* nv2a_rc_eval */
"float map_in(float x, uint b) {\n"
"  float p = max(x, 0.0); uint m = (b >> 5u) & 7u;\n"
"  if (m == 0u) return p; if (m == 1u) return 1.0 - clamp(x, 0.0, 1.0); if (m == 2u) return 2.0 * p - 1.0;\n"
"  if (m == 3u) return -2.0 * p + 1.0; if (m == 4u) return p - 0.5; if (m == 5u) return -p + 0.5;\n"
"  if (m == 6u) return x; return -x;\n"
"}\n"
"float map_out(float x, uint m) {\n"
"  if (m == 0x08u) return x - 0.5; if (m == 0x10u) return x * 2.0; if (m == 0x18u) return (x - 0.5) * 2.0;\n"
"  if (m == 0x20u) return x * 4.0; if (m == 0x30u) return x * 0.5; return x;\n"
"}\n"
"vec3 map_out3(vec3 v, uint m) {\n"
"  return clamp(vec3(map_out(v.x, m), map_out(v.y, m), map_out(v.z, m)), -1.0, 1.0);\n"
"}\n"
"vec4 R[16];\n"
/* R by constant index only: written through a dynamic index, Apple's
 * compiler kept two versions of a register apart, and the alpha test read
 * the stale one (the Driving image's mission movies vanished). */
"vec4 rd(uint i) {\n"
"  switch (i) {\n"
"    case 0u: return R[0]; case 1u: return R[1]; case 2u: return R[2]; case 3u: return R[3]; case\n"
"    4u: return R[4]; case 5u: return R[5]; case 6u: return R[6]; case 7u: return R[7]; case 8u:\n"
"    return R[8]; case 9u: return R[9]; case 10u: return R[10]; case 11u: return R[11]; case 12u:\n"
"    return R[12]; case 13u: return R[13]; case 14u: return R[14]; case 15u: return R[15];\n"
"  }\n"
"  return vec4(0.0);\n"
"}\n"
"void wrgb(uint i, vec3 v) {\n"
"  switch (i) {\n"
"    case 1u: R[1].rgb = v; break; case 2u: R[2].rgb = v; break; case 3u: R[3].rgb = v; break; case\n"
"    4u: R[4].rgb = v; break; case 5u: R[5].rgb = v; break; case 6u: R[6].rgb = v; break; case 7u:\n"
"    R[7].rgb = v; break; case 8u: R[8].rgb = v; break; case 9u: R[9].rgb = v; break; case 10u:\n"
"    R[10].rgb = v; break; case 11u: R[11].rgb = v; break; case 12u: R[12].rgb = v; break; case 13u:\n"
"    R[13].rgb = v; break; case 14u: R[14].rgb = v; break; case 15u: R[15].rgb = v; break;\n"
"  }\n"
"}\n"
"void wa(uint i, float v) {\n"
"  switch (i) {\n"
"    case 1u: R[1].a = v; break; case 2u: R[2].a = v; break; case 3u: R[3].a = v; break; case 4u:\n"
"    R[4].a = v; break; case 5u: R[5].a = v; break; case 6u: R[6].a = v; break; case 7u: R[7].a = v;\n"
"    break; case 8u: R[8].a = v; break; case 9u: R[9].a = v; break; case 10u: R[10].a = v; break;\n"
"    case 11u: R[11].a = v; break; case 12u: R[12].a = v; break; case 13u: R[13].a = v; break; case\n"
"    14u: R[14].a = v; break; case 15u: R[15].a = v; break;\n"
"  }\n"
"}\n"
"vec3 read_rgb(uint b) {\n"
"  vec4 r = rd(b & 0xFu); vec3 v = (b & 0x10u) != 0u ? r.aaa : r.rgb;\n"
"  return vec3(map_in(v.x, b), map_in(v.y, b), map_in(v.z, b));\n"
"}\n"
"float read_alpha(uint b) { vec4 r = rd(b & 0xFu); return map_in((b & 0x10u) != 0u ? r.a : r.b, b); }\n"
"vec4 ps() {\n"
"  vec4 t[4];\n"
"  t[0] = fetch(0u, v_t0); t[1] = fetch(1u, v_t1); t[2] = fetch(2u, v_t2); t[3] = fetch(3u, v_t3);\n"
"  uint n = min(fin.z & 0xFFu, 8u), flags = fin.z >> 8u;\n"
"  for (int k = 0; k < 16; k++) R[k] = vec4(0.0);\n"
"  R[3] = vec4(fogc.rgb, v_fog); R[4] = v_d0; R[5] = v_d1;\n"
"  R[8] = t[0]; R[9] = t[1]; R[10] = t[2]; R[11] = t[3];\n"
"  R[12].a = (fin.w & 0x1Fu) != 0u ? t[0].a : 1.0;\n"
"  for (uint s = 0u; s < n; s++) {\n"
"    uint icw = cw[s].x, aicw = cw[s].y, ocw = cw[s].z, aocw = cw[s].w;\n"
"    uint fl = ocw >> 12u, afl = aocw >> 12u;\n"
"    R[1] = fac0[(flags & 0x010u) != 0u ? s : 0u]; R[2] = fac1[(flags & 0x100u) != 0u ? s : 0u];\n"
"    bool mux = (flags & 1u) != 0u ? R[12].a >= 0.5 : (int(R[12].a * 255.0) & 1) != 0;\n"
"    vec3 A = read_rgb(icw >> 24u), B = read_rgb(icw >> 16u), C = read_rgb(icw >> 8u), D = read_rgb(icw);\n"
"    float aA = read_alpha(aicw >> 24u), aB = read_alpha(aicw >> 16u), aC = read_alpha(aicw >> 8u), aD = read_alpha(aicw);\n"
"    float dab = dot(A, B), dcd = dot(C, D);\n"
"    vec3 pab = (fl & 2u) != 0u ? vec3(dab) : A * B, pcd = (fl & 1u) != 0u ? vec3(dcd) : C * D;\n"
"    vec3 sum = (fl & 4u) != 0u ? (mux ? pcd : pab) : pab + pcd;\n"
"    uint mo = fl & 0x38u, amo = afl & 0x38u;\n"
"    vec3 ab = map_out3(pab, mo), cd = map_out3(pcd, mo), ms = map_out3(sum, mo);\n"
"    float apab = aA * aB, apcd = aC * aD, asum = (afl & 4u) != 0u ? (mux ? apcd : apab) : apab + apcd;\n"
"    float aab = clamp(map_out(apab, amo), -1.0, 1.0), acd = clamp(map_out(apcd, amo), -1.0, 1.0);\n"
"    float ams = clamp(map_out(asum, amo), -1.0, 1.0);\n"
"    uint d;\n"
"    d = (ocw >> 4u) & 0xFu; wrgb(d, ab); if ((fl & 0x80u) != 0u) wa(d, ab.z);\n"
"    d = ocw & 0xFu;         wrgb(d, cd); if ((fl & 0x40u) != 0u) wa(d, cd.z);\n"
"    d = (ocw >> 8u) & 0xFu; wrgb(d, ms);\n"
"    d = (aocw >> 4u) & 0xFu; wa(d, aab);\n"
"    d = aocw & 0xFu;         wa(d, acd);\n"
"    d = (aocw >> 8u) & 0xFu; wa(d, ams);\n"
"    R[0] = vec4(0.0);\n"
"  }\n"
"  vec4 o;\n"
"  if (fin.x != 0u || fin.y != 0u) {\n"
"    uint f0 = fin.x, f1 = fin.y, ff = f1 & 0xFFu;\n"
"    R[1] = fc0; R[2] = fc1;\n"
"    vec3 a = (ff & 0x40u) != 0u ? 1.0 - R[5].rgb : R[5].rgb;\n"
"    vec3 b = (ff & 0x20u) != 0u ? 1.0 - R[12].rgb : R[12].rgb;\n"
"    R[14] = vec4((ff & 0x80u) != 0u ? clamp(a + b, 0.0, 1.0) : a + b, 0.0);\n"
"    vec3 E = read_rgb(f1 >> 24u), F = read_rgb(f1 >> 16u);\n"
"    R[15] = vec4(E * F, 0.0);\n"
"    vec3 A = read_rgb(f0 >> 24u), B = read_rgb(f0 >> 16u), C = read_rgb(f0 >> 8u), D = read_rgb(f0);\n"
"    o = vec4(D + C * (1.0 - A) + B * A, read_alpha(f1 >> 8u));\n"
"  } else {\n"
"    o = R[12];\n"
"  }\n"
"  o = clamp(o, 0.0, 1.0);\n"
"  return o;\n"
"}\n";

static const char s_glsl_full_main[] =
"void main() {\n"
"#if WBUF == 1\n"
"  gl_FragDepth = clamp((1.0 / max(v_rw, 1e-30) - wd.x) * wd.y, 0.0, 1.0);\n"
/* The same for a vertex program run here (draw_program): w itself, through
 * perspective-correct interpolation, which is exact at the vertices the GPU's
 * clipper makes as well -- where the CPU path recomputes 1/w after its clip. */
"#elif WBUF == 2\n"
"  gl_FragDepth = clamp((v_wv - wd.x) * wd.y, 0.0, 1.0);\n"
"#endif\n"
"  vec4 c = ps();\n"
"  if (!apass(c.a)) discard;\n"
"  o_c = c;\n"
"}\n";

/* Colours and fog between a triangle's corners. Kept linear on the screen, a
 * corner at the eye (w near 0, x in the tens of thousands of pixels, three
 * times that on a large surface) leaves them to the GPU's clipper and the
 * road's nearest triangle shows fog colour for a frame. Interpolated with the
 * perspective, as texture coordinates are, they are exact at the clipped
 * corners. RECOMP_GPUBE_PERSP_COLOR=0 keeps them linear. GLSL 4.10 wants the
 * vertex and pixel shaders to agree on it, so prog_glsl's outputs carry the
 * same CQ. */
static int persp_color(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_PERSP_COLOR");
        on = !(e && e[0] == '0');
    }
    return on;
}

static const char *cq_define(void)
{
    return persp_color() ? "#define CQ\n" : "#define CQ noperspective\n";
}

typedef struct {
    uint32_t cw[8][4];
    float    fac0[8][4], fac1[8][4];
    uint32_t fin[4];
    float    fc0[4], fc1[4];
    float    fogc[4];
    uint32_t stg[4];
    float    tsc[4][4];
} FullConsts;

/* One shader from its pieces; 0 (logged) if it does not compile. The last
 * few compiled are kept, by their text: the full pixel shader goes with every
 * vertex program, and compiling a shader took over 4 s on the Switch. */
static uint64_t fnv64(const void *p, size_t n, uint64_t h);

static uint64_t parts_hash(const char *const *parts, int n, uint64_t h)
{
    int i;
    for (i = 0; i < n; i++)
        h = fnv64(parts[i], strlen(parts[i]) + 1, h);
    return h;
}

static GLuint shader(GLenum type, const char *const *parts, int n, const char *what)
{
    static struct { uint64_t key; GLuint s; } kept[16];
    static int next;
    uint64_t key = parts_hash(parts, n, 1469598103934665603ull ^ type);
    GLuint s;
    GLint ok = 0;
    int i;

    for (i = 0; i < 16; i++)
        if (kept[i].s && kept[i].key == key)
            return kept[i].s;
    s = glCreateShader(type);
    glShaderSource(s, n, parts, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        static int shown;
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        if (shown++ < 8)
            glog("[GPUBE] shader %s: %s\n", what, log);
        glDeleteShader(s);
        return 0;
    }
    if (kept[next].s)
        glDeleteShader(kept[next].s);   /* freed once no program holds it */
    kept[next].key = key;
    kept[next].s = s;
    next = (next + 1) % 16;
    return s;
}

/* Point a linked program's uniform blocks and samplers at their bindings and
 * units: UC 0, UF 1, UP 2; t0 and tx2[] units 0-3, txc[] 4-7. A program
 * read from its binary needs it again: the binary keeps neither. */
static void slots(GLuint p)
{
    GLuint i;
    GLint loc;
    char n[16];

    if ((i = glGetUniformBlockIndex(p, "UC")) != GL_INVALID_INDEX) glUniformBlockBinding(p, i, UB_C);
    if ((i = glGetUniformBlockIndex(p, "UF")) != GL_INVALID_INDEX) glUniformBlockBinding(p, i, UB_F);
    if ((i = glGetUniformBlockIndex(p, "UP")) != GL_INVALID_INDEX) glUniformBlockBinding(p, i, UB_P);
    if ((loc = glGetUniformLocation(p, "t0")) >= 0) glProgramUniform1i(p, loc, 0);
    if ((loc = glGetUniformLocation(p, "rsrc")) >= 0) glProgramUniform1i(p, loc, 0);
    if ((loc = glGetUniformLocation(p, "vsf")) >= 0) glProgramUniform1i(p, loc, UNIT_STREAM);
    for (i = 0; i < 4; i++) {
        snprintf(n, sizeof n, "tx2[%u]", i);
        if ((loc = glGetUniformLocation(p, n)) >= 0) glProgramUniform1i(p, loc, (GLint)i);
        snprintf(n, sizeof n, "txc[%u]", i);
        if ((loc = glGetUniformLocation(p, n)) >= 0) glProgramUniform1i(p, loc, (GLint)(4 + i));
    }
}

/* The program cache: each linked program's binary (glGetProgramBinary), one
 * file per program in nf_cache_dir(), named by a hash of its two shaders'
 * text and of the GL renderer and version strings -- a new driver or a
 * changed shader is a new name, and the old file is never read again. A
 * program compiled and linked in over 4 s on the Switch, one per vertex
 * program the title uses. Off where the driver offers no binary format
 * (macOS), or with RECOMP_GPUBE_PROGRAM_CACHE=0. */
#define PB_MAGIC 0x4250464Eu    /* "NFPB" */
static int      s_pb_on = -1;
static uint64_t s_pb_gl;        /* hash of GL_RENDERER and GL_VERSION */
static uint32_t s_pb_hits, s_pb_misses;

static int pb_on(void)
{
    if (s_pb_on < 0) {
        const char *e = getenv("RECOMP_GPUBE_PROGRAM_CACHE");
        GLint formats = 0;
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
        s_pb_on = !(e && e[0] == '0') && formats > 0;
        if (s_pb_on) {
            const char *r = (const char *)glGetString(GL_RENDERER);
            const char *v = (const char *)glGetString(GL_VERSION);
            s_pb_gl = fnv64(r ? r : "", r ? strlen(r) : 0, 1469598103934665603ull);
            s_pb_gl = fnv64(v ? v : "", v ? strlen(v) : 0, s_pb_gl);
            mkdir(nf_cache_dir(), 0755);
        }
        glog("[GPUBE] program cache %s%s\n", s_pb_on ? "in " : "off",
             s_pb_on ? nf_cache_dir() : formats > 0 ? "" : " (no binary format)");
    }
    return s_pb_on;
}

static void pb_path(char *path, size_t cap, uint64_t key)
{
    snprintf(path, cap, "%s/prog_%016llx.bin", nf_cache_dir(), (unsigned long long)key);
}

static GLuint pb_load_ex(uint64_t key, int separable);

static GLuint pb_load(uint64_t key)
{
    return pb_load_ex(key, 0);
}

static GLuint pb_load_ex(uint64_t key, int separable)
{
    char path[512];
    uint32_t hdr[6];
    uint64_t k;
    GLuint p = 0;
    GLint ok = 0;
    void *bin;
    FILE *f;

    pb_path(path, sizeof path, key);
    if (!(f = fopen(path, "rb")))
        return 0;
    if (fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] == PB_MAGIC && hdr[5] < (64u << 20)
            && (memcpy(&k, &hdr[2], 8), k == key) && (bin = malloc(hdr[5])) != NULL) {
        if (fread(bin, 1, hdr[5], f) == hdr[5]) {
            p = glCreateProgram();
            if (separable)
                glProgramParameteri(p, GL_PROGRAM_SEPARABLE, GL_TRUE);
            glProgramBinary(p, hdr[4], bin, (GLsizei)hdr[5]);
            glGetProgramiv(p, GL_LINK_STATUS, &ok);
            if (!ok) {                  /* refused: compiled again, and replaced */
                glDeleteProgram(p);
                p = 0;
            }
        }
        free(bin);
    }
    fclose(f);
    return p;
}

static GLuint pb_load_ex(uint64_t key, int separable);

static GLuint pb_load_sep(uint64_t key)
{
    return pb_load_ex(key, 1);
}

static void pb_save(uint64_t key, GLuint p)
{
    char path[512], tmp[520];
    uint32_t hdr[6];
    GLint len = 0;
    GLenum fmt = 0;
    void *bin;
    FILE *f;
    int ok;

    glGetProgramiv(p, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0 || !(bin = malloc((size_t)len)))
        return;
    glGetProgramBinary(p, len, &len, &fmt, bin);
    pb_path(path, sizeof path, key);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    hdr[0] = PB_MAGIC;
    hdr[1] = 1;
    memcpy(&hdr[2], &key, 8);
    hdr[4] = fmt;
    hdr[5] = (uint32_t)len;
    if ((f = fopen(tmp, "wb")) != NULL) {
        ok = fwrite(hdr, sizeof hdr, 1, f) == 1 && fwrite(bin, 1, (size_t)len, f) == (size_t)len;
        ok = (fclose(f) == 0) && ok;
        if (!ok || rename(tmp, path) != 0)
            remove(tmp);
    }
    free(bin);
}

/* A program from the text of its vertex and pixel shaders: from the program
 * cache, else compiled, linked and added to it. 0 (logged) if it does not
 * build. */
static double texstat_now_ms(void);

static GLuint build(const char *const *vs, int nv, const char *const *fs, int nf,
                    const char *what)
{
    static int shown;
    uint64_t key = 0;
    double t0 = texstat_now_ms();
    GLuint v, f, p;
    GLint ok = 0;

    if (pb_on()) {
        key = parts_hash(fs, nf, parts_hash(vs, nv, s_pb_gl)) | 1;
        if ((p = pb_load(key)) != 0) {
            s_pb_hits++;
            if (shown++ < 200)
                glog("[GPUBE] program %s %016llX from the cache (%.0f ms; %u hits, %u misses)\n",
                     what, (unsigned long long)key, texstat_now_ms() - t0, s_pb_hits, s_pb_misses);
            slots(p);
            return p;
        }
    }
    v = shader(GL_VERTEX_SHADER, vs, nv, what);
    f = shader(GL_FRAGMENT_SHADER, fs, nf, what);
    if (!v || !f)
        return 0;
    p = glCreateProgram();
    if (key)
        glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        static int failed;
        char log[2048];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        if (failed++ < 8)
            glog("[GPUBE] link %s: %s\n", what, log);
        glDeleteProgram(p);
        return 0;
    }
    if (key) {
        s_pb_misses++;
        pb_save(key, p);
    }
    if (shown++ < 200)
        glog("[GPUBE] program %s compiled in %.0f ms%s\n", what, texstat_now_ms() - t0,
             key ? ", added to the cache" : "");
    slots(p);
    return p;
}

/* One stage as a separable program (GL 4.1 core, program pipelines): the
 * vertex and pixel stages compile and pair independently, so a vertex
 * program is compiled once, not once per pixel shader it meets, and a pixel
 * shader made for one combiner setup goes with every vertex stage. From the
 * program cache when it holds it. 0 (logged) if it does not build. Touches
 * no binding: safe on the compile thread (rc_worker). */
static GLuint stage(GLenum type, const char *const *parts, int n, const char *what)
{
    static int shown;
    uint64_t key = 0;
    double t0 = texstat_now_ms();
    GLuint sh, p;
    GLint ok = 0;

    if (pb_on()) {
        key = parts_hash(parts, n, s_pb_gl ^ (0x5E9A0000ull | type)) | 1;
        if ((p = pb_load_sep(key)) != 0) {
            s_pb_hits++;
            if (shown++ < 300)
                glog("[GPUBE] stage %s from the cache (%.0f ms; %u hits, %u misses)\n",
                     what, texstat_now_ms() - t0, s_pb_hits, s_pb_misses);
            slots(p);
            return p;
        }
    }
    sh = glCreateShader(type);
    glShaderSource(sh, n, parts, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        static int failed;
        char log[2048];
        glGetShaderInfoLog(sh, sizeof log, NULL, log);
        if (failed++ < 8)
            glog("[GPUBE] shader %s: %s\n", what, log);
        glDeleteShader(sh);
        return 0;
    }
    p = glCreateProgram();
    glProgramParameteri(p, GL_PROGRAM_SEPARABLE, GL_TRUE);
    if (key)
        glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glAttachShader(p, sh);
    glLinkProgram(p);
    glDetachShader(p, sh);
    glDeleteShader(sh);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        static int failed;
        char log[2048];
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        if (failed++ < 8)
            glog("[GPUBE] link %s: %s\n", what, log);
        glDeleteProgram(p);
        return 0;
    }
    if (key) {
        s_pb_misses++;
        pb_save(key, p);
    }
    if (shown++ < 300)
        glog("[GPUBE] stage %s compiled in %.0f ms%s\n", what, texstat_now_ms() - t0,
             key ? ", added to the cache" : "");
    slots(p);
    return p;
}

/* The general full pixel shader's text, WBUF 0, 1 or 2: 9 parts. */
static const char *const *full_fs(int wbuf)
{
    static const char *const def[3] = { "#define WBUF 0\n", "#define WBUF 1\n",
                                        "#define WBUF 2\n" };
    static const char *p[3][9];
    const char *q[9] = { s_glsl_head, def[wbuf], NULL, s_glsl_c, s_glsl_atest, s_glsl_f,
                         s_glsl_full_in, s_glsl_full_uber, s_glsl_full_main };
    q[2] = cq_define();
    memcpy(p[wbuf], q, sizeof q);
    return p[wbuf];
}

/* Which program draws: the pipeline's two stages (use_stages), or a whole
 * program of the back end's own passes (use_prog), which overrides it. */
static GLuint s_pipe, s_pipe_vs, s_pipe_fs;
static int    s_pipe_on;

static void use_stages(GLuint vs, GLuint fs)
{
    if (!s_pipe_on) {
        glUseProgram(0);
        glBindProgramPipeline(s_pipe);
        s_pipe_on = 1;
    }
    if (vs != s_pipe_vs) {
        glUseProgramStages(s_pipe, GL_VERTEX_SHADER_BIT, vs);
        s_pipe_vs = vs;
    }
    if (fs != s_pipe_fs) {
        glUseProgramStages(s_pipe, GL_FRAGMENT_SHADER_BIT, fs);
        s_pipe_fs = fs;
    }
}

static void use_prog(GLuint p)
{
    glUseProgram(p);
    s_pipe_on = 0;
}

static void be_fail(const char *why);
static void rc_worker_start(void);

static int device_up(void)
{
    static const char *const tex_def[4] = { "#define TEX 1\n#define WBUF 0\n",
                                            "#define TEX 0\n#define WBUF 0\n",
                                            "#define TEX 1\n#define WBUF 1\n",
                                            "#define TEX 0\n#define WBUF 1\n" };
    GLint major = 0;
    int j;

    if (s_ready)
        return 1;
    if (s_failed)
        return 0;
    s_failed = 1;               /* until everything below has worked */
    if (!nf_gl_init()) {
        be_fail("no GL context");
        return 0;
    }
    if (!gl_load()) {
        be_fail("GL entry points missing");
        return 0;
    }
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glog("[GPUBE] GL %s, %s\n", (const char *)glGetString(GL_VERSION),
            (const char *)glGetString(GL_RENDERER));
    if (major < 4) {
        be_fail("GL below 4.1");
        return 0;
    }

    {
        const char *v[3] = { s_glsl_head, s_glsl_c, s_glsl_vs };
        s_vs_simple = stage(GL_VERTEX_SHADER, v, 3, "simple vertex");
    }
    for (j = 0; j < 4; j++) {
        const char *f[5] = { s_glsl_head, tex_def[j], s_glsl_c, s_glsl_atest, s_glsl_fs };
        s_fs_simple[j] = stage(GL_FRAGMENT_SHADER, f, 5, "simple pixel");
    }
    {
        const char *v[4] = { s_glsl_head, cq_define(), s_glsl_c, s_glsl_full_vs };
        s_vs_full = stage(GL_VERTEX_SHADER, v, 4, "full vertex");
    }
    glGenProgramPipelines(1, &s_pipe);

    glGenVertexArrays(1, &s_vao);
    glBindVertexArray(s_vao);
    glGenFramebuffers(1, &s_fbo);
    glGenFramebuffers(1, &s_rfbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_rfbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &s_ub_align);
    if (s_ub_align < 16)
        s_ub_align = 16;
    /* D3D11's rasteriser state: no culling (as on the CPU rasteriser), no
     * depth clip; and none of GL's extras: dithering, seams in cube maps. */
    glDisable(GL_CULL_FACE);
    glDisable(GL_DITHER);
    if (!safe(SAFE_CLAMP))
        glEnable(GL_DEPTH_CLAMP);
    if (!safe(SAFE_SEAMLESS))
        glEnable(GL_TEXTURE_CUBE_MAP_SEAMLESS);

    /* A 16-bit surface is drawn in R5G6B5 where GL can draw into it (4.1 core
     * lists it, an implementation may still refuse), else in RGBA8 and
     * quantised on the way to guest memory. */
    {
        GLuint t;
        glGenTextures(1, &t);
        glActiveTexture(GL_TEXTURE0 + UNIT_SCRATCH);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, 4, 4, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, NULL);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
        s_565 = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE
             && !safe(SAFE_565);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glDeleteTextures(1, &t);
    }

    if (!s_vs_simple || !s_fs_simple[0] || !s_fs_simple[1] || !s_vs_full
            || !s_pipe || !s_vao || !s_fbo || !s_rfbo) {
        be_fail("shaders did not build");
        return 0;
    }
    gl_check("device_up");
    s_failed = 0;
    s_ready = 1;
    rc_worker_start();
    glog("[GPUBE] GL back end up (16-bit surfaces in %s)\n",
            s_565 ? "R5G6B5" : "RGBA8");
    return 1;
}

/* ---- Bindings ----------------------------------------------------------- */

/* What each texture unit holds, so a draw rebinds only what changed. A name
 * that is deleted leaves every unit (tex_forget). */
static GLuint s_unit_tex[16][2];        /* [unit][0 2D, 1 cube] */
static GLuint s_unit_samp[16];
static int    s_active = -1;

static void tex_bind(int unit, GLenum target, GLuint t)
{
    int k = target == GL_TEXTURE_CUBE_MAP;
    if (s_unit_tex[unit][k] == t && unit != UNIT_SCRATCH)
        return;
    if (s_active != unit) {
        glActiveTexture(GL_TEXTURE0 + (GLenum)unit);
        s_active = unit;
    }
    glBindTexture(target, t);
    s_unit_tex[unit][k] = t;
}

static void samp_bind(int unit, GLuint smp)
{
    if (s_unit_samp[unit] == smp)
        return;
    glBindSampler((GLuint)unit, smp);
    s_unit_samp[unit] = smp;
}

static void tex_forget(GLuint t)
{
    int u, k;
    for (u = 0; u < 16; u++)
        for (k = 0; k < 2; k++)
            if (s_unit_tex[u][k] == t)
                s_unit_tex[u][k] = 0;
}

/* The draw framebuffer's attachments; ~0 when unknown (after a delete). */
static GLuint s_att_tex = ~0u, s_att_rb = ~0u;

static void fbo_attach(GLuint tex, GLuint rb)
{
    if (tex != s_att_tex) {
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        s_att_tex = tex;
    }
    if (rb != s_att_rb) {
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                  GL_RENDERBUFFER, rb);
        s_att_rb = rb;
    }
}

/* Vertex attribute arrays enabled, as a mask of locations. */
static uint32_t s_attr_on;

static void attr_mask(uint32_t m)
{
    uint32_t i, d = m ^ s_attr_on;
    for (i = 0; d; i++, d >>= 1)
        if (d & 1) {
            if ((m >> i) & 1) glEnableVertexAttribArray(i);
            else              glDisableVertexAttribArray(i);
        }
    s_attr_on = m;
}

/* The inputs whose arrays start at 0 of s_db (draw_program), 0 when another
 * draw has pointed them elsewhere. */
static uint32_t s_attr_prog;

static void attr(GLuint loc, GLint n, GLenum type, GLboolean norm, GLsizei stride, uint32_t off)
{
    s_attr_prog = 0;
    glVertexAttribPointer(loc, n, type, norm, stride, (const void *)(uintptr_t)off);
}

/* The two near planes of draw_program, as clip distances; on only for its
 * shaders, which are the only ones that write them. */
static void clip_dist(int on)
{
    static int cur = -1;
    if (cur == on)
        return;
    if (on) { glEnable(GL_CLIP_DISTANCE0); glEnable(GL_CLIP_DISTANCE1); }
    else    { glDisable(GL_CLIP_DISTANCE0); glDisable(GL_CLIP_DISTANCE1); }
    cur = on;
}

/* ---- Streaming buffers -------------------------------------------------- */

/* Append data to a buffer and say where it starts. Each draw used to map the
 * whole buffer with DISCARD, hundreds of times a frame; the driver keeps only
 * so many renamed copies of a buffer, and past that it waits for the GPU --
 * that wait was a fifth of this thread's time in the driving missions (D3D11
 * file, vb_put). Appending unsynchronised never touches what a queued draw
 * still reads, and the buffer is orphaned only when it is full. The vertices
 * and uniform blocks each have one; a program's draw has its own for all it
 * sends (prog_put).
 *
 * No larger than 2 MB: up to there switch-mesa's nouveau takes the storage
 * from its suballocator (nouveau_mm_allocate, MM_MAX_ORDER 21), and orphaning
 * a buffer the GPU still reads gives it other storage. Past it the buffer has
 * a bo of its own, which nouveau_buffer_transfer_map does not replace: it
 * waits for the GPU. */
#define RING_BYTES (2u << 20)

typedef struct {
    GLenum   target;
    GLuint   buf;
    uint32_t size, pos;
    uint32_t gen;               /* bumped when orphaned */
} Ring;

static Ring s_vb = { GL_ARRAY_BUFFER, 0, 0, 0, 0 };
static Ring s_ub = { GL_UNIFORM_BUFFER, 0, 0, 0, 0 };
static Ring s_db = { GL_ARRAY_BUFFER, 0, 0, 0, 0 };     /* draw_program's data, all of it */

typedef struct { const void *src; uint32_t bytes, align, off; } Piece;

/* Where n pieces go from pos on; returns the end of the last. */
static uint32_t ring_lay(Piece *p, uint32_t n, uint32_t pos)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        p[i].off = (pos + p[i].align - 1) / p[i].align * p[i].align;
        pos = p[i].off + p[i].bytes;
    }
    return pos;
}

/* Append n pieces with one map, all of them in the same storage. */
static int ring_puts(Ring *r, Piece *p, uint32_t n)
{
    GLbitfield acc = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT;
    uint32_t i, j, step = safe(SAFE_MAP) ? 1 : n, end = ring_lay(p, n, r->pos);
    double t0 = 0;
    uint8_t *m;

    if (!r->buf)
        glGenBuffers(1, &r->buf);
    glBindBuffer(r->target, r->buf);
    if (end > r->size) {
        end = ring_lay(p, n, 0);
        if (end > r->size) {
            uint32_t least = safe(SAFE_RING) ? 8u << 20 : RING_BYTES;
            r->size = end <= least ? least : end * 2;
            glBufferData(r->target, r->size, NULL, GL_STREAM_DRAW);
        }
        acc = GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT;
        r->gen++;
        s_tm.wraps++;
        t0 = texstat_now_ms();
        if (safe(SAFE_UNSYNC))      /* orphan the old storage, as the map would */
            glBufferData(r->target, r->size, NULL, GL_STREAM_DRAW);
    }
    r->pos = end;
    if (safe(SAFE_UNSYNC)) {
        for (i = 0; i < n; i++)
            glBufferSubData(r->target, p[i].off, p[i].bytes, p[i].src);
        return 1;
    }
    for (i = 0; i < n; i += step) {
        const Piece *last = &p[i + step - 1];
        m = (uint8_t *)glMapBufferRange(r->target, p[i].off,
                                        last->off + last->bytes - p[i].off, acc);
        s_tm.maps++;
        if (t0)
            s_tm.wrap_ms += texstat_now_ms() - t0;
        if (!m)
            return 0;
        for (j = i; j < i + step; j++) {
            memcpy(m + (p[j].off - p[i].off), p[j].src, p[j].bytes);
            s_tm.map_bytes += p[j].bytes;
        }
        glUnmapBuffer(r->target);
        t0 = 0;
        acc = GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT | GL_MAP_INVALIDATE_RANGE_BIT;
    }
    return 1;
}

static int ring_put(Ring *r, const void *src, uint32_t bytes, uint32_t align, uint32_t *off)
{
    Piece p = { src, bytes, align, 0 };
    if (!ring_puts(r, &p, 1))
        return 0;
    *off = p.off;
    return 1;
}

/* What each uniform block reads, so a draw binds only what moved. */
static void ub_bind(GLuint binding, GLuint buf, uint32_t off, uint32_t bytes)
{
    static struct { GLuint buf; uint32_t off, bytes; } at[3];
    if (at[binding].buf == buf && at[binding].off == off && at[binding].bytes == bytes)
        return;
    glBindBufferRange(GL_UNIFORM_BUFFER, binding, buf, off, bytes);
    at[binding].buf = buf;
    at[binding].off = off;
    at[binding].bytes = bytes;
}

/* A uniform block's data, bound to `binding`. */
static int ub_put(GLuint binding, const void *data, uint32_t bytes)
{
    uint32_t off;
    if (!ring_put(&s_ub, data, bytes, (uint32_t)s_ub_align, &off))
        return 0;
    ub_bind(binding, s_ub.buf, off, bytes);
    return 1;
}

/* ---- Colour surfaces ---------------------------------------------------- */

typedef struct {
    uint32_t va, pitch, bpp, w, h;
    /* Drawn at tw x th: w / sx by h / sy, sx and sy the anti-aliasing
     * factors left out (aa_1x), else 1 and the title's size. */
    uint32_t tw, th, sx, sy;
    GLuint tex;
    GLuint pbo;                 /* the copy on its way to guest memory (rt_queue) */
    int dirty;                  /* GPU holds drawing guest memory lacks */
    int pending;                /* ... copied to the pbo, not to guest memory yet */
    uint32_t frame;             /* s_frame it was last made current in */
    int drawn;                  /* drawn into since the last flip (shadow) */
    int fresh;                  /* created, not read in from guest memory yet */
    uint64_t mem_hash;          /* guest memory when last in step (resident_on) */
    int mem_known;
    uint32_t in_step;           /* s_epoch it was last seen in step (rt_in_step) */
    int swz;                    /* guest memory holds it swizzled (rt_swz_copy) */
    uint32_t last_use;
    GLuint relay;               /* rt_relayout_gpu's target, same size and format */
    GLuint snap;                /* rt_snapshot's copy, same size, 32-bit */
    uint32_t gen;               /* bumped at every change of its pixels */
    uint32_t snap_gen, snap_mode;   /* what snap holds */
    uint8_t *rb;                /* RECOMP_GPUBE_SAFE=pbo: read back here at once */
} Rt;

typedef struct {
    uint32_t va, w, h;
    GLuint rb;
    int fresh;                  /* not cleared yet: cleared on first attach */
    uint32_t last_use;
} Ds;

#define MAX_RT 16
#define MAX_DS 8
static Rt  s_rt[MAX_RT];
static Ds  s_ds[MAX_DS];
static Rt *s_cur_rt;
static Ds *s_cur_ds;
static uint32_t s_use;
static uint32_t s_epoch = 1;    /* bumped at every sync, flip and write to guest memory */

static void tex_invalidate_range(uint32_t va, uint32_t bytes);
static int guest_range_ok(uint32_t va, uint32_t bytes);

/* Shadow mode: after the first frame that differs, every clear and draw of the
 * next frame is logged with its inputs, so a difference can be traced to it. */
static int s_log_draws;
static uint32_t s_log_seq;

/* Bytes the surface covers in guest memory. */
static uint32_t rt_bytes(const Rt *r)
{
    return r->swz ? r->w * r->h * r->bpp : r->pitch * r->h;
}

/* A surface's format, for the texture and for every transfer: B8G8R8A8 as
 * the D3D11 file draws it, guest memory's A8R8G8B8 / X8R8G8B8 bytes; R5G6B5
 * likewise. */
static GLenum rt_ifmt(uint32_t bpp) { return bpp == 4 ? GL_RGBA8 : s_565 ? GL_RGB565 : GL_RGBA8; }
static GLenum rt_fmt(uint32_t bpp)  { return bpp == 4 ? GL_BGRA : GL_RGB; }
static GLenum rt_type(uint32_t bpp) { return bpp == 4 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT_5_6_5; }

static GLuint rt_new_tex(uint32_t w, uint32_t h, uint32_t bpp)
{
    GLuint t;
    glGenTextures(1, &t);
    tex_bind(UNIT_SCRATCH, GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)rt_ifmt(bpp), (GLsizei)w, (GLsizei)h, 0,
                 rt_fmt(bpp), rt_type(bpp), NULL);
    return t;
}

static void rt_read_fbo(GLuint tex)
{
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
}

/* A swizzled surface (Nv2aSurface.swizzled, render-to-texture) is drawn
 * row-major on the GPU and swizzled at the guest-memory boundary, with the
 * masks the rasteriser and the texture sampler use (d3d8_swizzle.h): pixel
 * (x, y) at element deposit(x, mask_x) | deposit(y, mask_y). Copies between
 * guest memory and a row-major image `lin` of lin_pitch bytes per row. */
static uint32_t s_rxo[4096], s_ryo[4096];

static void rt_swz_copy(const Rt *r, uint8_t *lin, uint32_t lin_pitch, int to_guest)
{
    uint8_t *g = GUEST(r->va);
    uint32_t mx, my, x, y;

    xbox_swizzle_masks(r->w, r->h, &mx, &my);
    for (x = 0; x < r->w; x++) s_rxo[x] = swizzle_deposit(x, mx);
    for (y = 0; y < r->h; y++) s_ryo[y] = swizzle_deposit(y, my);
    for (y = 0; y < r->h; y++) {
        uint8_t *row = lin + (size_t)y * lin_pitch;
        for (x = 0; x < r->w; x++) {
            uint8_t *gp = g + (size_t)(s_rxo[x] | s_ryo[y]) * r->bpp;
            if (to_guest)
                memcpy(gp, row + (size_t)x * r->bpp, r->bpp);
            else
                memcpy(row + (size_t)x * r->bpp, gp, r->bpp);
        }
    }
}

/* Reorder a row-major w x h image between swizzled and row-major order:
 * to_swz moves pixel (x, y) to element deposit(x) | deposit(y), else back. */
static void swz_permute(const uint8_t *src, uint8_t *dst, uint32_t w, uint32_t h,
                        uint32_t bpp, int to_swz)
{
    uint32_t mx, my, x, y;

    xbox_swizzle_masks(w, h, &mx, &my);
    for (x = 0; x < w; x++) s_rxo[x] = swizzle_deposit(x, mx);
    for (y = 0; y < h; y++) s_ryo[y] = swizzle_deposit(y, my);
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            size_t lin = ((size_t)y * w + x) * bpp;
            size_t swz = (size_t)(s_rxo[x] | s_ryo[y]) * bpp;
            memcpy(dst + (to_swz ? swz : lin), src + (to_swz ? lin : swz), bpp);
        }
}

/* The same memory addressed in the other layout. Nightfire clears its 256x256
 * reflection maps while SURFACE_FORMAT still says linear and then draws them
 * swizzled; the CPU rasteriser writes both into the one memory, so this keeps
 * one surface per address and moves its pixels to where the new layout finds
 * them -- read as the old layout, written as the new. Only when a row is
 * w * bpp bytes in both, so the two cover the same bytes. */
static void rt_complete(Rt *r);
static int resident_on(void);

/* The same reordering on the GPU, swz_permute as a pixel shader: target pixel
 * (x, y) of the new layout reads the old image at the pixel that holds the
 * same bytes. Exact for either format (a UNORM value read and written back is
 * the value). The CPU way read the surface back and waited for the GPU each
 * time; Nightfire changes the layout of its reflection maps several times a
 * frame (cleared linear, drawn swizzled), and those waits were a fifth of the
 * GPU thread's time in the driving missions. RECOMP_GPUBE_GPU_RELAYOUT=0 keeps
 * the CPU way; RECOMP_GPUBE_RELAYOUT_CHECK=1 does both for the first 64 and
 * reports any pixel that differs. */
static const char s_relayout_vs[] =
    "void main() {\n"
    "    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
#define GLSL_PEXT \
    "uint pext(uint e, uint m) {\n" \
    "    uint r = 0u, bit = 1u;\n" \
    "    while (m != 0u) { uint low = m & (~m + 1u); if ((e & low) != 0u) r |= bit;\n" \
    "                      m &= m - 1u; bit <<= 1u; }\n" \
    "    return r;\n" \
    "}\n"
static const char s_relayout_fs[] =
    "uniform uvec4 rp;      /* w, h, mask x, mask y */\n"
    "uniform uint rswz;\n"
    "uniform sampler2D rsrc;\n"
    "layout(location = 0) out vec4 o_c;\n"
    "uint pdep(uint v, uint m) {\n"
    "    uint r = 0u, bit = 1u;\n"
    "    while (m != 0u) { uint low = m & (~m + 1u); if ((v & bit) != 0u) r |= low;\n"
    "                      m &= m - 1u; bit <<= 1u; }\n"
    "    return r;\n"
    "}\n"
    GLSL_PEXT
    "void main() {\n"
    "    uint x = uint(gl_FragCoord.x), y = uint(gl_FragCoord.y);\n"
    "    uvec2 s;\n"
    "    uint m = rswz & 3u;\n"
    "    if (m == 2u) s = uvec2(x, y);      /* a plain copy (rt_snapshot) */\n"
    "    else if (m != 0u) { uint e = pdep(x, rp.z) | pdep(y, rp.w); s = uvec2(e % rp.x, e / rp.x); }\n"
    "    else            { uint e = y * rp.x + x; s = uvec2(pext(e, rp.z), pext(e, rp.w)); }\n"
    "    o_c = texelFetch(rsrc, ivec2(s), 0);\n"
    "    if ((rswz & 4u) != 0u) {           /* R5G6B5, as d3d8_expand_channel */\n"
    "        uvec3 n = uvec3(31u, 63u, 31u);\n"
    "        o_c = vec4(vec3(uvec3(o_c.rgb * vec3(n) + 0.5) * 255u / n) / 255.0, 1.0);\n"
    "    }\n"
    "}\n";

static GLuint s_relay_prog;
static GLint  s_relay_rp, s_relay_swz;
static int    s_relay_ok = -1;   /* -1 not tried, 0 off/failed, 1 ready */

static int relayout_gpu_ready(void)
{
    const char *e;

    if (s_relay_ok >= 0)
        return s_relay_ok;
    s_relay_ok = 0;
    e = getenv("RECOMP_GPUBE_GPU_RELAYOUT");
    if ((e && e[0] == '0') || safe(SAFE_RELAYOUT))
        return 0;
    {
        const char *pv[2] = { s_glsl_head, s_relayout_vs };
        const char *pf[2] = { s_glsl_head, s_relayout_fs };
        s_relay_prog = build(pv, 2, pf, 2, "relayout");
    }
    if (s_relay_prog) {
        s_relay_rp = glGetUniformLocation(s_relay_prog, "rp");
        s_relay_swz = glGetUniformLocation(s_relay_prog, "rswz");
        s_relay_ok = 1;
    }
    glog("[GPUBE] surface relayout on the %s\n", s_relay_ok ? "GPU" : "CPU");
    return s_relay_ok;
}

/* rt_relayout without the round trip through the CPU; 0 if it cannot. */
static int rt_relayout_gpu(Rt *r, int swz)
{
    uint32_t mx, my;

    if (!relayout_gpu_ready())
        return 0;
    if (!r->relay)
        r->relay = rt_new_tex(r->tw, r->th, r->bpp);

    /* A copy queued for memory holds the old layout, which memory would now
     * read wrongly; the surface itself holds the same bytes in the new one,
     * so it is what goes to memory, later, like any drawing. Not when bind is
     * about to read the surface in from memory (first use this frame): then
     * memory has to hold it now, as on the CPU way. */
    if (r->pending && r->frame != s_frame)
        rt_complete(r);
    if (r->pending) {
        r->pending = 0;
        r->dirty = 1;
    }

    xbox_swizzle_masks(r->w, r->h, &mx, &my);
    use_prog(s_relay_prog);
    glUniform4ui(s_relay_rp, r->w, r->h, mx, my);
    glUniform1ui(s_relay_swz, (GLuint)swz);
    fbo_attach(r->relay, 0);
    glViewport(0, 0, (GLsizei)r->w, (GLsizei)r->h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    clip_dist(0);
    attr_mask(0);
    tex_bind(0, GL_TEXTURE_2D, r->tex);
    samp_bind(0, 0);
    td_begin("relayout (swizzled <-> linear)");
    glDrawArrays(GL_TRIANGLES, 0, 3);
    td_end();
    /* The new layout becomes the surface; the old texture is the next
     * relayout's target. */
    {
        GLuint t = r->tex;
        r->tex = r->relay;
        r->relay = t;
    }
    r->gen++;

    /* Every draw sets its own program and states; the target and viewport
     * are bind's, which may be under way, so they are put back. */
    fbo_attach(s_cur_rt ? s_cur_rt->tex : 0, s_cur_ds ? s_cur_ds->rb : 0);
    if (s_cur_rt)
        glViewport(0, 0, (GLsizei)s_cur_rt->tw, (GLsizei)s_cur_rt->th);
    r->swz = swz;
    return 1;
}

/* A copy of a surface made on the GPU with the relayout pass, for a texture
 * that reads it but cannot sample the surface itself; reading it through
 * guest memory meant a readback and a wait mid-frame. mode 2: as it is, for
 * a draw that samples the surface it draws into (GL cannot sample an
 * attached texture; Nightfire's motion blur in the driving missions reads
 * its own 1280x480 back buffer). mode 1: a linear surface as a swizzled
 * texture reads it, mode 0 a swizzled one as a linear texture (Nightfire
 * samples a 512x512 R5G6B5 surface it drew linear as swizzled). A 16-bit
 * surface's copy is 32-bit, with the texels fast_decode makes of it. 0 if
 * the pass is off. */
static GLuint rt_snapshot(Rt *r, uint32_t mode)
{
    uint32_t mx = 0, my = 0;

    if (!relayout_gpu_ready())
        return 0;
    if (!r->snap)
        r->snap = rt_new_tex(r->tw, r->th, 4);
    else if (r->snap_gen == r->gen && r->snap_mode == mode)
        return r->snap;         /* nothing drawn into it since */
    if (mode != 2)
        xbox_swizzle_masks(r->w, r->h, &mx, &my);
    use_prog(s_relay_prog);
    glUniform4ui(s_relay_rp, r->w, r->h, mx, my);
    glUniform1ui(s_relay_swz, mode | (r->bpp == 2 ? 4u : 0u));
    fbo_attach(r->snap, 0);
    glViewport(0, 0, (GLsizei)r->tw, (GLsizei)r->th);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    clip_dist(0);
    /* The arrays a draw already set stay: this pass reads none of them. */
    tex_bind(0, GL_TEXTURE_2D, r->tex);
    samp_bind(0, 0);
    td_begin(mode == 2 ? "copy of the target (drawn into, sampled)"
                       : "copy of a surface in the other layout");
    glDrawArrays(GL_TRIANGLES, 0, 3);
    td_end();
    fbo_attach(s_cur_rt ? s_cur_rt->tex : 0, s_cur_ds ? s_cur_ds->rb : 0);
    if (s_cur_rt)
        glViewport(0, 0, (GLsizei)s_cur_rt->tw, (GLsizei)s_cur_rt->th);
    s_tm.snapshots++;
    r->snap_gen = r->gen;
    r->snap_mode = mode;
    return r->snap;
}

/* The surface's pixels, row-major, read back from the GPU (blocking). */
static int rt_read(Rt *r, uint8_t *out)
{
    rt_read_fbo(r->tex);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glReadPixels(0, 0, (GLsizei)r->tw, (GLsizei)r->th, rt_fmt(r->bpp), rt_type(r->bpp), out);
    return 1;
}

static void rt_upload_lin(Rt *r, const void *px, uint32_t row_px)
{
    tex_bind(UNIT_SCRATCH, GL_TEXTURE_2D, r->tex);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)row_px);
    td_begin("surface upload from guest memory");
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)r->tw, (GLsizei)r->th,
                    rt_fmt(r->bpp), rt_type(r->bpp), px);
    td_end();
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

static void rt_relayout(Rt *r, int swz)
{
    size_t n = (size_t)r->w * r->h * r->bpp;
    uint8_t *cur, *nxt;

    {
        static int check = -1, checked, bad;
        if (check < 0) {
            const char *e = getenv("RECOMP_GPUBE_RELAYOUT_CHECK");
            check = e && e[0] && e[0] != '0';
        }
        if (check && checked < 64 && relayout_gpu_ready()) {
            /* Both ways on the same pixels; a copy queued for memory is
             * completed first, as the CPU way does. */
            uint8_t *before = (uint8_t *)malloc(n), *want = (uint8_t *)malloc(n),
                    *got = (uint8_t *)malloc(n);
            size_t i, diff = 0;
            rt_complete(r);
            if (before && want && got && rt_read(r, before)) {
                swz_permute(before, want, r->w, r->h, r->bpp, !swz);
                if (rt_relayout_gpu(r, swz) && rt_read(r, got)) {
                    for (i = 0; i < n; i += r->bpp)
                        if (memcmp(want + i, got + i, r->bpp))
                            diff++;
                    checked++;
                    if (diff)
                        bad++;
                    glog("[GPUBE-RELAYOUT] %08X %ux%u %ubpp -> %s: %zu pixels "
                                    "differ (%d of %d checks bad)\n", r->va, r->w, r->h,
                            r->bpp * 8, swz ? "swizzled" : "linear", diff, bad, checked);
                    free(before); free(want); free(got);
                    return;
                }
            }
            free(before); free(want); free(got);
        }
    }
    if (rt_relayout_gpu(r, swz))
        return;

    cur = (uint8_t *)malloc(n);
    nxt = (uint8_t *)malloc(n);
    rt_complete(r);             /* lands in memory in the old layout */
    r->swz = swz;
    if (!cur || !nxt) {
        free(cur); free(nxt);
        return;
    }
    if (rt_read(r, cur)) {
        /* What memory holds under the old layout, then read under the new:
         * old swizzled -> memory is swz(cur) -> new linear reads it as is;
         * old linear -> memory is cur -> new swizzled reads unswz(cur). */
        swz_permute(cur, nxt, r->w, r->h, r->bpp, !swz);
        rt_upload_lin(r, nxt, r->w);
        r->gen++;
    }
    free(cur);
    free(nxt);
}

/* RECOMP_GPUBE_RESIDENT=1 (the default on the Switch, 0 elsewhere): surfaces
 * stay on the GPU. Without it, every surface the title leaves is read back
 * to guest memory, the flip waits for all of them, and every surface is read
 * in from guest memory again the first time it is drawn in the next frame:
 * in Nightfire's Paris mission ten readbacks (7.4 MB) and nine uploads a
 * frame, and the flip waiting on the GPU each time. Resident:
 *   - leaving a surface reads nothing back;
 *   - the flip only queues each changed surface's readback and writes the
 *     previous flip's to guest memory, which the GPU has finished by then:
 *     guest memory runs one frame behind, and nothing waits;
 *   - a texture over a surface's memory samples the surface on the GPU:
 *     itself, a copy when it is the target being drawn, or a copy in the
 *     other layout (rt_snapshot); any other view reads it back at once;
 *   - a semaphore release (be_sync) reads nothing back;
 *   - a surface is read in from guest memory only when the CPU changed that
 *     memory since it was last in step with the surface (mem_hash, the
 *     sampled hash the texture cache uses), and a readback due to land over
 *     such a change is dropped instead.
 * What reads rendered pixels from guest memory in Nightfire, from
 * RECOMP_GPUBE_WATCH=1 over the title, the attract demo and the first Paris
 * mission: no code of the title's. Texture views of surfaces (the back
 * buffer resolved to the front buffer, its motion blur, a 512x512 R5G6B5
 * surface read swizzled) are all served on the GPU now; the window and the
 * BMP dump read the front buffer; one CPU clear (__bzero) of a front buffer
 * at start, and the executor's vertex fetch reading the memory of a 128x128
 * reflection map (vertex data the title keeps there, or the reflection map
 * read as vertices: guest memory is then a frame behind). */
static int resident_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_RESIDENT"), *w = getenv("RECOMP_GPUBE_WATCH");
#ifdef __SWITCH__
        on = !(e && e[0] == '0');
#else
        on = e && e[0] == '1';
#endif
        if (w && w[0] == '1')
            on = 1;
        if (nv2a_backend_shadow())
            on = 0;
        if (on)
            glog("[GPUBE] surfaces resident on the GPU, guest memory a frame behind\n");
    }
    return on;
}

/* RECOMP_GPUBE_WRITEBACK=0 (the default on the Switch, with resident_on):
 * the flip writes nothing back to guest memory. Surfaces reach it only where
 * something reads them there: a texture view the GPU cannot serve
 * (tex_from_surface), a draw reading them as vertices (be_memory), a surface
 * pushed out of the cache. Over the title, the attract demo and the first
 * Paris mission (RECOMP_GPUBE_WATCH=1) nothing else reads them. A CPU write
 * into a surface is still seen (mem_hash) and read in -- the whole surface
 * from guest memory, so a partial write would bring back what memory held
 * before over the rest: none seen in Nightfire (one clear of a front buffer
 * at start). =1 writes every changed surface back a frame late. */
static int writeback_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WRITEBACK");
#ifdef __SWITCH__
        on = e && e[0] == '1';
#else
        on = !(e && e[0] == '0');
#endif
        if (!on && resident_on())
            glog("[GPUBE] no write-back of surfaces at the flip\n");
    }
    return on;
}

static uint64_t hash_bytes(uint64_t h, uint32_t va, uint32_t bytes);

static void watch_guard(Rt *r, int on);
static int watch_is(const Rt *r);

static uint64_t rt_mem_hash(Rt *r)
{
    int was = watch_is(r);
    uint64_t h;
    watch_guard(r, 0);
    h = hash_bytes(1469598103934665603ull, r->va, rt_bytes(r));
    if (was)
        watch_guard(r, 1);
    return h;
}

/* Whether guest memory is as it was when last in step with the surface.
 * Looked at once between two syncs: the title may not write what a queued
 * draw reads before it has seen the GPU pass that draw, which it does by a
 * semaphore release (be_sync) or a flip. */
static int rt_in_step(Rt *r)
{
    if (!r->mem_known)
        return 0;
    if (r->in_step != s_epoch || safe(SAFE_HASH)) {
        if (rt_mem_hash(r) != r->mem_hash)
            return 0;
        r->in_step = s_epoch;
    }
    return 1;
}

/* RECOMP_GPUBE_WATCH=1 (POSIX hosts, a diagnostic; implies resident): every
 * surface's guest memory is kept unreadable and unwritable (mprotect, whole
 * pages inside it, in the contiguous window at 0x80000000, where D3D keeps
 * surfaces; the low addresses are the title's own memory, not an alias, and
 * the tiled aperture is left alone) except while this file reads or writes
 * it itself.
 * Anything else that touches it -- the title's code, a CPU blit in the
 * executor -- faults; the fault is logged with the code address and its
 * symbol (a lifted function is sub_<guest address>), the surface is opened
 * again, and the access goes on, reading memory up to a frame behind. The
 * surfaces are closed again at the next flip. This finds which guest paths
 * read rendered pixels. */
#if !defined(__SWITCH__) && !defined(_WIN32)
#include <signal.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#define WATCH_VIEWS 1
static struct { uintptr_t lo, hi; } s_wr[MAX_RT][WATCH_VIEWS];
static volatile int s_wr_on[MAX_RT];
static struct sigaction s_wold_segv, s_wold_bus;
static volatile int s_wlogged;

static int watch_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WATCH");
        on = e && e[0] == '1' && !nv2a_backend_shadow();
    }
    return on;
}

static void watch_prot(int i, int prot)
{
    int v;
    for (v = 0; v < WATCH_VIEWS; v++)
        if (s_wr[i][v].hi > s_wr[i][v].lo)
            mprotect((void *)s_wr[i][v].lo, s_wr[i][v].hi - s_wr[i][v].lo, prot);
}

static void watch_fault(int sig, siginfo_t *si, void *ctx)
{
    uintptr_t a = (uintptr_t)si->si_addr, pc = 0;
    int i, v;
    struct sigaction *old = sig == SIGBUS ? &s_wold_bus : &s_wold_segv;

    /* Ranges stay set until the surface is freed: a second thread faulting
     * on a surface the first has just opened again only retries. */
    for (i = 0; i < MAX_RT; i++) {
        for (v = 0; v < WATCH_VIEWS; v++)
            if (a >= s_wr[i][v].lo && a < s_wr[i][v].hi)
                break;
        if (v < WATCH_VIEWS)
            break;
    }
    if (i == MAX_RT) {                  /* not ours */
        if (old->sa_flags & SA_SIGINFO)
            old->sa_sigaction(sig, si, ctx);
        else if (old->sa_handler != SIG_IGN && old->sa_handler != SIG_DFL)
            old->sa_handler(sig);
        else {
            signal(sig, SIG_DFL);
            raise(sig);
        }
        return;
    }
#if defined(__APPLE__) && defined(__aarch64__)
    pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext->__ss.__pc;
#elif defined(__APPLE__) && defined(__x86_64__)
    pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext->__ss.__rip;
#elif defined(__linux__) && defined(__aarch64__)
    pc = (uintptr_t)((ucontext_t *)ctx)->uc_mcontext.pc;
#endif
    if (!s_wr_on[i])
        return;                         /* opened by another thread meanwhile */
    s_wr_on[i] = 0;
    watch_prot(i, PROT_READ | PROT_WRITE);
    if (s_wlogged < 200) {
        Dl_info di;
        char line[256];
        int n;
        memset(&di, 0, sizeof di);
        dladdr((void *)pc, &di);
        n = snprintf(line, sizeof line, "[GPUBE-WATCH] surface %08X (%ux%u%s) touched at guest "
                     "%08X+%X by %s+0x%lX (frame %u)\n", s_rt[i].va, s_rt[i].w, s_rt[i].h,
                     s_rt[i].swz ? " swizzled" : "", s_rt[i].va,
                     (unsigned)(a - s_wr[i][v].lo), di.dli_sname ? di.dli_sname : "?",
                     (unsigned long)(pc - (uintptr_t)di.dli_saddr), s_frame);
        if (n > 0)
            write(2, line, (size_t)(n < (int)sizeof line ? n : (int)sizeof line - 1));
        s_wlogged++;
    }
}

static int watch_is(const Rt *r)
{
    return s_wr_on[r - s_rt];
}

static void watch_guard(Rt *r, int on)
{
    static int installed;
    int i = (int)(r - s_rt);
    uint32_t phys, bytes;
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    static const uint32_t base[WATCH_VIEWS] = { 0x80000000u };
    int v;

    if (!watch_on() || !r->tex)
        return;
    if (!installed) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = watch_fault;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(SIGSEGV, &sa, &s_wold_segv);
        sigaction(SIGBUS, &sa, &s_wold_bus);
        installed = 1;
        glog("[GPUBE] watching surface memory for other readers and writers\n");
    }
    if (on <= 0) {
        if (s_wr_on[i]) {
            s_wr_on[i] = 0;
            watch_prot(i, PROT_READ | PROT_WRITE);
        }
        if (on < 0)                     /* freed: the ranges go too */
            memset(s_wr[i], 0, sizeof s_wr[i]);
        return;
    }
    if (s_wr_on[i])
        return;
    phys = r->va & 0x03FFFFFFu;
    bytes = rt_bytes(r);
    for (v = 0; v < WATCH_VIEWS; v++) {
        uintptr_t lo = (uintptr_t)GUEST(base[v] + phys), hi = lo + bytes;
        lo = (lo + page - 1) & ~(page - 1);
        hi &= ~(page - 1);
        s_wr[i][v].lo = lo;
        s_wr[i][v].hi = hi > lo ? hi : lo;
    }
    s_wr_on[i] = 1;
    watch_prot(i, PROT_NONE);
}
#else
static int watch_is(const Rt *r)
{
    (void)r;
    return 0;
}

static void watch_guard(Rt *r, int on)
{
    (void)r;
    (void)on;
}
#endif

/* Writing a surface back to guest memory is two steps: a copy into its pixel
 * buffer, which the GPU makes in its own time, and reading that copy out,
 * which waits for the GPU to get there. Leaving a surface used to do both at
 * once -- eight times a frame in the driving missions, which render to
 * texture -- and each wait held this thread until the GPU had caught up,
 * ~3.5 ms a frame. Leaving a surface now only queues the copy (rt_queue); the
 * copies are read out (rt_complete) where guest memory has to hold them: at
 * the flip, before a semaphore release (be_sync), and when a texture reads the
 * surface's memory and cannot sample the surface itself (tex_get). */
static void rt_queue(Rt *r)
{
    uint32_t bytes = r->tw * r->th * r->bpp;

    if (!r->dirty)
        return;
    /* Shadow mode: guest memory holds the CPU rasteriser's frame, the one
     * being compared against. Never write over it. */
    if (nv2a_backend_shadow()) {
        r->dirty = 0;
        return;
    }
    if (safe(SAFE_PBO)) {
        double t0 = texstat_now_ms();
        if (!r->rb && !(r->rb = (uint8_t *)malloc(bytes)))
            return;
        rt_read(r, r->rb);
        s_tm.reads++;
        s_tm.read_bytes += bytes;
        s_tm.read_ms += texstat_now_ms() - t0;
        r->dirty = 0;
        r->pending = 1;
        return;
    }
    if (!r->pbo) {
        glGenBuffers(1, &r->pbo);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r->pbo);
        glBufferData(GL_PIXEL_PACK_BUFFER, bytes, NULL, GL_STREAM_READ);
    } else {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r->pbo);
    }
    rt_read_fbo(r->tex);
    td_begin("readback to a pixel buffer");
    glReadPixels(0, 0, (GLsizei)r->tw, (GLsizei)r->th, rt_fmt(r->bpp), rt_type(r->bpp), NULL);
    td_end();
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    s_tm.reads++;
    s_tm.read_bytes += bytes;
    r->dirty = 0;
    r->pending = 1;
}

/* A surface drawn without its samples (aa_1x), to guest memory at the
 * title's size: each pixel to the sx x sy samples it stands for. */
static void rt_widen(const Rt *r, const uint8_t *src)
{
    uint32_t x, y;
    for (y = 0; y < r->h; y++) {
        const uint8_t *in = src + (size_t)(y / r->sy) * r->tw * r->bpp;
        uint8_t *out = GUEST(r->va + y * r->pitch);
        if (r->bpp == 4)
            for (x = 0; x < r->w; x++)
                ((uint32_t *)out)[x] = ((const uint32_t *)in)[x / r->sx];
        else
            for (x = 0; x < r->w; x++)
                ((uint16_t *)out)[x] = ((const uint16_t *)in)[x / r->sx];
    }
}

static void rt_complete_ex(Rt *r, int force)
{
    const uint8_t *p;
    uint32_t y, row = r->tw * r->bpp;

    if (!r->pending)
        return;
    r->pending = 0;
    watch_guard(r, 0);
    /* Resident: the CPU wrote the memory after it was last in step with the
     * surface; that write wins over a readback queued a frame ago. */
    if (!force && resident_on() && r->mem_known && rt_mem_hash(r) != r->mem_hash) {
        r->mem_known = 0;
        s_tm.dropped++;
        return;
    }
    if (r->rb && !r->pbo) {
        p = r->rb;
    } else {
        double t0 = texstat_now_ms();
        glBindBuffer(GL_PIXEL_PACK_BUFFER, r->pbo);
        p = (const uint8_t *)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, row * r->th,
                                              GL_MAP_READ_BIT);
        s_tm.read_ms += texstat_now_ms() - t0;
        if (!p) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            return;
        }
    }
    if (r->swz && (r->sx != 1 || r->sy != 1)) {
        /* drawn smaller (reflect_mode half): widened, then swizzled */
        uint8_t *full = (uint8_t *)malloc((size_t)r->w * r->h * r->bpp);
        uint32_t x, yy;
        if (full) {
            for (yy = 0; yy < r->h; yy++)
                for (x = 0; x < r->w; x++)
                    memcpy(full + ((size_t)yy * r->w + x) * r->bpp,
                           p + ((size_t)(yy / r->sy) * r->tw + x / r->sx) * r->bpp, r->bpp);
            rt_swz_copy(r, full, r->w * r->bpp, 1);
            free(full);
        }
    } else if (r->swz)
        rt_swz_copy(r, (uint8_t *)p, row, 1);
    else if (r->sx == 1 && r->sy == 1)
        for (y = 0; y < r->h; y++)
            memcpy(GUEST(r->va + y * r->pitch), p + (size_t)y * row, row);
    else
        rt_widen(r, p);
    if (p != r->rb) {
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    tex_invalidate_range(r->va, rt_bytes(r));
    s_epoch++;
    if (resident_on()) {
        r->mem_hash = rt_mem_hash(r);
        r->mem_known = 1;
    }
    watch_guard(r, 1);
}

static void rt_complete(Rt *r)
{
    rt_complete_ex(r, 0);
}

/* What the surface holds now, in guest memory, whatever the CPU did. */
static void rt_download(Rt *r)
{
    rt_queue(r);
    rt_complete_ex(r, 1);
}

/* Every queued copy, out to guest memory. */
static void rt_complete_all(void)
{
    uint32_t i;
    for (i = 0; i < MAX_RT; i++)
        if (s_rt[i].tex)
            rt_complete(&s_rt[i]);
}

static void rt_upload(Rt *r)
{
    s_tm.uploads++;
    r->gen++;
    if (r->swz) {
        uint8_t *lin = (uint8_t *)malloc((size_t)r->w * r->h * r->bpp);
        uint32_t x, y;
        if (!lin)
            return;
        rt_swz_copy(r, lin, r->w * r->bpp, 0);
        if (r->sx != 1 || r->sy != 1)       /* drawn smaller: the first of each */
            for (y = 0; y < r->th; y++)
                for (x = 0; x < r->tw; x++)
                    memmove(lin + ((size_t)y * r->tw + x) * r->bpp,
                            lin + ((size_t)y * r->sy * r->w + x * r->sx) * r->bpp, r->bpp);
        rt_upload_lin(r, lin, r->tw);
        free(lin);
        return;
    }
    if (r->sx != 1 || r->sy != 1) {
        /* drawn without its samples: the first of each */
        uint8_t *lin = (uint8_t *)malloc((size_t)r->tw * r->th * r->bpp);
        uint32_t x, y;
        if (!lin)
            return;
        for (y = 0; y < r->th; y++) {
            const uint8_t *in = GUEST(r->va + y * r->sy * r->pitch);
            uint8_t *out = lin + (size_t)y * r->tw * r->bpp;
            for (x = 0; x < r->tw; x++)
                memcpy(out + (size_t)x * r->bpp, in + (size_t)x * r->sx * r->bpp, r->bpp);
        }
        rt_upload_lin(r, lin, r->tw);
        free(lin);
        return;
    }
    rt_upload_lin(r, GUEST(r->va), r->pitch / r->bpp);
}

static void rt_free(Rt *r)
{
    watch_guard(r, -1);
    if (r->tex) { tex_forget(r->tex); glDeleteTextures(1, &r->tex); }
    if (r->relay) { tex_forget(r->relay); glDeleteTextures(1, &r->relay); }
    if (r->snap) { tex_forget(r->snap); glDeleteTextures(1, &r->snap); }
    if (r->pbo) glDeleteBuffers(1, &r->pbo);
    free(r->rb);
    s_att_tex = ~0u;
    memset(r, 0, sizeof *r);
}

/* RECOMP_GPUBE_REFLECT=full|half|alt, for Nightfire's 256x256 32-bit
 * reflection map (the 256x256 swizzled surface its cars and windows sample;
 * a third of the GPU time in the driving missions): full draws it as the
 * title does; half draws it at 128x128, scaled up where it is sampled; alt
 * draws it every other frame, the frames between sampling the last one.
 * half changes its layout (cleared linear, drawn swizzled) without moving
 * its pixels, which holds because each frame clears it before drawing. */
enum { REFLECT_FULL, REFLECT_HALF, REFLECT_ALT };

static int reflect_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("RECOMP_GPUBE_REFLECT");
        m = !e ? REFLECT_FULL : !strcmp(e, "half") ? REFLECT_HALF
          : !strcmp(e, "alt") ? REFLECT_ALT : REFLECT_FULL;
        if (nv2a_backend_shadow())
            m = REFLECT_FULL;
        if (m != REFLECT_FULL)
            glog("[GPUBE] reflection map: %s\n", m == REFLECT_HALF ? "drawn at 128x128"
                                                                  : "drawn every other frame");
    }
    return m;
}

static int reflect_surface(const Nv2aSurface *s)
{
    if (s->bytes_per_pixel != 4)
        return 0;
    if (SURF_SWZ(s))
        return SURF_SWZ_W(s) == 256 && SURF_SWZ_H(s) == 256;
    return s->pitch == 256 * 4 && s->height == 256;
}

/* RECOMP_GPUBE_AA=1 (the default on the Switch; 2 elsewhere): a surface
 * the title draws anti-aliased -- the driving image's 1280x480 back buffer,
 * two samples a pixel across, which it filters down to the 640x480 it shows
 * -- is drawn at the shown size, its samples left out: half the pixels to
 * shade and write, and the title's filter pass reads the same pixel twice.
 * Guest memory still holds the surface at the title's size: written back
 * with each pixel doubled, read in with every other one. =2 draws every
 * sample. Not in shadow mode, which compares with the CPU rasteriser. */
static int aa_1x(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_AA");
#ifdef __SWITCH__
        on = !(e && e[0] == '2');
#else
        on = e && e[0] == '1';
#endif
        if (nv2a_backend_shadow())
            on = 0;
        if (on)
            glog("[GPUBE] anti-aliased surfaces drawn at the shown size\n");
    }
    return on;
}

static Rt *rt_get(const Nv2aSurface *s)
{
    Rt *r, *victim = &s_rt[0];
    uint32_t w, h, pitch, i;
    int swz = SURF_SWZ(s);

    if (s->bytes_per_pixel != 4 && s->bytes_per_pixel != 2)
        return NULL;
    /* A swizzled surface's size is the format's power-of-two square, not
     * pitch / bpp. */
    w = swz ? SURF_SWZ_W(s) : s->pitch / s->bytes_per_pixel;
    h = swz ? SURF_SWZ_H(s) : s->height;
    pitch = swz ? w * s->bytes_per_pixel : s->pitch;
    if (!w || w > 4096 || !h || h > 4096)
        return NULL;
    if (!guest_range_ok(s->color_va, pitch * h))     /* see guest_range_ok */
        return NULL;
    for (i = 0; i < MAX_RT; i++) {
        r = &s_rt[i];
        if (r->tex && r->va == s->color_va && r->pitch == pitch
                && r->bpp == s->bytes_per_pixel && r->h == h && r->swz == swz)
            return r;
        /* The same bytes in the other layout (rt_relayout). A surface drawn
         * at another size goes through guest memory instead: written back,
         * and the new one reads it in. */
        if (r->tex && r->va == s->color_va && r->bpp == s->bytes_per_pixel
                && r->w == w && r->h == h && r->swz != swz
                && r->pitch == w * r->bpp && pitch == w * r->bpp) {
            if (r->tw != r->w || r->th != r->h) {
                if (reflect_mode() == REFLECT_HALF && reflect_surface(s)) {
                    r->swz = swz;           /* see reflect_mode */
                    r->gen++;
                    return r;
                }
                victim = r;
                break;
            }
            rt_relayout(r, swz);
            return r;
        }
        if (!r->tex || r->last_use < victim->last_use)
            victim = r;
    }
    r = victim;
    if (r->tex) {
        if (r == s_cur_rt)
            s_cur_rt = NULL;
        rt_download(r);
        rt_free(r);
    }
    r->sx = r->sy = 1;
    if (aa_1x() && !swz) {
        if (s->aa_sx > 1 && w % s->aa_sx == 0) r->sx = s->aa_sx;
        if (s->aa_sy > 1 && h % s->aa_sy == 0) r->sy = s->aa_sy;
    }
    if (reflect_mode() == REFLECT_HALF && reflect_surface(s))
        r->sx = r->sy = 2;
    r->tw = w / r->sx;
    r->th = h / r->sy;
    r->tex = rt_new_tex(r->tw, r->th, s->bytes_per_pixel);
    if (!r->tex)
        return NULL;
    r->va = s->color_va;
    r->pitch = pitch;
    r->bpp = s->bytes_per_pixel;
    r->w = w;
    r->h = h;
    r->swz = swz;
    r->fresh = 1;
    r->frame = s_frame - 1;     /* not current this frame */
    glog("[GPUBE] surface %08X..%08X %ux%u %ubpp%s", r->va,
            r->va + rt_bytes(r), r->w, r->h, r->bpp * 8, swz ? " swizzled" : "");
    if (r->tw != r->w || r->th != r->h)
        glog(", drawn at %ux%u", r->tw, r->th);
    glog("\n");
    return r;
}

static Ds *ds_get(uint32_t va, uint32_t w, uint32_t h)
{
    Ds *d, *victim = &s_ds[0];
    uint32_t i;

    for (i = 0; i < MAX_DS; i++) {
        d = &s_ds[i];
        if (d->rb && d->va == va && d->w == w && d->h == h)
            return d;
        if (!d->rb || d->last_use < victim->last_use)
            victim = d;
    }
    d = victim;
    if (d->rb) {
        glDeleteRenderbuffers(1, &d->rb);
        s_att_rb = ~0u;
    }
    memset(d, 0, sizeof *d);
    if (d == s_cur_ds)
        s_cur_ds = NULL;
    glGenRenderbuffers(1, &d->rb);
    glBindRenderbuffer(GL_RENDERBUFFER, d->rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    d->va = va;
    d->w = w;
    d->h = h;
    d->fresh = 1;
    return d;
}

/* Make s (and its depth surface) the current target. Leaving a surface writes
 * it back (queued, rt_queue); arriving at one reads it in, the first time in a
 * frame. Coming back to it later in the frame, the surface already holds what
 * memory would -- its own drawing, whose copy may not have reached memory. */
static int bind(const Nv2aSurface *s, const Nv2aRenderState *rs)
{
    Rt *r = rt_get(s);
    Ds *d = NULL;

    if (!r)
        return 0;
    if (rs && rs->zeta_va)
        d = ds_get(rs->zeta_va, r->tw, r->th);
    if (r != s_cur_rt) {
        if (s_cur_rt && !resident_on())
            rt_queue(s_cur_rt);
        /* Shadow mode keeps the surface's own drawing from frame to frame
         * instead of reading the rasteriser's back in, so the comparison sees
         * this back end's frame and nothing of the other one. */
        s_tm.switches++;
        if (nv2a_backend_shadow() ? r->fresh : r->frame != s_frame) {
            double t0;
            rt_complete(r);     /* memory first, should a copy be queued */
            if (!resident_on() || !rt_in_step(r)) {
                t0 = texstat_now_ms();
                watch_guard(r, 0);
                rt_upload(r);
                if (resident_on()) {
                    r->mem_hash = rt_mem_hash(r);
                    r->mem_known = 1;
                }
                watch_guard(r, 1);
                s_tm.upload_ms += texstat_now_ms() - t0;
            }
        }
        r->fresh = 0;
        r->frame = s_frame;
        s_cur_rt = r;
    }
    r->last_use = ++s_use;
    if (d)
        d->last_use = s_use;
    s_cur_ds = d;
    fbo_attach(r->tex, d ? d->rb : 0);
    if (d && d->fresh) {
        /* A fresh depth buffer reads as far, like a cleared one. */
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
        d->fresh = 0;
    }
    glViewport(0, 0, (GLsizei)r->tw, (GLsizei)r->th);
    return 1;
}

/* ---- Textures ----------------------------------------------------------- */

typedef struct {
    uint32_t off, w, h, pitch, color, palette, cube, levels;
    uint64_t hash;
    uint32_t checked_frame, last_use;
    GLuint tex;
} TexE;

#define MAX_TEX 512
static TexE s_tex[MAX_TEX];
static uint32_t *s_decode;
static size_t s_decode_n;

/* RECOMP_GPUBE_TEXSTATS=1: every 100 flips, which textures were decoded again
 * and why -- new to the cache, or changed in guest memory -- and what the
 * decoding cost. For finding what keeps the NV2A thread in the texture
 * decoder; changes nothing that is drawn. */
typedef struct { uint32_t off, w, h, color, levels, fresh, changed; double ms; } TexStat;
static uint32_t tex_levels(const Nv2aTexture *t);
#define MAX_TEXSTAT 128
static TexStat s_texstat[MAX_TEXSTAT];
static int s_texstat_n, s_texstat_on = -1;
static uint32_t s_texstat_lookups, s_texstat_hashes, s_texstat_flips;
static double s_texstat_hash_ms;

static int texstat_on(void)
{
    if (s_texstat_on < 0)
        s_texstat_on = getenv("RECOMP_GPUBE_TEXSTATS") != NULL;
    return s_texstat_on;
}

static double texstat_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void texstat_note(const Nv2aTexture *t, int fresh, double ms)
{
    int i;
    for (i = 0; i < s_texstat_n; i++)
        if (s_texstat[i].off == t->offset && s_texstat[i].w == t->width
                && s_texstat[i].h == t->height && s_texstat[i].color == t->color)
            break;
    if (i == s_texstat_n) {
        if (s_texstat_n == MAX_TEXSTAT)
            return;
        memset(&s_texstat[i], 0, sizeof s_texstat[i]);
        s_texstat[i].off = t->offset; s_texstat[i].w = t->width;
        s_texstat[i].h = t->height; s_texstat[i].color = t->color;
        s_texstat[i].levels = tex_levels(t);
        s_texstat_n++;
    }
    if (fresh) s_texstat[i].fresh++; else s_texstat[i].changed++;
    s_texstat[i].ms += ms;
}

static int texstat_by_ms(const void *a, const void *b)
{
    double d = ((const TexStat *)b)->ms - ((const TexStat *)a)->ms;
    return d > 0 ? 1 : d < 0 ? -1 : 0;
}

static void texstat_report(void)
{
    double total = 0;
    uint32_t n = 0, mipped = 0;
    int i;

    if (++s_texstat_flips < 100)
        return;
    for (i = 0; i < s_texstat_n; i++) {
        total += s_texstat[i].ms;
        n += s_texstat[i].fresh + s_texstat[i].changed;
        mipped += s_texstat[i].levels > 1;
    }
    qsort(s_texstat, (size_t)s_texstat_n, sizeof s_texstat[0], texstat_by_ms);
    glog("[GPUBE-TEX] %u flips: %u lookups, %u hashed (%.1f ms), %u decoded "
                    "(%.1f ms, %.2f ms/flip), %d distinct, %u with mip levels\n",
            s_texstat_flips, s_texstat_lookups, s_texstat_hashes, s_texstat_hash_ms,
            n, total, total / s_texstat_flips, s_texstat_n, mipped);
    for (i = 0; i < s_texstat_n && i < 12; i++)
        glog("[GPUBE-TEX]   %08X %4ux%-4u fmt %02X  mips %2u  new %3u  changed %3u"
                        "  %7.1f ms\n",
                s_texstat[i].off, s_texstat[i].w, s_texstat[i].h, s_texstat[i].color,
                s_texstat[i].levels, s_texstat[i].fresh, s_texstat[i].changed, s_texstat[i].ms);
    fflush(stderr);
    s_texstat_n = 0;
    s_texstat_flips = s_texstat_lookups = s_texstat_hashes = 0;
    s_texstat_hash_ms = 0;
}

static void tex_invalidate_range(uint32_t va, uint32_t bytes)
{
    uint32_t i;
    for (i = 0; i < MAX_TEX; i++)
        if (s_tex[i].tex && s_tex[i].off >= va && s_tex[i].off < va + bytes)
            s_tex[i].hash = 0, s_tex[i].checked_frame = 0;
}

static uint32_t texel_bytes(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1F:
        return 1;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11:
    case 0x1C: case 0x1D:
        return 2;
    default:
        return 4;
    }
}

/* Swizzled and compressed textures take their size from the format and are
 * addressed in [0,1]; linear ones have a pitch and are addressed in texels.
 * Decided by the format, as the CPU rasteriser does (tex_size_from_format in
 * rc_texel), not by pitch: the pitch register keeps whatever the last linear
 * texture set, so a swizzled font page drawn after a 640-wide linear
 * background arrives with pitch 1280 -- and was scaled as if linear, every
 * glyph sampling a single texel. */
static int tex_normalized(const Nv2aTexture *t)
{
    return d3d8_format_is_swizzled(t->color) || d3d8_format_dxt_block_bytes(t->color);
}

/* The pitch that means something: 0 for a swizzled or compressed texture. */
static uint32_t tex_pitch(const Nv2aTexture *t)
{
    return tex_normalized(t) ? 0 : t->pitch;
}

/* Bytes of a w x h level of a swizzled or compressed texture. */
static uint32_t level_bytes(uint32_t color, uint32_t w, uint32_t h)
{
    if (color == 0x0C)                                      /* DXT1 */
        return ((w + 3) / 4) * ((h + 3) / 4) * 8;
    if (color == 0x0E || color == 0x0F)                     /* DXT3/5 */
        return ((w + 3) / 4) * ((h + 3) / 4) * 16;
    return w * h * texel_bytes(color);
}

/* Bytes of level 0 in guest memory. */
static uint32_t tex_bytes(const Nv2aTexture *t)
{
    if (tex_pitch(t))
        return t->pitch * t->height;
    return level_bytes(t->color, t->width, t->height);
}

/* RECOMP_GPUBE_MIPMAPS=0: level 0 only, sampled with one filter for
 * minifying and magnifying, as before the mip chain was uploaded. */
static int mips_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_MIPMAPS");
        on = !(e && e[0] == '0');
    }
    return on;
}

static uint32_t mip_dim(uint32_t d, uint32_t level)
{
    return (d >> level) ? (d >> level) : 1;
}

/* Levels to upload: the format's MIPMAP_LEVELS for a swizzled or compressed
 * texture (each level swizzled on its own, packed after the one before, as
 * the cube face stride counts them), capped at a full chain. A linear
 * texture has level 0 only. Without the chain every distant floor and wall
 * sampled its full-size level: grainy, and shimmering as the camera moved,
 * where the console filters the title's own smaller levels. */
static uint32_t tex_levels(const Nv2aTexture *t)
{
    uint32_t n = 1, m = t->width > t->height ? t->width : t->height;
    if (!mips_on() || !tex_normalized(t) || t->levels <= 1)
        return 1;
    while ((m >> n) && n < t->levels)
        n++;
    return n;
}

/* Bytes of every uploaded level, for the range and change checks. */
static uint32_t tex_bytes_all(const Nv2aTexture *t)
{
    uint32_t l, n = tex_levels(t), bytes = 0;
    if (n == 1)
        return tex_bytes(t);
    for (l = 0; l < n; l++)
        bytes += level_bytes(t->color, mip_dim(t->width, l), mip_dim(t->height, l));
    return bytes;
}

/* FNV-1a over the texture's bytes; past 256 KB, over 8192 evenly spaced
 * 8-byte words, which catches a re-upload without reading every byte. */
static uint64_t hash_bytes(uint64_t h, uint32_t va, uint32_t bytes)
{
    const uint8_t *p = GUEST(va);
    uint32_t n = bytes / 8, step = n > 32768 ? n / 8192 : 1, i;

    for (i = 0; i < n; i += step) {
        uint64_t v;
        memcpy(&v, p + (size_t)i * 8, 8);
        h = (h ^ v) * 1099511628211ull;
    }
    return h;
}

static uint64_t tex_hash(const Nv2aTexture *t, uint32_t face_stride)
{
    uint64_t h = 1469598103934665603ull;
    uint32_t f, faces = t->cube ? 6 : 1;

    for (f = 0; f < faces; f++)
        h = hash_bytes(h, t->offset + f * face_stride, tex_bytes_all(t));
    if (t->palette)
        h = hash_bytes(h, t->palette, 1024);
    return h ? h : 1;
}

/* Whole-texture decode for the common formats.
 *
 * nv2a_backend_decode_texture goes through the CPU rasteriser's sampler once
 * per texel -- border, wrap, format and a bit-by-bit swizzle deposit for each
 * one. In Driving, where a dozen textures are rewritten every frame (render
 * targets, the 2x-wide back buffer), that was 44 ms a frame on the NV2A
 * thread the title waits on.
 *
 * This produces the same texels from the same helpers (d3d8_swizzle.h, which
 * the sampler uses): the swizzle offset is deposit(x, mask_x) | deposit(y,
 * mask_y), so it is two small tables per texture instead of a loop per texel,
 * and the channel expansions are tables of d3d8_expand_channel. Formats not
 * listed here still go through the sampler. RECOMP_GPUBE_TEXCHECK=1 decodes
 * every texture both ways and reports any texel that differs.
 *
 * Returns 1 decoded, 0 not handled here, -1 the sampler would fail too (a
 * palette format without a palette). */
static uint32_t s_xo[4096], s_yo[4096];
static uint8_t s_e4[16], s_e5[32], s_e6[64];

static int fast_decode(const Nv2aTexture *t, uint32_t *out)
{
    const uint8_t *base = GUEST(t->offset);
    const uint32_t *pal = NULL;
    uint32_t w = t->width, h = t->height, fmt = t->color, x, y;
    int swz;

    if (!s_e6[63]) {
        for (x = 0; x < 16; x++) s_e4[x] = (uint8_t)d3d8_expand_channel(x, 4);
        for (x = 0; x < 32; x++) s_e5[x] = (uint8_t)d3d8_expand_channel(x, 5);
        for (x = 0; x < 64; x++) s_e6[x] = (uint8_t)d3d8_expand_channel(x, 6);
    }
    if (t->cube)
        return 0;
    if (d3d8_format_dxt_block_bytes(fmt)) {
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++)
                d3d8_dxt_decode_texel(base, fmt, x, y, w, &out[(size_t)y * w + x]);
        return 1;
    }

    /* The swizzled formats decode as their linear twins (the sampler's
     * linear_twin); 0x0B, the palette format, is only ever swizzled. */
    swz = d3d8_format_is_swizzled(fmt);
    if (swz) {
        switch (fmt) {
        case 0x02: fmt = 0x10; break;
        case 0x03: fmt = 0x1C; break;
        case 0x04: fmt = 0x1D; break;
        case 0x05: fmt = 0x11; break;
        case 0x06: fmt = 0x12; break;
        case 0x07: fmt = 0x1E; break;
        case 0x0B: break;
        default:   return 0;
        }
    } else if (fmt != 0x10 && fmt != 0x11 && fmt != 0x12 && fmt != 0x1C
               && fmt != 0x1D && fmt != 0x1E) {
        return 0;
    }
    if (fmt == 0x0B) {
        if (!t->palette)
            return -1;
        pal = (const uint32_t *)GUEST(t->palette);
    }
    if (swz) {
        uint32_t mx, my;
        xbox_swizzle_masks(w, h, &mx, &my);
        for (x = 0; x < w; x++) s_xo[x] = swizzle_deposit(x, mx);
        for (y = 0; y < h; y++) s_yo[y] = swizzle_deposit(y, my);
    }

    for (y = 0; y < h; y++) {
        const uint8_t *row = swz ? base : base + (size_t)y * t->pitch;
        uint32_t *o = out + (size_t)y * w;
        for (x = 0; x < w; x++) {
            uint32_t i = swz ? (s_xo[x] | s_yo[y]) : x, v;
            switch (fmt) {
            case 0x12:                                      /* A8R8G8B8 */
                o[x] = ((const uint32_t *)row)[i];
                break;
            case 0x1E:                                      /* X8R8G8B8 */
                o[x] = ((const uint32_t *)row)[i] | 0xFF000000u;
                break;
            case 0x11:                                      /* R5G6B5 */
                v = ((const uint16_t *)row)[i];
                o[x] = 0xFF000000u | ((uint32_t)s_e5[(v >> 11) & 0x1F] << 16)
                     | ((uint32_t)s_e6[(v >> 5) & 0x3F] << 8) | s_e5[v & 0x1F];
                break;
            case 0x10:                                      /* A1R5G5B5 */
            case 0x1C:                                      /* X1R5G5B5 */
                v = ((const uint16_t *)row)[i];
                o[x] = (fmt == 0x1C || (v & 0x8000u) ? 0xFF000000u : 0u)
                     | ((uint32_t)s_e5[(v >> 10) & 0x1F] << 16)
                     | ((uint32_t)s_e5[(v >> 5) & 0x1F] << 8) | s_e5[v & 0x1F];
                break;
            case 0x1D:                                      /* A4R4G4B4 */
                v = ((const uint16_t *)row)[i];
                o[x] = ((uint32_t)s_e4[(v >> 12) & 0xF] << 24)
                     | ((uint32_t)s_e4[(v >> 8) & 0xF] << 16)
                     | ((uint32_t)s_e4[(v >> 4) & 0xF] << 8) | s_e4[v & 0xF];
                break;
            default:                                        /* 0x0B, P8 */
                o[x] = pal[row[i]];
                break;
            }
        }
    }
    return 1;
}

static uint32_t *s_check;
static size_t s_check_n;
static uint32_t s_check_tex, s_check_bad;

static int decode_into(const Nv2aTexture *t)
{
    static int check = -1;
    size_t n = (size_t)t->width * t->height;
    int r;

    if (s_decode_n < n) {
        free(s_decode);
        s_decode_n = n;
        s_decode = (uint32_t *)malloc(s_decode_n * 4);
        if (!s_decode) {
            s_decode_n = 0;
            return 0;
        }
    }
    r = fast_decode(t, s_decode);
    if (r < 0)
        return 0;
    if (!r)
        return nv2a_backend_decode_texture(t, s_decode);

    if (check < 0)
        check = getenv("RECOMP_GPUBE_TEXCHECK") != NULL;
    if (check) {
        size_t i;
        if (s_check_n < n) {
            free(s_check);
            s_check_n = n;
            s_check = (uint32_t *)malloc(n * 4);
            if (!s_check) {
                s_check_n = 0;
                return 1;
            }
        }
        s_check_tex++;
        if (nv2a_backend_decode_texture(t, s_check) && memcmp(s_check, s_decode, n * 4)) {
            for (i = 0; i < n && s_check[i] == s_decode[i]; i++)
                ;
            if (s_check_bad++ < 32)
                glog("[GPUBE-TEXCHECK] MISMATCH %08X %ux%u fmt %02X pitch %u: "
                                "texel (%u,%u) fast %08X sampler %08X\n",
                        t->offset, t->width, t->height, t->color, t->pitch,
                        (unsigned)(i % t->width), (unsigned)(i / t->width),
                        s_decode[i], s_check[i]);
            memcpy(s_decode, s_check, n * 4);     /* draw what the sampler gives */
        }
    }
    return 1;
}

/* Whether [va, va + bytes) is guest memory: the 64 MB of RAM or its view in
 * the contiguous window at 0x80000000. A texture descriptor the executor
 * decoded from a desynchronised pushbuffer can name any address, and hashing
 * or decoding it then faulted the whole process (seen in the driving
 * missions); such a texture is skipped instead, as the executor's own reads
 * are bounds-checked. */
static int guest_range_ok(uint32_t va, uint32_t bytes)
{
    const uint32_t ram = 64u * 1024u * 1024u;
    uint32_t base = va >= 0x80000000u ? 0x80000000u : 0u;
    uint32_t off = va - base;
    return bytes <= ram && off <= ram - bytes;
}

static int tex_range_ok(const Nv2aTexture *t)
{
    uint32_t bytes = tex_bytes_all(t), faces = t->cube ? 6u : 1u;
    if (t->cube) {
        uint32_t stride = nv2a_backend_cube_face_stride(t);
        if (!guest_range_ok(t->offset, stride * 5u + bytes))
            return 0;
    } else if (!guest_range_ok(t->offset, bytes * faces)) {
        return 0;
    }
    return !t->palette || guest_range_ok(t->palette, 1024);
}

/* Whether texture t reads surface r exactly as it is: the same bytes, layout
 * and size, in A8R8G8B8, whose decode (fast_decode) copies texels unchanged
 * into the same B8G8R8A8 a surface is drawn in, or, resident, in R5G6B5,
 * whose decode rt_snapshot does. Not the current target (GL cannot sample
 * what it draws into either), and only a surface made current
 * this frame, which therefore holds memory's contents plus its own drawing
 * (or, resident, one whose memory the CPU has not written since).
 * Any other view of a surface's memory -- Nightfire samples a linear 16-bit
 * one as a swizzled texture -- reads guest memory, as before. */
/* Resident, the surface holds the newest pixels whenever the CPU has not
 * written its memory since the two were last in step. */
static int rt_newest(Rt *r)
{
    return r->frame == s_frame
        || (resident_on() && rt_in_step(r));
}

static int rt_samples_as(Rt *r, const Nv2aTexture *t)
{
    if (nv2a_backend_shadow() || !rt_newest(r))
        return 0;
    if (t->cube || t->offset != r->va || t->width != r->w || t->height != r->h)
        return 0;
    if (r->bpp == 2)
        return resident_on() && !safe(SAFE_RT16) && tex_levels(t) == 1
            && ((t->color == 0x05 && r->swz)
                || (t->color == 0x11 && !r->swz && t->pitch == r->pitch));
    return (t->color == 0x06 && r->swz)                         /* swizzled */
        || (t->color == 0x12 && !r->swz && t->pitch == r->pitch); /* linear */
}

/* Whether texture t reads surface r's bytes in the other layout, in the same
 * format: A8R8G8B8 (0x06 swizzled, 0x12 linear) over a 32-bit surface,
 * R5G6B5 (0x05, 0x11) over a 16-bit one, same size, one level. The
 * relayout pass then makes the texture (rt_snapshot). */
static int rt_reads_relaid(Rt *r, const Nv2aTexture *t)
{
    int tswz = d3d8_format_is_swizzled(t->color);
    if (r->tw != r->w || r->th != r->h)
        return 0;
    if (t->cube || t->offset != r->va || t->width != r->w || t->height != r->h
            || tswz == r->swz || tex_levels(t) > 1)
        return 0;
    if (!tswz && t->pitch != r->w * r->bpp)
        return 0;
    if (!(r->bpp == 4 && (t->color == 0x06 || t->color == 0x12))
            && !(r->bpp == 2 && (t->color == 0x05 || t->color == 0x11)))
        return 0;
    return r->frame == s_frame || rt_in_step(r);
}

/* A texture over a surface's memory: the surface itself when that reads the
 * same (rt_samples_as), else 0 after its queued copy, if any, has reached
 * memory for the texture to read. */
static GLuint tex_from_surface(const Nv2aTexture *t)
{
    uint32_t i, lo = t->offset, hi;

    hi = lo + (t->cube ? 6u * nv2a_backend_cube_face_stride(t) : tex_bytes_all(t));
    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        if (!r->tex || r->va >= hi || r->va + rt_bytes(r) <= lo)
            continue;
        if (rt_samples_as(r, t) && r != s_cur_rt && r->bpp == 4)
            return r->tex;
        if (resident_on()) {
            GLuint v = 0;
            if (rt_samples_as(r, t))
                v = rt_snapshot(r, 2);
            else if (rt_reads_relaid(r, t))
                v = rt_snapshot(r, r->swz ? 0 : 1);
            if (v)
                return v;
        }
        if (resident_on()) {
            if (r->dirty || r->pending) {
                static int shown;
                s_tm.forced++;
                if (timing_on() && shown++ < 40)
                    glog("[GPUBE-TIME] readback at once: surface %08X %ux%u %ubpp%s for texture "
                         "%08X %ux%u fmt %02X pitch %u (frame %u, current %d, in step %d)\n",
                         r->va, r->w, r->h, r->bpp * 8,
                         r->swz ? " swizzled" : "", t->offset, t->width, t->height, t->color,
                         t->pitch, s_frame, r == s_cur_rt,
                         r->mem_known ? rt_mem_hash(r) == r->mem_hash : -1);
            }
            rt_download(r);
            watch_guard(r, 0);  /* the texture decoder reads it next */
        } else {
            rt_complete(r);
        }
    }
    return 0;
}

static int tex_is(const TexE *c, const Nv2aTexture *t, uint32_t cube, uint32_t levels)
{
    return c->tex && c->off == t->offset && c->w == t->width && c->h == t->height
        && c->pitch == tex_pitch(t) && c->color == t->color
        && c->palette == t->palette && c->cube == cube && c->levels == levels;
}

/* Where each texture was found last, by 10 bits of a hash of its addresses:
 * the cache is searched only when it is not there any more. */
static uint16_t s_tex_at[1 << 10];

static GLuint tex_get(const Nv2aTexture *t)
{
    uint16_t *at = &s_tex_at[((t->offset ^ t->palette >> 6) * 2654435761u) >> 22];
    TexE *e = &s_tex[*at], *victim = &s_tex[0];
    uint32_t i, stride = 0, cube = t->cube ? 1 : 0, levels = tex_levels(t);
    GLenum target;
    uint64_t h;
    int fresh;
    double t0 = 0;

    if (!t->width || !t->height || t->width > 4096 || t->height > 4096)
        return 0;
    if (!tex_range_ok(t))
        return 0;
    {
        GLuint v = tex_from_surface(t);
        if (v)
            return v;
    }
    if (texstat_on())
        s_texstat_lookups++;
    if (cube && t->width != t->height)
        cube = 0;
    if (!tex_is(e, t, cube, levels)) {
        e = NULL;
        for (i = 0; i < MAX_TEX; i++) {
            TexE *c = &s_tex[i];
            if (tex_is(c, t, cube, levels)) {
                e = c;
                break;
            }
            if (!c->tex || c->last_use < victim->last_use)
                victim = c;
        }
        *at = (uint16_t)((e ? e : victim) - s_tex);
    }
    if (e && e->checked_frame == s_frame) {
        e->last_use = ++s_use;
        return e->tex;
    }
    if (cube)
        stride = nv2a_backend_cube_face_stride(t);
    if (texstat_on())
        t0 = texstat_now_ms();
    {
        Nv2aTexture k = *t;
        k.cube = cube;
        h = tex_hash(&k, stride);
    }
    if (texstat_on()) {
        s_texstat_hashes++;
        s_texstat_hash_ms += texstat_now_ms() - t0;
    }
    if (e && e->hash == h) {
        e->checked_frame = s_frame;
        e->last_use = ++s_use;
        return e->tex;
    }
    fresh = !e;
    if (texstat_on())
        t0 = texstat_now_ms();
    target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    if (!e) {
        uint32_t f, l;
        e = victim;
        if (e->tex) {
            tex_forget(e->tex);
            glDeleteTextures(1, &e->tex);
        }
        memset(e, 0, sizeof *e);
        glGenTextures(1, &e->tex);
        if (!e->tex)
            return 0;
        tex_bind(UNIT_SCRATCH, target, e->tex);
        /* Complete with exactly the levels uploaded: a sampler's mip filter
         * then never reaches a level that is not there. */
        glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, (GLint)levels - 1);
        for (f = 0; f < (cube ? 6u : 1u); f++)
            for (l = 0; l < levels; l++)
                glTexImage2D(cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D,
                             (GLint)l, GL_RGBA8, (GLsizei)mip_dim(t->width, l),
                             (GLsizei)mip_dim(t->height, l), 0, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
        if (check_on()) {
            static int shown;
            if (shown++ < 200)
                glog("[GPUBE] texture %08X %ux%u fmt %02X pitch %u levels %u%s\n", t->offset,
                     t->width, t->height, t->color, t->pitch, levels, cube ? " cube" : "");
        }
        e->off = t->offset; e->w = t->width; e->h = t->height;
        e->pitch = tex_pitch(t); e->color = t->color;
        e->palette = t->palette; e->cube = cube; e->levels = levels;
    }
    tex_bind(UNIT_SCRATCH, target, e->tex);
    s_tm.decodes++;
    {
        double td = texstat_now_ms();
        /* Each face, then each level after the one before it. */
        uint32_t f, l;
        for (f = 0; f < (cube ? 6u : 1u); f++) {
            Nv2aTexture lv = *t;
            lv.offset = t->offset + f * stride;
            lv.cube = 0;
            for (l = 0; l < levels; l++) {
                lv.width = mip_dim(t->width, l);
                lv.height = mip_dim(t->height, l);
                if (!decode_into(&lv))
                    return 0;
                glTexSubImage2D(cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D,
                                (GLint)l, 0, 0, (GLsizei)lv.width, (GLsizei)lv.height,
                                GL_BGRA, GL_UNSIGNED_BYTE, s_decode);
                lv.offset += level_bytes(t->color, lv.width, lv.height);
            }
        }
        s_tm.decode_ms += texstat_now_ms() - td;
    }
    e->hash = h;
    e->checked_frame = s_frame;
    e->last_use = ++s_use;
    if (texstat_on())
        texstat_note(t, fresh, texstat_now_ms() - t0);
    return e->tex;
}

/* ---- State -------------------------------------------------------------- */

/* NV2A's blend, compare and stencil values are OpenGL's own enums: they go
 * through as they are when GL knows them, else as the D3D11 file's
 * defaults. */
static GLenum blend_factor(uint32_t gl)
{
    switch (gl) {
    case 0: case 1:
    case 0x300: case 0x301: case 0x302: case 0x303: case 0x304:
    case 0x305: case 0x306: case 0x307: case 0x308:
    case 0x8001: case 0x8002: case 0x8003: case 0x8004:
        return gl;
    default:
        return GL_ONE;
    }
}

static GLenum blend_op(uint32_t gl)
{
    switch (gl) {
    case 0x800A: case 0x800B: case 0x8007: case 0x8008:
        return gl;
    default:
        return GL_FUNC_ADD;
    }
}

static GLenum cmp_func(uint32_t gl)
{
    return (gl >= 0x200 && gl <= 0x207) ? gl : GL_ALWAYS;
}

static GLenum stencil_op(uint32_t gl)
{
    switch (gl) {
    case 0: case 0x1E01: case 0x1E02: case 0x1E03: case 0x150A: case 0x8507: case 0x8508:
        return gl;
    default:
        return GL_KEEP;
    }
}

static GLint addr_mode(uint32_t nv)
{
    switch (nv) {
    case 1:  return GL_REPEAT;
    case 2:  return GL_MIRRORED_REPEAT;
    case 4:  return GL_CLAMP_TO_BORDER;     /* border colour 0, as D3D11's */
    default: return GL_CLAMP_TO_EDGE;
    }
}

/* Sampler objects by their parameters: a frame uses a handful. */
#define STATE_CACHE 256
typedef struct { GLint min, mag, wrap_s, wrap_t; float bias, max_lod; } SampD;
typedef struct { SampD d; GLuint s; } SampE;
static SampE s_samp[STATE_CACHE];
static int   s_nsamp;

static GLuint sampler(const Nv2aTexture *t)
{
    SampD d;
    /* Without the mip chain (RECOMP_GPUBE_MIPMAPS=0) as rc_texel does it:
     * tent (bilinear) for MAG 2, or MIN 2/4/6; nearest otherwise. */
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int i;

    memset(&d, 0, sizeof d);
    if (mips_on()) {
        /* As the title set them. MIN: 1 box and 2 tent at LOD 0; 3/4 box/tent
         * from the nearest level, 5/6 between the two nearest; 7 convolution
         * at LOD 0, taken as tent. MAG: 1 box, 2 tent, 4 convolution (tent).
         * The bias is MIPMAP_LOD_BIAS, signed 5.8 fixed point in bits 0-12. */
        int min_lin = min == 2 || min == 4 || min == 6 || min == 7;
        int mag_lin = mag == 2 || mag == 4;
        int mip_lin = min == 5 || min == 6;
        d.min = min_lin ? (mip_lin ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST)
                        : (mip_lin ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST);
        d.mag = mag_lin ? GL_LINEAR : GL_NEAREST;
        d.bias = (float)((int32_t)(t->filter << 19) >> 19) / 256.0f;
        d.max_lod = (min >= 3 && min <= 6) ? 1000.0f : 0.0f;
    } else {
        int lin = mag == 2 || min == 2 || min == 4 || min == 6;
        d.min = lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST;
        d.mag = lin ? GL_LINEAR : GL_NEAREST;
        d.max_lod = 1000.0f;
    }
    d.wrap_s = addr_mode(t->addr_u);
    d.wrap_t = addr_mode(t->addr_v);
    for (i = 0; i < s_nsamp; i++)
        if (!memcmp(&s_samp[i].d, &d, sizeof d))
            return s_samp[i].s;
    if (s_nsamp == STATE_CACHE)
        return s_samp[0].s;
    s_samp[s_nsamp].d = d;
    glGenSamplers(1, &s_samp[s_nsamp].s);
    glSamplerParameteri(s_samp[s_nsamp].s, GL_TEXTURE_MIN_FILTER, d.min);
    glSamplerParameteri(s_samp[s_nsamp].s, GL_TEXTURE_MAG_FILTER, d.mag);
    glSamplerParameteri(s_samp[s_nsamp].s, GL_TEXTURE_WRAP_S, d.wrap_s);
    glSamplerParameteri(s_samp[s_nsamp].s, GL_TEXTURE_WRAP_T, d.wrap_t);
    glSamplerParameteri(s_samp[s_nsamp].s, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    glSamplerParameterf(s_samp[s_nsamp].s, GL_TEXTURE_LOD_BIAS, d.bias);
    glSamplerParameterf(s_samp[s_nsamp].s, GL_TEXTURE_MAX_LOD, d.max_lod);
    return s_samp[s_nsamp++].s;
}

/* ---- Back end calls ----------------------------------------------------- */

static float zscale(const Nv2aRenderState *rs)
{
    /* SET_CLIP_MAX holds the depth buffer's full scale: 0xFFFFFF for Z24,
     * 0xFFFF for Z16. */
    return (rs && rs->depth_max > 1.0f) ? rs->depth_max : 16777215.0f;
}

/* The title's polygon offset (SET_POLY_OFFSET_FILL_ENABLE,
 * SET_POLYGON_OFFSET_SCALE_FACTOR/_BIAS), with glPolygonOffset's meaning:
 * factor times the depth slope plus units of the depth buffer's smallest
 * step. Ours is D24 whatever the title's, so a unit is 2^-24 as on the
 * console's Z24, and 256 of them for a Z16 surface. Without it a decal on a
 * wall -- the shadow behind the barrels in The Exchange's courtyard -- sat at
 * the wall's own depth and the two took turns winning the depth test.
 * RECOMP_GPUBE_POLY_OFFSET=0 leaves it out, as before. */
static void raster_state(const Nv2aRenderState *rs)
{
    static int on = -1, shown;
    float bias, slope;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_POLY_OFFSET");
        on = !(e && e[0] == '0');
    }
    if (!on || !rs || !rs->poly_offset_fill) {
        glDisable(GL_POLYGON_OFFSET_FILL);
        return;
    }
    bias = (float)lrintf(rs->poly_offset_units * (zscale(rs) > 70000.0f ? 1.0f : 256.0f));
    slope = rs->poly_offset_factor;
    if (bias == 0.0f && slope == 0.0f) {
        glDisable(GL_POLYGON_OFFSET_FILL);
        return;
    }
    if (shown++ < 4)
        glog("[GPUBE] polygon offset: factor %g units %g (depth bias %g)\n",
                slope, rs->poly_offset_units, bias);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(slope, bias);
}

/* The rasterizer state for a draw, with the scissor set to the title's window
 * clip (SET_WINDOW_CLIP, Nv2aRenderState.window_*), else to the whole surface.
 * Split-screen sets it to one player's half before each of that player's
 * passes; without it their triangles reached into the other half. Surface
 * rows are framebuffer rows here, so the rectangle goes in as it is.
 * RECOMP_GPUBE_WINDOW_CLIP=0 leaves it out (the whole surface always). */
static void raster_clip(const Nv2aRenderState *rs)
{
    static int on = -1;
    int32_t w = s_cur_rt ? (int32_t)s_cur_rt->tw : 16384;
    int32_t h = s_cur_rt ? (int32_t)s_cur_rt->th : 16384;
    int32_t sx = s_cur_rt ? (int32_t)s_cur_rt->sx : 1, sy = s_cur_rt ? (int32_t)s_cur_rt->sy : 1;
    int32_t x0 = 0, y0 = 0, x1 = w, y1 = h;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WINDOW_CLIP");
        on = !(e && e[0] == '0');
    }
    if (on && rs && rs->window_clip) {
        x0 = (int32_t)rs->window_x0 / sx;
        y0 = (int32_t)rs->window_y0 / sy;
        x1 = ((int32_t)rs->window_x1 + sx - 1) / sx;
        y1 = ((int32_t)rs->window_y1 + sy - 1) / sy;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
    }
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0);
    raster_state(rs);
}

/* reflect_mode alt: the reflection map's clears and draws on odd frames
 * are left out; it keeps the last frame's picture (and layout). */
static int reflect_skip(const Nv2aSurface *s)
{
    if (reflect_mode() != REFLECT_ALT || !(s_frame & 1) || !reflect_surface(s))
        return 0;
    s_tm.skipped++;
    return 1;
}

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    if (s_log_draws)
        glog("[GPUBE-DRAW] #%u -> %08X pitch %u clip %ux%u %s  clear %X argb %08X "
                        "zstencil %08X zeta %08X\n",
                s_log_seq++, s->color_va, s->pitch, s->width, s->height,
                SURF_SWZ(s) ? "swizzled" : "linear", flags, argb, zstencil, rs->zeta_va);
    if (reflect_skip(s))
        return;
    if (!device_up() || !bind(s, rs))
        return;
    s_tm.clears++;
    /* A clear ignores the scissor and the write masks, as D3D11's does. */
    glDisable(GL_SCISSOR_TEST);
    if (flags & 0xF0) {
        float c[4] = { ((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f,
                       (argb & 0xFF) / 255.0f, ((argb >> 24) & 0xFF) / 255.0f };
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        td_begin("clear colour");
        glClearBufferfv(GL_COLOR, 0, c);
        td_end();
        s_cur_rt->dirty = s_cur_rt->drawn = 1;
        s_cur_rt->gen++;
    }
    if ((flags & 0x3) && s_cur_ds) {
        float depth;
        GLint st;
        if (zscale(rs) > 70000.0f) {
            depth = (float)(zstencil >> 8) / 16777215.0f;
            st = (GLint)(zstencil & 0xFF);
        } else {
            depth = (float)(zstencil & 0xFFFF) / 65535.0f;
            st = 0;
        }
        glDepthMask(GL_TRUE);
        glStencilMask(0xFF);
        td_begin("clear depth/stencil");
        if ((flags & 0x3) == 0x3)
            glClearBufferfi(GL_DEPTH_STENCIL, 0, depth, st);
        else if (flags & 1)
            glClearBufferfv(GL_DEPTH, 0, &depth);
        else
            glClearBufferiv(GL_STENCIL, 0, &st);
        td_end();
    }
    gl_check("clear");
}

static void set_output_state(const Nv2aRenderState *rs)
{
    int have_ds = s_cur_ds != NULL;

    if (rs->blend_enable) {
        glEnable(GL_BLEND);
        glBlendFunc(blend_factor(rs->blend_src), blend_factor(rs->blend_dst));
        glBlendEquation(blend_op(rs->blend_eq));
        glBlendColor(((rs->blend_color >> 16) & 0xFF) / 255.0f,
                     ((rs->blend_color >> 8) & 0xFF) / 255.0f,
                     (rs->blend_color & 0xFF) / 255.0f,
                     ((rs->blend_color >> 24) & 0xFF) / 255.0f);
    } else {
        glDisable(GL_BLEND);
    }
    glColorMask((rs->color_mask & 0x00010000u) != 0, (rs->color_mask & 0x00000100u) != 0,
                (rs->color_mask & 0x00000001u) != 0, (rs->color_mask & 0x01000000u) != 0);
    if (have_ds && rs->depth_test_enable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(cmp_func(rs->depth_func));
        glDepthMask(rs->depth_write ? GL_TRUE : GL_FALSE);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    if (have_ds && rs->stencil_enable) {
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(cmp_func(rs->stencil_func), (GLint)(rs->stencil_ref & 0xFF),
                      rs->stencil_func_mask & 0xFF);
        glStencilMask(rs->stencil_write_mask & 0xFF);
        glStencilOp(stencil_op(rs->stencil_fail), stencil_op(rs->stencil_zfail),
                    stencil_op(rs->stencil_zpass));
    } else {
        glDisable(GL_STENCIL_TEST);
    }
}

/* The title's W-buffer (Nv2aRenderState.z_perspective): depth from each
 * pixel's w, mapped from [SET_CLIP_MIN, SET_CLIP_MAX], as the NV2A stores it,
 * instead of the z the vertex carries. Nightfire's main game sets it
 * (SET_CONTROL0 0x00110001). Taking z made distant surfaces that nearly
 * coincide -- the snow-crusted wall behind the barrels in The Exchange's
 * courtyard and what lies on it -- trade places as the camera moved, where
 * the console's depth, linear in distance, still told them apart. Writing
 * depth from the pixel shader costs the early depth test for these draws.
 * RECOMP_GPUBE_WBUFFER=0 keeps z, as before. */
static int wbuf_on(const Nv2aRenderState *rs)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WBUFFER");
        on = !(e && e[0] == '0');
    }
    return on && rs && rs->z_perspective && rs->depth_max > 0.0f
        && s_fs_simple[2] && s_fs_simple[3];
}

/* wd for wbuf_on. The main game sets SET_CLIP_MIN = SET_CLIP_MAX = 16777215
 * (see the near plane in nv2a_pb_exec.c), a range with nothing in it; w is
 * then mapped from [0, clip max]. The first batches' w and z ranges go to the
 * log, to see what units the title's w comes in. */
static void wbuf_fill(Consts *k, const Nv2aRenderState *rs, const Nv2aBatch *b)
{
    static int shown;
    float lo_clip;
    memset(k->wd, 0, sizeof k->wd);
    if (!wbuf_on(rs))
        return;
    lo_clip = rs->depth_max > rs->depth_min ? rs->depth_min : 0.0f;
    k->wd[0] = lo_clip;
    k->wd[1] = 1.0f / (rs->depth_max - lo_clip);
    if (shown < 8 && b->count >= 30) {
        float wlo = 1e30f, whi = 0.0f, zlo = 1e30f, zhi = -1e30f;
        uint32_t i;
        for (i = 0; i < b->count; i++) {
            float r = b->full ? b->full[i].rhw : b->vertices[i].rhw;
            float z = b->full ? b->full[i].z : b->vertices[i].z;
            float w = r > 0.0f ? 1.0f / r : 0.0f;
            if (w < wlo) wlo = w;
            if (w > whi) whi = w;
            if (z < zlo) zlo = z;
            if (z > zhi) zhi = z;
        }
        glog("[GPUBE] W-buffer: clip %g..%g (mapped from %g), batch of %u: "
                        "w %g..%g  z %g..%g\n", rs->depth_min, rs->depth_max, lo_clip,
                b->count, wlo, whi, zlo, zhi);
        shown++;
    }
}

/* Surface pixels to clip space: x as D3D11's, y the other way up (surface row
 * 0 at the bottom of GL's window, which is framebuffer row 0). */
static void fill_vp_alpha(Consts *k, const Nv2aRenderState *rs)
{
    k->vp[0] = 2.0f / (float)s_cur_rt->w;
    k->vp[1] = 2.0f / (float)s_cur_rt->h;
    k->vp[2] = 1.0f / zscale(rs);
    k->vp[3] = 0.0f;
    k->tx[0] = k->tx[1] = 0.0f;
    k->tx[2] = (float)(rs->alpha_ref & 0xFF);
    k->tx[3] = rs->alpha_test_enable && rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
             ? (float)(rs->alpha_func - 0x200) : 7.0f;
}

/* Draws by path since the last shadow report: 0 stage 0 textured, 1 untextured,
 * 2 register combiners, 3 a texture the simple path could not get, 4 a
 * combiner stage texture it could not get. */
static uint32_t s_path[5];

static void log_draw(const char *path, const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    uint32_t st;

    glog("[GPUBE-DRAW] #%u -> %08X pitch %u clip %ux%u %s  ", s_log_seq, s->color_va,
            s->pitch, s->width, s->height,
            SURF_SWZ(s) ? "swizzled" : "linear");
    fprintf(stderr, "%s %u verts  alpha %u/%X/%u  blend %u %X %X eq %X  "
                    "depth %u/%X/%u  mask %08X  stencil %u",
            path, b->count, rs->alpha_test_enable, rs->alpha_func, rs->alpha_ref,
            rs->blend_enable, rs->blend_src, rs->blend_dst, rs->blend_eq,
            rs->depth_test_enable, rs->depth_func, rs->depth_write, rs->color_mask,
            rs->stencil_enable);
    if (b->full) {
        const Nv2aVertexFull *v = b->full;
        fprintf(stderr, "\n[GPUBE-DRAW]     rc: stages %u final %08X %08X program %08X  "
                        "v0 pos %.1f %.1f %.4f rhw %.4f d0 %.2f %.2f %.2f %.2f",
                b->combiner->control & 0xFF, b->combiner->final0, b->combiner->final1,
                b->combiner->stage_program, v->x, v->y, v->z, v->rhw,
                v->d0[0], v->d0[1], v->d0[2], v->d0[3]);
        for (st = 0; st < 4; st++) {
            const Nv2aTexture *t = &b->stage[st];
            if (!((b->stage_valid >> st) & 1))
                continue;
            fprintf(stderr, "\n[GPUBE-DRAW]     stage %u: %08X %ux%u fmt %02X pitch %u addr %u/%u "
                            "filter %08X  v0 tc %.4f %.4f %.4f %.4f  v1 tc %.4f %.4f",
                    st, t->offset, t->width, t->height, t->color, t->pitch, t->addr_u,
                    t->addr_v, t->filter, v[0].tc[st][0], v[0].tc[st][1], v[0].tc[st][2],
                    v[0].tc[st][3], v[1].tc[st][0], v[1].tc[st][1]);
        }
    } else if (b->texture) {
        const Nv2aTexture *t = b->texture;
        fprintf(stderr, "\n[GPUBE-DRAW]     tex %08X %ux%u fmt %02X pitch %u  v0 uv %.2f %.2f",
                t->offset, t->width, t->height, t->color, t->pitch,
                b->vertices[0].u, b->vertices[0].v);
    }
    fputc('\n', stderr);
    s_log_seq++;
}

/* The combiner setup and stage textures of a combiner batch, for the full
 * pixel shader (draw_full, draw_program), bound to units 0-3 (2D) and 4-7
 * (cube) with their samplers -- every unit, so none still holds a surface
 * that is now the target. */
static void full_consts(const Nv2aBatch *b, FullConsts *pf)
{
    const Nv2aCombiner *rc = b->combiner;
    GLuint t2[4] = { 0, 0, 0, 0 }, tc[4] = { 0, 0, 0, 0 }, smp[4] = { 0, 0, 0, 0 };
    FullConsts f;
    uint32_t st, i;

    memset(&f, 0, sizeof f);
    for (i = 0; i < 8; i++) {
        f.cw[i][0] = rc->color_icw[i];
        f.cw[i][1] = rc->alpha_icw[i];
        f.cw[i][2] = rc->color_ocw[i];
        f.cw[i][3] = rc->alpha_ocw[i];
        nv2a_rc_unpack(rc->factor0[i], f.fac0[i]);
        nv2a_rc_unpack(rc->factor1[i], f.fac1[i]);
    }
    f.fin[0] = rc->final0;
    f.fin[1] = rc->final1;
    f.fin[2] = rc->control;
    f.fin[3] = rc->stage_program;
    nv2a_rc_unpack(rc->final_c0, f.fc0);
    nv2a_rc_unpack(rc->final_c1, f.fc1);
    memcpy(f.fogc, b->fog_color, sizeof f.fogc);
    f.stg[0] = b->clip_plane_mode;
    for (st = 0; st < 4; st++) {
        const Nv2aTexture *t = &b->stage[st];
        GLuint v;
        if (!((b->stage_valid >> st) & 1))
            continue;
        v = tex_get(t);
        if (!v) {
            s_path[4]++;
            continue;
        }
        f.stg[1] |= 1u << st;
        if (t->cube && t->width == t->height) {
            f.stg[2] |= 1u << st;
            tc[st] = v;
        } else {
            t2[st] = v;
        }
        /* rc_texel: a swizzled or compressed texture is addressed in [0,1],
         * a linear one in texels (tex_normalized). */
        f.tsc[st][0] = tex_normalized(t) ? 1.0f : 1.0f / (float)t->width;
        f.tsc[st][1] = tex_normalized(t) ? 1.0f : 1.0f / (float)t->height;
        smp[st] = sampler(t);
    }
    for (st = 0; st < 4; st++) {
        tex_bind((int)st, GL_TEXTURE_2D, t2[st]);
        tex_bind(4 + (int)st, GL_TEXTURE_CUBE_MAP, tc[st]);
        samp_bind((int)st, smp[st]);
        samp_bind(4 + (int)st, smp[st]);
    }
    *pf = f;
}

/* Text built piece by piece (the generated shaders). */
typedef struct { char *p; size_t cap, len; } Txt;

static void tx(Txt *t, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (t->len >= t->cap)
        return;
    va_start(ap, fmt);
    n = vsnprintf(t->p + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    t->len = n < 0 || (size_t)n >= t->cap - t->len ? t->cap : t->len + (size_t)n;
}


/* ---- Pixel shaders made for one combiner setup -------------------------
 *
 * The general full pixel shader (s_glsl_full_uber) reads the combiner setup
 * from uniforms and walks it per pixel: eight stages in a loop, every input
 * through a switch over the sixteen registers. On the Switch's GPU that was
 * most of the frame. rc_glsl writes the same arithmetic as straight-line
 * GLSL for one setup -- stages, inputs and their mappings, outputs, final
 * combiner, texture modes, which stages have a texture and which are cubes
 * -- with the constant colours, fog colour and texture scales still read
 * from UF. Same operations in the same order: the result is the general
 * shader's, which RECOMP_GPUBE_RC_CHECK=1 checks (rc_check).
 *
 * A setup's shader is made once (key: a hash of the setup), here, at once:
 * about 20 ms on the Switch. With RECOMP_GPUBE_ASYNC_COMPILE=1, on a compile
 * thread with a context of its own sharing this one's objects (nf_gl_worker),
 * the general shader drawing until it is ready (see rc_worker_start).
 * RECOMP_GPUBE_RC_SPECIAL=0 keeps the general shader for everything. */
static const char s_glsl_rc_helpers[] =
"float mi0(float x) { return max(x, 0.0); }\n"
"vec3  mi0(vec3 x)  { return max(x, 0.0); }\n"
"float mi1(float x) { return 1.0 - clamp(x, 0.0, 1.0); }\n"
"vec3  mi1(vec3 x)  { return 1.0 - clamp(x, 0.0, 1.0); }\n"
"float mi2(float x) { float p = max(x, 0.0); return 2.0 * p - 1.0; }\n"
"vec3  mi2(vec3 x)  { vec3 p = max(x, 0.0); return 2.0 * p - 1.0; }\n"
"float mi3(float x) { float p = max(x, 0.0); return -2.0 * p + 1.0; }\n"
"vec3  mi3(vec3 x)  { vec3 p = max(x, 0.0); return -2.0 * p + 1.0; }\n"
"float mi4(float x) { float p = max(x, 0.0); return p - 0.5; }\n"
"vec3  mi4(vec3 x)  { vec3 p = max(x, 0.0); return p - 0.5; }\n"
"float mi5(float x) { float p = max(x, 0.0); return -p + 0.5; }\n"
"vec3  mi5(vec3 x)  { vec3 p = max(x, 0.0); return -p + 0.5; }\n"
"float mi6(float x) { return x; }\n"
"vec3  mi6(vec3 x)  { return x; }\n"
"float mi7(float x) { return -x; }\n"
"vec3  mi7(vec3 x)  { return -x; }\n";

/* map_out by its mode, then the clamp to [-1, 1]. */
static void rc_out(Txt *t, uint32_t m, const char *x)
{
    switch (m) {
    case 0x08: tx(t, "clamp(%s - 0.5, -1.0, 1.0)", x); break;
    case 0x10: tx(t, "clamp(%s * 2.0, -1.0, 1.0)", x); break;
    case 0x18: tx(t, "clamp((%s - 0.5) * 2.0, -1.0, 1.0)", x); break;
    case 0x20: tx(t, "clamp(%s * 4.0, -1.0, 1.0)", x); break;
    case 0x30: tx(t, "clamp(%s * 0.5, -1.0, 1.0)", x); break;
    default:   tx(t, "clamp(%s, -1.0, 1.0)", x); break;
    }
}

static void rc_rgb(Txt *t, uint32_t b)
{
    tx(t, "mi%u(R%u.%s)", (b >> 5) & 7, b & 0xF, (b & 0x10) ? "aaa" : "rgb");
}

static void rc_alpha(Txt *t, uint32_t b)
{
    tx(t, "mi%u(R%u.%s)", (b >> 5) & 7, b & 0xF, (b & 0x10) ? "a" : "b");
}

static void rc_texel(Txt *t, const FullConsts *f, uint32_t s, const char *uv)
{
    if ((f->stg[1] >> s) & 1)
        tx(t, "texture(tx2[%u], (%s) * tsc[%u].xy)", s, uv, s);
    else
        tx(t, "vec4(1.0)");
}

/* ps() for this setup: s_glsl_full_uber's ps() with every uniform of the
 * setup folded in. 0 if it did not fit. */
static size_t rc_glsl(const FullConsts *f, char *buf, size_t cap)
{
    Txt t = { buf, cap, 0 };
    uint32_t n = f->fin[2] & 0xFF, flags = f->fin[2] >> 8, s, j;

    if (n > 8)
        n = 8;
    tx(&t, "%s", s_glsl_rc_helpers);
    tx(&t, "vec4 ps() {\n  vec4 T0, T1, T2, T3;\n");
    for (s = 0; s < 4; s++) {                   /* rc_stage_fetch */
        uint32_t mode = (f->fin[3] >> (s * 5)) & 0x1F;
        char uv[48];
        if (mode == 0) {
            tx(&t, "  T%u = vec4(0.0, 0.0, 0.0, 1.0);\n", s);
        } else if (mode == 1 || mode == 2) {
            tx(&t, "  { float q = v_t%u.w != 0.0 ? v_t%u.w : 1.0; T%u = ", s, s, s);
            snprintf(uv, sizeof uv, "v_t%u.xy / q", s);
            rc_texel(&t, f, s, uv);
            tx(&t, "; }\n");
        } else if (mode == 3) {
            tx(&t, "  T%u = ", s);
            if (!((f->stg[2] >> s) & 1)) {
                snprintf(uv, sizeof uv, "v_t%u.xy", s);
                rc_texel(&t, f, s, uv);
            } else if (!((f->stg[1] >> s) & 1)) {
                tx(&t, "vec4(1.0)");
            } else {
                tx(&t, "texture(txc[%u], v_t%u.xyz)", s, s);
            }
            tx(&t, ";\n");
        } else if (mode == 4) {
            tx(&t, "  T%u = clamp(v_t%u, 0.0, 1.0);\n", s, s);
        } else if (mode == 5) {
            for (j = 0; j < 4; j++)
                tx(&t, "  if (v_t%u[%u] %s 0.0) discard;\n", s, j,
                   ((f->stg[0] >> (s * 4 + j)) & 1) ? ">=" : "<");
            tx(&t, "  T%u = vec4(0.0);\n", s);
        } else {
            tx(&t, "  T%u = vec4(0.0);\n", s);
        }
    }
    tx(&t, "  vec4 R0 = vec4(0.0), R1 = vec4(0.0), R2 = vec4(0.0), R3, R4, R5;\n"
           "  vec4 R6 = vec4(0.0), R7 = vec4(0.0), R8, R9, R10, R11;\n"
           "  vec4 R12 = vec4(0.0), R13 = vec4(0.0), R14 = vec4(0.0), R15 = vec4(0.0);\n"
           "  R3 = vec4(fogc.rgb, v_fog); R4 = v_d0; R5 = v_d1;\n"
           "  R8 = T0; R9 = T1; R10 = T2; R11 = T3;\n"
           "  R12.a = %s;\n", (f->fin[3] & 0x1F) ? "T0.a" : "1.0");
    for (s = 0; s < n; s++) {                   /* nv2a_rc_eval */
        uint32_t icw = f->cw[s][0], aicw = f->cw[s][1], ocw = f->cw[s][2], aocw = f->cw[s][3];
        uint32_t fl = ocw >> 12, afl = aocw >> 12, mo = fl & 0x38, amo = afl & 0x38, d;

        tx(&t, "  { /* stage %u */\n    R1 = fac0[%u]; R2 = fac1[%u];\n", s,
           (flags & 0x010) ? s : 0, (flags & 0x100) ? s : 0);
        tx(&t, "    bool mux = %s;\n", (flags & 1) ? "R12.a >= 0.5"
                                                  : "(int(R12.a * 255.0) & 1) != 0");
        tx(&t, "    vec3 A = "); rc_rgb(&t, icw >> 24);
        tx(&t, ", B = "); rc_rgb(&t, icw >> 16);
        tx(&t, ", C = "); rc_rgb(&t, icw >> 8);
        tx(&t, ", D = "); rc_rgb(&t, icw);
        tx(&t, ";\n    float aA = "); rc_alpha(&t, aicw >> 24);
        tx(&t, ", aB = "); rc_alpha(&t, aicw >> 16);
        tx(&t, ", aC = "); rc_alpha(&t, aicw >> 8);
        tx(&t, ", aD = "); rc_alpha(&t, aicw);
        tx(&t, ";\n    vec3 pab = %s, pcd = %s;\n", (fl & 2) ? "vec3(dot(A, B))" : "A * B",
           (fl & 1) ? "vec3(dot(C, D))" : "C * D");
        tx(&t, "    vec3 sum = %s;\n", (fl & 4) ? "(mux ? pcd : pab)" : "pab + pcd");
        tx(&t, "    float apab = aA * aB, apcd = aC * aD, asum = %s;\n",
           (afl & 4) ? "(mux ? apcd : apab)" : "apab + apcd");
        tx(&t, "    vec3 ab = "); rc_out(&t, mo, "pab");
        tx(&t, ", cd = "); rc_out(&t, mo, "pcd");
        tx(&t, ", ms = "); rc_out(&t, mo, "sum");
        tx(&t, ";\n    float aab = "); rc_out(&t, amo, "apab");
        tx(&t, ", acd = "); rc_out(&t, amo, "apcd");
        tx(&t, ", ams = "); rc_out(&t, amo, "asum");
        tx(&t, ";\n");
        if ((d = (ocw >> 4) & 0xF) != 0) {
            tx(&t, "    R%u.rgb = ab;\n", d);
            if (fl & 0x80) tx(&t, "    R%u.a = ab.z;\n", d);
        }
        if ((d = ocw & 0xF) != 0) {
            tx(&t, "    R%u.rgb = cd;\n", d);
            if (fl & 0x40) tx(&t, "    R%u.a = cd.z;\n", d);
        }
        if ((d = (ocw >> 8) & 0xF) != 0) tx(&t, "    R%u.rgb = ms;\n", d);
        if ((d = (aocw >> 4) & 0xF) != 0) tx(&t, "    R%u.a = aab;\n", d);
        if ((d = aocw & 0xF) != 0) tx(&t, "    R%u.a = acd;\n", d);
        if ((d = (aocw >> 8) & 0xF) != 0) tx(&t, "    R%u.a = ams;\n", d);
        tx(&t, "    R0 = vec4(0.0);\n  }\n");
    }
    tx(&t, "  vec4 o;\n");
    if (f->fin[0] || f->fin[1]) {
        uint32_t f0 = f->fin[0], f1 = f->fin[1], ff = f1 & 0xFF;
        tx(&t, "  {\n    R1 = fc0; R2 = fc1;\n");
        tx(&t, "    vec3 fa = %s, fb = %s;\n", (ff & 0x40) ? "1.0 - R5.rgb" : "R5.rgb",
           (ff & 0x20) ? "1.0 - R12.rgb" : "R12.rgb");
        tx(&t, "    R14 = vec4(%s, 0.0);\n", (ff & 0x80) ? "clamp(fa + fb, 0.0, 1.0)" : "fa + fb");
        tx(&t, "    vec3 E = "); rc_rgb(&t, f1 >> 24);
        tx(&t, ", F = "); rc_rgb(&t, f1 >> 16);
        tx(&t, ";\n    R15 = vec4(E * F, 0.0);\n    vec3 A = "); rc_rgb(&t, f0 >> 24);
        tx(&t, ", B = "); rc_rgb(&t, f0 >> 16);
        tx(&t, ", C = "); rc_rgb(&t, f0 >> 8);
        tx(&t, ", D = "); rc_rgb(&t, f0);
        tx(&t, ";\n    o = vec4(D + C * (1.0 - A) + B * A, ");
        rc_alpha(&t, f1 >> 8);
        tx(&t, ");\n  }\n");
    } else {
        tx(&t, "  o = R12;\n");
    }
    tx(&t, "  return clamp(o, 0.0, 1.0);\n}\n");
    return t.len < t.cap ? t.len : 0;
}

typedef struct {
    uint64_t key;
    GLuint   fs;
    volatile int state;         /* 0 not made, 1 compiling, 2 ready, 3 failed */
    int      checked;
    char    *src;               /* while compiling */
} RcProg;

#define RC_CACHE 2048           /* power of two */
static RcProg s_rc[RC_CACHE];
static uint32_t s_rc_made, s_rc_fallback;

static int rc_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_RC_SPECIAL");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* The setup, as far as the pixel shader depends on it. */
static uint64_t rc_key(const FullConsts *f, int wbuf)
{
    uint32_t k[8 * 4 + 8], n = f->fin[2] & 0xFF, s, m = 0, i = 0, clip = 0;
    if (n > 8)
        n = 8;
    for (s = 0; s < n; s++) {
        k[i++] = f->cw[s][0]; k[i++] = f->cw[s][1];
        k[i++] = f->cw[s][2]; k[i++] = f->cw[s][3];
    }
    for (s = 0; s < 4; s++)
        if (((f->fin[3] >> (s * 5)) & 0x1F) == 5)
            m = 1;
    if (m)
        clip = f->stg[0];
    k[i++] = f->fin[0]; k[i++] = f->fin[1]; k[i++] = f->fin[2]; k[i++] = f->fin[3];
    k[i++] = clip; k[i++] = f->stg[1] & 0xF; k[i++] = f->stg[2] & 0xF;
    k[i++] = (uint32_t)wbuf | (persp_color() ? 0x100u : 0u);
    return fnv64(k, i * 4, 1469598103934665603ull) | 1;
}

/* The whole pixel shader for a setup, as one string (malloc'd). */
static char *rc_source(const FullConsts *f, int wbuf)
{
    static char body[64 * 1024];
    static const char *const def[3] = { "#define WBUF 0\n", "#define WBUF 1\n",
                                        "#define WBUF 2\n" };
    size_t n = rc_glsl(f, body, sizeof body), all;
    char *src;
    if (!n)
        return NULL;
    all = strlen(s_glsl_head) + strlen(def[wbuf]) + strlen(cq_define()) + strlen(s_glsl_c)
        + strlen(s_glsl_atest) + strlen(s_glsl_f) + strlen(s_glsl_full_in) + n
        + strlen(s_glsl_full_main) + 1;
    if (!(src = (char *)malloc(all)))
        return NULL;
    snprintf(src, all, "%s%s%s%s%s%s%s%s%s", s_glsl_head, def[wbuf], cq_define(), s_glsl_c,
             s_glsl_atest, s_glsl_f, s_glsl_full_in, body, s_glsl_full_main);
    return src;
}

/* The compile thread (nf_gl_worker): sources in, programs out. */
#include <pthread.h>
#define RC_JOBS 1024
static RcProg *s_job[RC_JOBS];
static uint32_t s_job_in, s_job_out;
static pthread_mutex_t s_job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_job_cond = PTHREAD_COND_INITIALIZER;
static volatile int s_wk = 0;           /* 0 off, 1 running, -1 no context */

static void *rc_worker(void *arg)
{
    (void)arg;
    if (!nf_gl_worker()) {
        glog("[GPUBE] no shared context for compiling: pixel shaders compile on the "
             "NV2A thread\n");
        __atomic_store_n(&s_wk, -1, __ATOMIC_RELEASE);
        return NULL;
    }
    for (;;) {
        RcProg *e;
        const char *src;
        GLuint fs;
        pthread_mutex_lock(&s_job_lock);
        while (s_job_out == s_job_in)
            pthread_cond_wait(&s_job_cond, &s_job_lock);
        e = s_job[s_job_out++ % RC_JOBS];
        pthread_mutex_unlock(&s_job_lock);
        src = e->src;
        fs = stage(GL_FRAGMENT_SHADER, &src, 1, "full pixel (setup)");
        glFinish();             /* complete before the NV2A thread draws with it */
        free(e->src);
        e->src = NULL;
        e->fs = fs;
        __atomic_store_n(&e->state, fs ? 2 : 3, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* RECOMP_GPUBE_ASYNC_COMPILE=1 compiles the setups' shaders on the compile
 * thread. Off by default: on the Switch (switch-mesa 20.1, nouveau) a
 * program linked on that shared, surfaceless context drew white from the
 * main one, with no GL error (measured 2026-12-04: the title white at 50 fps
 * with it, right without it); and a setup's shader compiles in about 20 ms
 * there, so the thread saves little. */
static void rc_worker_start(void)
{
    const char *e = getenv("RECOMP_GPUBE_ASYNC_COMPILE");
    pthread_t th;
    if (!rc_on() || !(e && e[0] == '1'))
        return;
    s_wk = 1;
    if (pthread_create(&th, NULL, rc_worker, NULL) != 0)
        s_wk = -1;
    else
        pthread_detach(th);
}

static void rc_check(RcProg *e, int wbuf, const Consts *k, const FullConsts *f);
static int ub_draw(const Consts *k, const FullConsts *f);

/* The general full pixel shader, made the first time one is needed: with
 * RECOMP_GPUBE_RC_SPECIAL=0, a setup whose own shader is not ready or did
 * not build, and rc_check. It took 4.2-4.4 s to compile on the Switch, each
 * of the three; a setup's own shader takes about 20 ms there. */
static GLuint uber_fs(int wbuf)
{
    if (!s_fs_uber[wbuf])
        s_fs_uber[wbuf] = stage(GL_FRAGMENT_SHADER, full_fs(wbuf), 9, "full pixel (general)");
    return s_fs_uber[wbuf];
}

/* The pixel shader for this batch's setup: its own when it is made, the
 * general one meanwhile. */
static GLuint rc_fs(const FullConsts *f, const Consts *k, int wbuf)
{
    static int check = -1;
    uint64_t key;
    uint32_t slot, i;
    RcProg *e = NULL;
    int st;

    if (!rc_on())
        return uber_fs(wbuf);
    if (check < 0) {
        const char *c = getenv("RECOMP_GPUBE_RC_CHECK");
        check = c && c[0] == '1';
    }
    key = rc_key(f, wbuf);
    slot = (uint32_t)(key ^ (key >> 32)) & (RC_CACHE - 1);
    for (i = 0; i < RC_CACHE; i++) {
        e = &s_rc[(slot + i) & (RC_CACHE - 1)];
        if (!e->key || e->key == key)
            break;
    }
    if (i == RC_CACHE)
        return uber_fs(wbuf);             /* full */
    if (!e->key) {
        e->key = key;
        e->src = rc_source(f, wbuf);
        if (!e->src) {
            e->state = 3;
            return uber_fs(wbuf);
        }
        s_rc_made++;
        if (s_wk == 1 && !check) {
            pthread_mutex_lock(&s_job_lock);
            if (s_job_in - s_job_out < RC_JOBS) {
                e->state = 1;
                s_job[s_job_in++ % RC_JOBS] = e;
                pthread_cond_signal(&s_job_cond);
            }
            pthread_mutex_unlock(&s_job_lock);
        }
    }
    st = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
    if (st == 0 || (st == 1 && __atomic_load_n(&s_wk, __ATOMIC_ACQUIRE) < 0)) {
        const char *src = e->src;           /* here, at once */
        e->fs = stage(GL_FRAGMENT_SHADER, &src, 1, "full pixel (setup)");
        free(e->src);
        e->src = NULL;
        e->state = st = e->fs ? 2 : 3;
    }
    if (st != 2) {
        s_rc_fallback++;
        return uber_fs(wbuf);
    }
    if (check && !e->checked) {
        e->checked = 1;
        rc_check(e, wbuf, k, f);
    }
    return e->fs;
}

/* RECOMP_GPUBE_RC_CHECK=1: each setup's shader, the first time it is
 * ready, draws a 64x64 square with the batch's own textures, constants and
 * alpha test, next to the general shader on the same inputs, into a float
 * target, and every value is compared bit for bit. The inputs vary across
 * the square: both colours, fog, and texture coordinates over and past the
 * texture. Compiles on the NV2A thread (no compile thread). */
static void rc_check(RcProg *e, int wbuf, const Consts *k, const FullConsts *f)
{
    static GLuint tex;
    static float a[64 * 64 * 4], b[64 * 64 * 4];
    static uint32_t checks, bad, bad8;
    Nv2aVertexFull v[6];
    static const float corner[6][2] = { {0, 0}, {64, 0}, {0, 64}, {64, 0}, {64, 64}, {0, 64} };
    const GLsizei stride = sizeof(Nv2aVertexFull);
    Consts kk = *k;
    uint32_t i, s, off, differ = 0, differ8 = 0;
    float worst = 0.0f;
    GLuint progs[2] = { uber_fs(wbuf), e->fs };
    float *out[2] = { a, b };
    int pass;

    if (!tex) {
        glGenTextures(1, &tex);
        tex_bind(UNIT_SCRATCH, GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 64, 64, 0, GL_RGBA, GL_FLOAT, NULL);
    }
    memset(v, 0, sizeof v);
    for (i = 0; i < 6; i++) {
        float u = corner[i][0] / 64.0f, w = corner[i][1] / 64.0f;
        v[i].x = corner[i][0];
        v[i].y = corner[i][1];
        v[i].z = 0.4f * 16777215.0f;
        v[i].rhw = 1.0f;
        v[i].d0[0] = u; v[i].d0[1] = w; v[i].d0[2] = 1.0f - u; v[i].d0[3] = 0.25f + 0.75f * w;
        v[i].d1[0] = w; v[i].d1[1] = 1.0f - w; v[i].d1[2] = u * w; v[i].d1[3] = 1.0f - u;
        v[i].fog = u * 0.8f + 0.1f;
        for (s = 0; s < 4; s++) {
            float su = f->tsc[s][0] != 0.0f ? 1.0f / f->tsc[s][0] : 1.0f;
            float sv = f->tsc[s][1] != 0.0f ? 1.0f / f->tsc[s][1] : 1.0f;
            v[i].tc[s][0] = (u * 1.4f - 0.2f) * su;
            v[i].tc[s][1] = (w * 1.4f - 0.2f) * sv;
            v[i].tc[s][2] = u * 2.0f - 1.0f;
            v[i].tc[s][3] = 1.0f - 0.25f * w;
        }
    }
    kk.vp[0] = 2.0f / 64.0f;
    kk.vp[1] = 2.0f / 64.0f;
    kk.vp[2] = 1.0f / 16777215.0f;
    if (!ring_put(&s_vb, v, sizeof v, 16, &off) || !ub_draw(&kk, f))
        return;
    attr(0, 3, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, x));
    attr(1, 1, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, rhw));
    attr(2, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, d0));
    attr(3, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, d1));
    attr(4, 1, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, fog));
    for (s = 0; s < 4; s++)
        attr(5 + s, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, tc[s]));
    attr_mask(0x1FF);
    fbo_attach(tex, 0);
    glViewport(0, 0, 64, 64);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    clip_dist(0);
    rt_read_fbo(tex);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (pass = 0; pass < 2; pass++) {
        static const float sentinel[4] = { -7.0f, -7.0f, -7.0f, -7.0f };
        glClearBufferfv(GL_COLOR, 0, sentinel);
        use_stages(s_vs_full, progs[pass]);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glReadPixels(0, 0, 64, 64, GL_RGBA, GL_FLOAT, out[pass]);
    }
    for (i = 0; i < 64 * 64; i++)
        if (memcmp(a + i * 4, b + i * 4, 16)) {
            int q = 0;
            differ++;
            for (s = 0; s < 4; s++) {
                if (fabsf(a[i * 4 + s] - b[i * 4 + s]) > worst)
                    worst = fabsf(a[i * 4 + s] - b[i * 4 + s]);
                /* as an 8-bit target stores it */
                if (lrintf(a[i * 4 + s] * 255.0f) != lrintf(b[i * 4 + s] * 255.0f))
                    q = 1;
            }
            differ8 += q;
        }
    checks++;
    if (differ)
        bad++;
    if (differ8)
        bad8++;
    glog("[GPUBE-RCCHECK] setup %016llX (%u stages, W %d): %u of 4096 pixels differ "
         "(largest %g), %u at 8 bits; %u setups checked, %u differ, %u at 8 bits\n",
         (unsigned long long)e->key, f->fin[2] & 0xFF, wbuf, differ, (double)worst, differ8,
         checks, bad, bad8);
    fbo_attach(s_cur_rt ? s_cur_rt->tex : 0, s_cur_ds ? s_cur_ds->rb : 0);
    if (s_cur_rt)
        glViewport(0, 0, (GLsizei)s_cur_rt->tw, (GLsizei)s_cur_rt->th);
}

/* The pass kind of a draw into the current target (td_begin). */
static void td_draw(int quad)
{
    char n[64];
    Rt *r = s_cur_rt;
    if (!td_on() || !r)
        return;
    if (r->tw != r->w || r->th != r->h)
        snprintf(n, sizeof n, "%s into %ux%u (drawn %ux%u)", quad ? "quads" : "meshes",
                 r->w, r->h, r->tw, r->th);
    else
        snprintf(n, sizeof n, "%s into %ux%u %ubpp%s", quad ? "quads" : "meshes", r->w, r->h,
                 r->bpp * 8, r->swz ? " swizzled" : "");
    td_begin(n);
}

/* aa_1x: the title's filter from its anti-aliased back buffer to the
 * 640x480 surface it shows, drawn at 1x, reads each pixel twice and
 * blends them back into the same pixel. Recognised -- one full-surface
 * draw (a quad or a triangle), no blending, alpha or stencil test, depth
 * test off or always passing, every channel written, one combiner stage
 * whose inputs read no texture but stage 0's, and that texture an anti-aliased surface drawn at
 * the target's size and sampled as it is (rt_samples_as) -- it becomes a
 * plain copy on the GPU: the same pixels, without the filter's arithmetic.
 * RECOMP_GPUBE_RESOLVE=draw keeps the title's pass. */
static int resolve_alias(const Nv2aBatch *b)
{
    static int on = -1;
    const Nv2aRenderState *rs = b->state;
    const Nv2aCombiner *rc = b->combiner;
    const Nv2aTexture *t = &b->stage[0];
    Rt *r = s_cur_rt;
    uint32_t i;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_RESOLVE");
        on = aa_1x() && !(e && !strcmp(e, "draw"));
    }
    if (b->program && b->program->points)
        return 0;
    if (!on || !r || r->sx != 1 || r->sy != 1 || r->swz || !rc || !(b->stage_valid & 1))
        return 0;
    if (rs->blend_enable || rs->alpha_test_enable || rs->stencil_enable
            || (rs->depth_test_enable && rs->depth_func != 0x207)
            || rs->color_mask != 0x01010101u)
        return 0;
    if (b->program ? (b->program->vertex_count > 4 || b->program->index_count > 6)
                   : b->count > 6)
        return 0;
    if ((rc->control & 0xFF) > 1 || (rc->stage_program & 0x1F) != 1)
        return 0;
    {
        /* Other stages may fetch (Nightfire's has a 16x16 one in stage 3)
         * as long as no combiner input reads them (registers 9-11). */
        uint32_t w[4] = { rc->color_icw[0], rc->alpha_icw[0], rc->final0, rc->final1 }, k, j;
        for (k = 0; k < 4; k++)
            for (j = 0; j < 4; j++) {
                uint32_t reg = (w[k] >> (j * 8)) & 0xF;
                if (k == 3 && j == 0)
                    continue;           /* final1's low byte: flags, not an input */
                if (reg >= 9 && reg <= 11)
                    return 0;
            }
    }
    for (i = 0; i < MAX_RT; i++) {
        Rt *a = &s_rt[i];
        if (a == r || !a->tex || a->va != t->offset || (a->sx == 1 && a->sy == 1)
                || a->tw != r->tw || a->th != r->th || a->bpp != r->bpp
                || !rt_samples_as(a, t) || !relayout_gpu_ready())
            continue;
        {
            static int shown;
            if (!shown++)
                glog("[GPUBE] the anti-aliasing filter %08X -> %08X is copied, not drawn\n",
                     a->va, r->va);
        }
        use_prog(s_relay_prog);
        glUniform4ui(s_relay_rp, r->tw, r->th, 0, 0);
        glUniform1ui(s_relay_swz, 2u);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        clip_dist(0);
        tex_bind(0, GL_TEXTURE_2D, a->tex);
        samp_bind(0, 0);
        td_begin("anti-aliasing filter, as a copy");
        glDrawArrays(GL_TRIANGLES, 0, 3);
        td_end();
        r->dirty = r->drawn = 1;
        r->gen++;
        s_tm.aliased++;
        return 1;
    }
    return 0;
}

/* UF and UC, of a draw whose vertices are not a program's. One put after the
 * other can orphan the buffer that one is in (ring_put): the draw would then
 * read the new storage, so both go up again. */
static int ub_draw(const Consts *k, const FullConsts *f)
{
    uint32_t gen;
    do {
        gen = s_ub.gen;
        if (!ub_put(UB_C, k, sizeof *k) || !ub_put(UB_F, f, sizeof *f))
            return 0;
    } while (s_ub.gen != gen);
    return 1;
}

/* The register-combiner path (Nv2aBatch.full). */
static void draw_full(const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    const GLsizei stride = sizeof(Nv2aVertexFull);
    FullConsts f;
    Consts k;
    uint32_t off = 0;

    GLuint fs;

    full_consts(b, &f);
    fill_vp_alpha(&k, rs);
    wbuf_fill(&k, rs, b);
    fs = rc_fs(&f, &k, wbuf_on(rs) ? 1 : 0);   /* before the arrays: rc_check sets its own */
    if (!ub_draw(&k, &f))
        return;
    if (!ring_put(&s_vb, b->full, b->count * (uint32_t)sizeof(Nv2aVertexFull), 16, &off))
        return;
    attr(0, 3, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, x));
    attr(1, 1, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, rhw));
    attr(2, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, d0));
    attr(3, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, d1));
    attr(4, 1, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, fog));
    attr(5, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, tc[0]));
    attr(6, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, tc[1]));
    attr(7, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, tc[2]));
    attr(8, 4, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertexFull, tc[3]));
    attr_mask(0x1FF);
    use_stages(s_vs_full, fs);
    clip_dist(0);
    raster_clip(rs);
    set_output_state(rs);
    td_draw(b->count == 6);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)b->count);
    td_end();
    s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->gen++;
    gl_check("draw_full");
}

/* ---- Vertex programs on the GPU (Nv2aProgramBatch) ---------------------
 *
 * The NV2A runs a title's vertex programs in its vertex unit; the executor
 * ran them on the CPU in nv2a_vsh_interp.c. Here each program becomes a
 * vertex shader: a transcription of that interpreter's vsh_run_dec, operation
 * for operation, so the GPU computes what the CPU path computed. What happens
 * after the program is transform_vertex, backend_full_from_xf and the
 * near-plane clip of nv2a_pb_exec.c, then this file's full vertex shader.
 * Every value is `precise`: the compiler may neither fuse a multiply and an
 * add nor reorder a sum, as the C does neither. Programs compile once,
 * synchronously -- a draw is never skipped.
 *
 * Points are raster_points' squares: one instance each, its four corners in
 * the order of that function's two triangles. GL's own points would not do:
 * dropped whole once the centre leaves the view, square in surface pixels
 * where an anti-aliased surface is not, and no larger than the driver says. */

typedef struct {
    uint64_t key;
    GLuint vs;                  /* the program as a vertex stage */
    GLsizei stride;
    int failed;
    int fog;                    /* it writes oFog.x */
} Prog;

#define PROG_CACHE 1024         /* power of two */
static Prog s_prog[PROG_CACHE];
static char s_vsrc[256 * 1024];

static uint32_t vfld(const uint32_t *w, int dw, int lo, int n)
{
    return (w[dw] >> lo) & ((1u << n) - 1u);
}

/* One source operand, as dec_src and dec_read take it. */
static void vsrc(Txt *t, const uint32_t *w, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg, ci = vfld(w, 1, 13, 8);

    if (which == 0) {
        neg = vfld(w, 1, 8, 1); swz = vfld(w, 1, 0, 8);
        mux = vfld(w, 2, 26, 2); reg = vfld(w, 2, 28, 4);
    } else if (which == 1) {
        neg = vfld(w, 2, 25, 1); swz = vfld(w, 2, 17, 8);
        mux = vfld(w, 2, 11, 2); reg = vfld(w, 2, 13, 4);
    } else {
        neg = vfld(w, 2, 10, 1); swz = vfld(w, 2, 2, 8);
        mux = vfld(w, 3, 28, 2);
        reg = (vfld(w, 2, 0, 2) << 2) | vfld(w, 3, 30, 2);
    }
    tx(t, neg ? "(-(" : "((");
    if (mux == 1) {                             /* a temp; 12 is oPos, past it R0 */
        if (reg == 12) tx(t, "op");
        else           tx(t, "r%u", reg < 12 ? reg : 0u);
    } else if (mux == 2) {
        tx(t, "v%u", vfld(w, 1, 9, 4));
    } else if (vfld(w, 3, 1, 1)) {              /* c[ci + a0.x], out of range c[0] */
        tx(t, "cr(%u + a0)", ci);
    } else {
        tx(t, "c[%u]", ci < NV2A_VSH_CONSTANTS ? ci : 0u);
    }
    tx(t, ").%c%c%c%c)", sw[(swz >> 6) & 3], sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
}

static const char *vmask(uint32_t m, char out[6])
{
    int n = 0;
    out[n++] = '.';
    if (m & 8) out[n++] = 'x';
    if (m & 4) out[n++] = 'y';
    if (m & 2) out[n++] = 'z';
    if (m & 1) out[n++] = 'w';
    out[n] = 0;
    return out;
}

/* A temp register by number, as the interpreter writes it: 12 is oPos, past
 * it nothing. */
static const char *vtemp(uint32_t r, char out[8])
{
    if (r == 12) return "op";
    if (r < 12) { snprintf(out, 8, "r%u", r); return out; }
    return NULL;
}

/* The program as a GLSL vertex shader: prog() is vsh_run_dec, main what the
 * executor does with its output. 0 if it did not fit. */
static size_t prog_glsl(const Nv2aProgramBatch *pb, char *buf, size_t cap)
{
    Txt t = { buf, cap, 0 };
    uint32_t k, a;

    tx(&t, "%s%s", s_glsl_head, cq_define());
    { /* The NV2A's 1/16-pixel grid, as the CPU rasteriser applies it
         * (nv2a_pb_exec.c, subpixel_snap_on); RECOMP_SUBPIXEL_SNAP=0 off. */
        const char *e = getenv("RECOMP_SUBPIXEL_SNAP");
        tx(&t, "#define SNAP %d\n", !(e && e[0] == '0'));
    }
    { /* A vertex's depth as it is, for the clipper to cut the triangle at the
         near plane and interpolate it as the CPU rasteriser does
         (raster_xf_clipped: z * w, clipped, then divided); the rasteriser
         clamps each pixel's depth to the viewport's 0..1 (depth clamping
         here). Clamped per vertex before clipping, a triangle reaching behind
         the eye -- the river below the van in the driving missions' Paris --
         took 0 or 1 at that corner and wrong depths across, lost the depth
         test and vanished and came back as the view moved.
         RECOMP_GPUBE_Z_SATURATE=1 clamps per vertex, as before. */
        const char *e = getenv("RECOMP_GPUBE_Z_SATURATE");
        tx(&t, "#define ZSAT %d\n", e && e[0] == '1');
    }
    tx(&t, "%s", s_glsl_c);
    tx(&t, "layout(std140) uniform UP { vec4 c[%u]; vec4 pa; vec4 pf; vec4 cf;%s%s };\n",
       NV2A_VSH_CONSTANTS, pb->points ? " vec4 pt; vec4 ps[4];" : "",
       pb->stream_va ? " uvec4 sf;" : "");
    if (pb->stream_va)
        tx(&t, "uniform sampler2D vsf;\nvec4 v%u;\n" GLSL_PEXT, pb->stream_input);
    if (pb->points)
        tx(&t, "precise float psz;\n");
    for (a = 0; a < NV2A_VSH_INPUTS; a++)
        if ((pb->input_mask >> a) & 1)
            tx(&t, "layout(location = %u) in vec4 v%u;\n", a, a);
    tx(&t,
       "out gl_PerVertex { vec4 gl_Position; float gl_ClipDistance[2]; };\n"
       "layout(location = 0) CQ out vec4 v_d0; layout(location = 1) CQ out vec4 v_d1;\n"
       "layout(location = 2) CQ out float v_fog;\n"
       "layout(location = 3) out vec4 v_t0; layout(location = 4) out vec4 v_t1;\n"
       "layout(location = 5) out vec4 v_t2; layout(location = 6) out vec4 v_t3;\n"
       "layout(location = 7) noperspective out float v_rw; layout(location = 8) out float v_wv;\n"
       "struct VX { vec4 pos, d0, d1, fog, t0, t1, t2, t3; };\n"
       "vec4 cr(int i) { return c[(i < 0 || i >= %u) ? 0 : i]; }\n"
       "#define INF uintBitsToFloat(0x7F800000u)\n"
       /* run_ilu, case by case */
       "float rcp_(float x) { precise float r = 1.0 / x; return x == 0.0 ? INF : r; }\n"
       "float rcc_(float x) {\n"
       "  precise float f = 1.0 / x;\n"
       "  if (abs(f) < 5.42101e-20) f = f < 0.0 ? -5.42101e-20 : 5.42101e-20;\n"
       "  if (abs(f) > 1.884467e19) f = f < 0.0 ? -1.884467e19 : 1.884467e19;\n"
       "  return f;\n"
       "}\n"
       "vec4 vexp(float x) { precise float fl = floor(x); return vec4(exp2(fl), x - fl, exp2(x), 1.0); }\n"
       "vec4 vlog(float x) {\n"
       "  precise float ax = abs(x);\n"
       "  if (ax == 0.0) return vec4(-INF, 1.0, -INF, 1.0);\n"
       "  precise float e = floor(log2(ax));\n"
       "  return vec4(e, ax / exp2(e), log2(ax), 1.0);\n"
       "}\n"
       /* powf: x^0 is 1 for any x, 0^p is 0 above 0 and inf below; the
        * GPU's exp2(p * log2(x)) gives NaN for 0^0. */
       "float cpow(float x, float p) {\n"
       "  if (p == 0.0) return 1.0;\n"
       "  if (x == 0.0) return p < 0.0 ? INF : 0.0;\n"
       "  return pow(x, p);\n"
       "}\n"
       "vec4 vlit(vec4 c) {\n"
       "  float nl = c.x > 0.0 ? c.x : 0.0, nh = c.y > 0.0 ? c.y : 0.0;\n"
       "  float p = c.w < -127.9961 ? -127.9961 : (c.w > 127.9961 ? 127.9961 : c.w);\n"
       "  return vec4(1.0, nl, c.x > 0.0 ? cpow(nh, p) : 0.0, 1.0);\n"
       "}\n"
       /* the colour clamp: NaN reads as 0 */
       "vec4 c01(vec4 v) {\n"
       "  return mix(mix(vec4(0.0), v, greaterThanEqual(v, vec4(0.0))), vec4(1.0), greaterThan(v, vec4(1.0)));\n"
       "}\n"
       /* fog_factor */
       "float fogf(float d) {\n"
       "  if (pf.x == 0.0) return 1.0;\n"
       "  uint m = uint(pf.y); precise float f;\n"
       "  if (m == 0x800u || m == 0x802u) f = pf.z + exp2(d * pf.w * 16.0) - 1.5;\n"
       "  else if (m == 0x801u || m == 0x803u) f = pf.z + exp2(-d * d * pf.w * pf.w * 32.0) - 1.5;\n"
       "  else f = pf.z + d * pf.w - 1.0;\n"
       "  if (m == 0x802u || m == 0x803u || m == 0x804u) f = abs(f);\n"
       "  if (isnan(f)) f = 1.0;\n"
       "  return f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);\n"
       "}\n"
       "VX prog() {\n"
       "  precise vec4 r0 = vec4(0.0), r1 = vec4(0.0), r2 = vec4(0.0), r3 = vec4(0.0);\n"
       "  precise vec4 r4 = vec4(0.0), r5 = vec4(0.0), r6 = vec4(0.0), r7 = vec4(0.0);\n"
       "  precise vec4 r8 = vec4(0.0), r9 = vec4(0.0), r10 = vec4(0.0), r11 = vec4(0.0), op = vec4(0.0);\n"
       "  precise vec4 o1 = vec4(0.0), o2 = vec4(0.0), o3 = vec4(0, 0, 0, 1), o4 = vec4(0, 0, 0, 1);\n"
       "  precise vec4 o5 = cf, o6 = vec4(0.0), o7 = vec4(0.0), o8 = vec4(0.0), o9 = vec4(0, 0, 0, 1);\n"
       "  precise vec4 o10 = vec4(0, 0, 0, 1), o11 = vec4(0, 0, 0, 1), o12 = vec4(0, 0, 0, 1);\n"
       "  int a0 = 0;\n", NV2A_VSH_CONSTANTS);

    for (k = 0; k < pb->length; k++) {
        const uint32_t *w = pb->program[k];
        uint32_t mac = vfld(w, 1, 21, 4), ilu = vfld(w, 1, 25, 3);
        uint32_t mac_mask = vfld(w, 3, 24, 4), ilu_mask = vfld(w, 3, 16, 4);
        uint32_t tdst = vfld(w, 3, 20, 4), omask = vfld(w, 3, 12, 4);
        uint32_t oaddr = vfld(w, 3, 3, 8);
        char m[6], nb[8];
        const char *d;

        tx(&t, "  { /* %u: %08X %08X %08X */\n    precise vec4 A = ", k, w[1], w[2], w[3]);
        vsrc(&t, w, 0);
        tx(&t, ", B = ");
        vsrc(&t, w, 1);
        tx(&t, ", C = ");
        vsrc(&t, w, 2);
        tx(&t, ";\n    precise vec4 M = vec4(0.0), I = vec4(0.0);\n");
        switch (mac) {                             /* run_mac */
        case 0:  break;
        case 2:  tx(&t, "    M = A * B;\n"); break;
        case 3:  tx(&t, "    M = A + C;\n"); break;
        case 4:  tx(&t, "    M = A * B; M = M + C;\n"); break;
        case 5:  tx(&t, "    { precise float s = A.x * B.x + A.y * B.y + A.z * B.z; M = vec4(s); }\n"); break;
        case 6:  tx(&t, "    { precise float s = A.x * B.x + A.y * B.y + A.z * B.z + B.w; M = vec4(s); }\n"); break;
        case 7:  tx(&t, "    { precise float s = A.x * B.x + A.y * B.y + A.z * B.z + A.w * B.w; M = vec4(s); }\n"); break;
        case 8:  tx(&t, "    M = vec4(1.0, A.y * B.y, A.z, B.w);\n"); break;
        case 9:  tx(&t, "    M = mix(B, A, lessThan(A, B));\n"); break;
        case 10: tx(&t, "    M = mix(B, A, greaterThanEqual(A, B));\n"); break;
        case 11: tx(&t, "    M = vec4(lessThan(A, B));\n"); break;
        case 12: tx(&t, "    M = vec4(greaterThanEqual(A, B));\n"); break;
        case 13: tx(&t, "    M = A; a0 = int(floor(A.x + 0.001));\n"); break;
        default: tx(&t, "    M = A;\n"); break;   /* mov, and 14/15 as the C leaves them */
        }
        switch (ilu) {                             /* run_ilu */
        case 0:  break;
        case 2:  tx(&t, "    I = vec4(rcp_(C.x));\n"); break;
        case 3:  tx(&t, "    I = vec4(rcc_(C.x));\n"); break;
        case 4:  tx(&t, "    { precise float s = sqrt(abs(C.x)); s = 1.0 / s; I = vec4(s); }\n"); break;
        case 5:  tx(&t, "    I = vexp(C.x);\n"); break;
        case 6:  tx(&t, "    I = vlog(C.x);\n"); break;
        case 7:  tx(&t, "    I = vlit(C);\n"); break;
        default: tx(&t, "    I = C;\n"); break;   /* mov */
        }
        /* The writes, in the interpreter's order: MAC temp, ILU temp (R1 when
         * paired with any MAC op), then the output. */
        if (mac && mac != 13 && mac_mask && (d = vtemp(tdst, nb)) != NULL)
            tx(&t, "    %s%s = M%s;\n", d, vmask(mac_mask, m), m);
        if (ilu && ilu_mask && (d = vtemp(mac ? 1u : tdst, nb)) != NULL)
            tx(&t, "    %s%s = I%s;\n", d, vmask(ilu_mask, m), m);
        if (omask && vfld(w, 3, 11, 1) && oaddr < 13) {   /* to c[]: never sent here */
            const char *src = vfld(w, 3, 2, 1) ? "I" : "M";
            if (oaddr == 0) tx(&t, "    op%s = %s%s;\n", vmask(omask, m), src, m);
            else            tx(&t, "    o%u%s = %s%s;\n", oaddr, vmask(omask, m), src, m);
        }
        tx(&t, "  }\n");
    }
    tx(&t,
       "  VX x;\n"
       "  x.pos = op; x.d0 = c01(o3); x.d1 = c01(o4); x.fog = o5;\n"
       "  x.t0 = o9; x.t1 = o10; x.t2 = o11; x.t3 = o12;\n%s"
       "  return x;\n"
       "}\n", pb->points ? "  psz = pt.x < 0.0 ? o6.x : pt.x;\n" : "");
    tx(&t,
       /* transform_vertex, backend_full_from_xf, the full vertex shader, and
        * the two near planes as clip distances (xf_clip_dist: w = 1e-3, and
        * screen z = near z). w > 0 takes the full shader's w exactly; a w at
        * or behind the eye stays as it is for the clipper. */
       "void main() {\n");
    if (pb->stream_va)
        tx(&t, "  uint e = sf.x + uint(gl_InstanceID);\n"
               "  v%u = texelFetch(vsf, ivec2(sf.z != 0u ? uvec2(pext(e, sf.z), pext(e, sf.w))\n"
               "                                        : uvec2(e %% sf.y, e / sf.y)), 0);\n",
           pb->stream_input);
    tx(&t,
       "  VX x = prog();\n"
       "  precise vec4 pos = x.pos;\n"
       "  if (floatBitsToUint(pos.w) == 0u) pos.w = 1.0;\n"
       "  pos.x = pos.x * pa.x; pos.y = pos.y * pa.y;\n%s"
       "  precise float w = pos.w, rhw = 1.0 / w;\n"
       "  precise float wc = w > 0.0 ? 1.0 / max(rhw, 1e-20) : w;\n"
       "  if (SNAP != 0) pos.xy = trunc(pos.xy * 16.0) / 16.0;\n"
       "  precise float sx = pos.x * vp.x - 1.0, sy = pos.y * vp.y - 1.0, sz = pos.z * vp.z;\n"
       "  if (ZSAT != 0) sz = clamp(sz, 0.0, 1.0);\n"
       "  precise float zd = pos.z * w - pa.z * w;\n"
       "  gl_Position = vec4(sx * wc, sy * wc, (sz * 2.0 - 1.0) * wc, wc);\n"
       "  v_d0 = x.d0; v_d1 = x.d1; v_fog = fogf(x.fog.x);\n"
       "  v_t0 = x.t0; v_t1 = x.t1; v_t2 = x.t2; v_t3 = x.t3;\n"
       "  v_rw = rhw; v_wv = w;\n"
       "  float cd0 = w - 1e-3, cd1 = pa.w != 0.0 ? zd : 1.0;\n"
       "  if (isinf(cd0) || isnan(cd0) || isinf(zd) || isnan(zd)) { cd0 = -1.0; cd1 = -1.0; }   /* no position at all */\n"
       "%s  gl_ClipDistance[0] = cd0; gl_ClipDistance[1] = cd1;\n"
       "}\n",
       pb->points ?
       "  vec2 q = vec2(gl_VertexID == 1 || gl_VertexID == 2, gl_VertexID >= 2);\n"
       "  precise vec2 h = min(psz, 512.0) * 0.5 * pa.xy;\n"
       "  pos.xy = pos.xy + (q * 2.0 - 1.0) * h;\n"
       "  if (pt.y != 0.0) {\n"
       "    x.t0 = vec4(q * ps[0].xy, 0.0, 1.0); x.t1 = vec4(q * ps[1].xy, 0.0, 1.0);\n"
       "    x.t2 = vec4(q * ps[2].xy, 0.0, 1.0); x.t3 = vec4(q * ps[3].xy, 0.0, 1.0);\n"
       "  }\n" : "",
       pb->points ? "  if (!(psz > 0.0)) { cd0 = -1.0; cd1 = -1.0; }\n" : "");
    return t.len < t.cap ? t.len : 0;
}

static uint64_t fnv64(const void *p, size_t n, uint64_t h)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--)
        h = (h ^ *b++) * 1099511628211ull;
    return h;
}

/* The program as a separable vertex stage. */
static GLuint prog_build(const Nv2aProgramBatch *pb)
{
    const char *src = s_vsrc;
    if (!prog_glsl(pb, s_vsrc, sizeof s_vsrc))
        return 0;
    return stage(GL_VERTEX_SHADER, &src, 1, "vertex program");
}

/* The shader for this batch's program and inputs. NULL if it cannot be built
 * (logged once per program). */
static Prog *prog_get(const Nv2aProgramBatch *pb)
{
    static uint32_t last_words[NV2A_VSH_SLOTS][4], last_len, last_mask, last_kind;
    static Prog *last;
    static unsigned shown;
    uint64_t key;
    uint32_t i, slot, n = 0, kind = pb->points | (pb->stream_va ? pb->stream_input << 1 : 0);
    Prog *p;

    if (last && pb->length == last_len && pb->input_mask == last_mask
            && kind == last_kind && !memcmp(last_words, pb->program, pb->length * 16))
        return last;
    key = fnv64(pb->program, pb->length * 16, 1469598103934665603ull);
    key = fnv64(&pb->input_mask, sizeof pb->input_mask, key);
    key = fnv64(&kind, sizeof kind, key) | 1;
    slot = (uint32_t)(key ^ (key >> 32)) & (PROG_CACHE - 1);
    for (i = 0; i < PROG_CACHE; i++) {
        p = &s_prog[(slot + i) & (PROG_CACHE - 1)];
        if (!p->key || p->key == key)
            break;
    }
    if (i == PROG_CACHE)
        return NULL;                            /* full: a thousand programs */
    if (!p->key) {
        double t0 = texstat_now_ms(), ms;
        p->key = key;
        /* The non-W-buffer pairing is the common one; built now, so a
         * failure shows here, and the other when a draw needs it. */
        p->vs = prog_build(pb);
        p->failed = !p->vs;
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            n += (pb->input_mask >> i) & 1;
        p->stride = (GLsizei)(16 * n);
        for (i = 0; i < pb->length; i++)
            if ((pb->program[i][3] >> 15 & 1) && (pb->program[i][3] >> 3 & 0x1FF) == 0x105)
                p->fog = 1;
        ms = texstat_now_ms() - t0;
        if (shown++ < 64)
            glog("[GPUBE] vertex program %016llX: %u instructions, inputs %04X%s, %s\n",
                    (unsigned long long)key, pb->length, pb->input_mask,
                    pb->stream_va ? ", points on a surface" : pb->points ? ", points" : "",
                    p->failed ? "FAILED" : "ready");
        if (ms > 50 && shown < 64)
            glog("[GPUBE]   took %.0f ms\n", ms);
    }
    if (p->failed)
        return NULL;
    memcpy(last_words, pb->program, pb->length * 16);
    last_len = pb->length;
    last_mask = pb->input_mask;
    last_kind = kind;
    last = p;
    return p;
}

/* The surface whose pixels are the count D3DCOLORs at va, 0 if none can stand
 * in for guest memory: it holds them all, as drawn and newest, and no other
 * surface kept for the same bytes. */
static Rt *rt_stream(uint32_t va, uint32_t count)
{
    Rt *r = NULL;
    uint32_t i, hi = va + count * 4;

    for (i = 0; i < MAX_RT; i++)
        if (s_rt[i].tex && s_rt[i].va < hi && va < s_rt[i].va + rt_bytes(&s_rt[i])) {
            if (r)
                return NULL;
            r = &s_rt[i];
        }
    if (!r || r->bpp != 4 || r->fresh || r->tw != r->w || r->th != r->h
            || r->pitch != r->w * 4 || va < r->va || hi > r->va + r->w * r->h * 4
            || ((va - r->va) & 3) || !rt_newest(r))
        return NULL;
    return r;
}

/* UP, after the program's constants. */
typedef struct {
    float pa[4];                /* aa_sx, aa_sy, near z, clip at near z */
    float pf[4];                /* fog enable, mode, param 0, param 1 */
    float cf[4];                /* oFog before the program writes it (carry_fog) */
    float pt[4];                /* points: size (< 0 oPts), sprite */
    float ps[4][4];             /* a sprite's far corner, per stage */
    uint32_t sf[4];             /* rt_stream: first pixel, width, masks (0 linear) */
} ProgConsts;
#define UP_C (NV2A_VSH_CONSTANTS * 16u)

/* A program draw's data, in one put: the vertices, the indices and, of the
 * uniform blocks, those that changed since the last such draw or whose copy
 * went with the buffer's old storage. Most draws of a level change the
 * program's constants alone. */
static int prog_put(const Nv2aProgramBatch *pb, const float *in, uint32_t vbytes, const Consts *k,
                    const FullConsts *f, const ProgConsts *pc, uint32_t *voff, uint32_t *ioff)
{
    static struct { uint32_t off, gen; } at[3];     /* by binding; gen 0: none */
    static Consts lk;
    static FullConsts lf;
    static ProgConsts lpc;
    static uint32_t lcg;
    const uint32_t ua = (uint32_t)s_ub_align;
    uint32_t gen, i;
    int first = 1;

    if (safe(SAFE_MAP) || memcmp(k, &lk, sizeof lk)) {
        at[UB_C].gen = 0;
        lk = *k;
    }
    if (safe(SAFE_MAP) || memcmp(f, &lf, sizeof lf)) {
        at[UB_F].gen = 0;
        lf = *f;
    }
    if (safe(SAFE_MAP) || pb->constants_gen != lcg || memcmp(pc, &lpc, sizeof lpc)) {
        at[UB_P].gen = 0;
        lcg = pb->constants_gen;
        lpc = *pc;
    }
    /* Again if the put orphaned the storage a block left out is in. */
    do {
        Piece p[6];
        uint32_t n = 0, of[3];
        gen = s_db.gen;
        if (first && vbytes)
            p[n++] = (Piece){ in, vbytes, vbytes / pb->vertex_count, 0 };
        if (first && !pb->points)
            p[n++] = (Piece){ pb->indices, pb->index_count * 4u, 16, 0 };
        for (i = 0; i < 3; i++) {
            of[i] = n;
            if (at[i].gen && at[i].gen == gen)
                continue;
            if (i == UB_P) {
                p[n++] = (Piece){ pb->constants, UP_C, ua, 0 };
                p[n++] = (Piece){ pc, sizeof *pc, 16, 0 };
            } else {
                p[n++] = i == UB_C ? (Piece){ k, sizeof *k, ua, 0 }
                                   : (Piece){ f, sizeof *f, ua, 0 };
            }
        }
        if (n && !ring_puts(&s_db, p, n))
            return 0;
        for (i = 0; i < 3; i++)
            if (!at[i].gen || at[i].gen != gen) {
                at[i].off = p[of[i]].off;
                at[i].gen = s_db.gen;
            }
        if (first && vbytes)
            *voff = p[0].off;
        if (first && !pb->points)
            *ioff = p[vbytes ? 1 : 0].off;
        first = 0;
    } while (s_db.gen != gen);
    ub_bind(UB_C, s_db.buf, at[UB_C].off, sizeof *k);
    ub_bind(UB_F, s_db.buf, at[UB_F].off, sizeof *f);
    ub_bind(UB_P, s_db.buf, at[UB_P].off, UP_C + sizeof *pc);
    return 1;
}

/* RECOMP_DISPLAY_ASPECT=16:9 (nf_wide): the title draws for a widescreen TV,
 * a 16:9 picture squeezed into its 640x480, and each frame is shown at the
 * shape it was drawn for (be_present). The driving image draws everything for
 * it, movies, loading screens and HUD included. The main game only its world:
 * a frame without one, menus, a movie, a loading screen, is shown at 4:3 as it
 * is; over a world the HUD is squeezed back (hud_wide.h). */
static int s_wide;              /* the title draws for 16:9: read at each flip */
static int s_world;             /* the world drawn on the shown surface this frame */
static int s_show_wide;         /* the flipped frame is a 16:9 one */

static void wide_flip(void)
{
    int was = s_show_wide;
    if (!nf_wide())
        return;
#ifdef NIGHTFIRE_DRIVING
    s_world = 1;
#endif
    s_show_wide = s_wide && s_world;
    if (s_show_wide != was)
        glog("[GPUBE] frame %u: shown at %s\n", s_frame, s_show_wide ? "16:9" : "4:3");
    s_world = 0;
    s_wide = nf_title_wide();
}

/* pb's inputs, the HUD's squeezed. The world comes through the title's own
 * programs, 11 instructions and more; HUD and menus through D3D's for vertices
 * already in pixels, 5 instructions, v0 the position, z 0. */
static const float *hud_inputs(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aProgramBatch *pb = b->program;
#ifndef NIGHTFIRE_DRIVING
    const Nv2aRenderState *rs = b->state;
    static HudFrame hud;
    static uint32_t frame;
    static float *buf;
    static size_t cap;
    uint32_t n = 0, m, i;
    size_t need;

    if (SURF_SWZ(s) || s->width != 640 || s->height != 480)
        return pb->inputs;
    if (pb->length >= 10) {
        /* The window clip is the player's view. */
        uint32_t w = rs->window_clip ? rs->window_x1 - rs->window_x0 : 640;
        uint32_t h = rs->window_clip ? rs->window_y1 - rs->window_y0 : 480;
        hud.vw = w == 320 ? 320.0f : HUD_W;
        hud.vh = h == 240 ? 240.0f : HUD_H;
        s_world = 1;
        return pb->inputs;
    }
    if (!s_world || pb->points || pb->length != 5 || !(pb->input_mask & 1))
        return pb->inputs;
    for (m = pb->input_mask; m; m &= m - 1)
        n += 4;
    for (i = 0; i < pb->vertex_count; i++)
        if (pb->inputs[(size_t)i * n + 2] != 0.0f)
            return pb->inputs;
    need = (size_t)pb->vertex_count * n;
    if (cap < need) {
        float *grown = (float *)realloc(buf, need * sizeof *buf);
        if (!grown)
            return pb->inputs;
        buf = grown;
        cap = need;
    }
    memcpy(buf, pb->inputs, need * sizeof *buf);
    if (frame != s_frame) {
        frame = s_frame;
        hud_flip(&hud);
    }
    hud_squeeze(&hud, buf, n, pb->vertex_count,
                pb->index_count * 4 == pb->vertex_count * 6 ? 4 : pb->vertex_count,
                b->stage_valid & 1 ? b->stage[0].offset : 0);
    return buf;
#else
    (void)s;
    return pb->inputs;
#endif
}

static void draw_program(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aProgramBatch *pb = b->program;
    const Nv2aRenderState *rs = b->state;
    FullConsts f;
    Consts k;
    ProgConsts pc;
    static GLuint elt;
    uint32_t voff = 0, ioff = 0, base = 0, i, n = 0, mask = pb->input_mask;
    GLuint fs;
    Prog *p;
    Rt *src = NULL;

    if (!(pb->points ? pb->vertex_count : pb->index_count) || !device_up() || !bind(s, rs))
        return;
    if (resolve_alias(b))
        return;
    if (!(p = prog_get(pb)))
        return;
    if (pb->stream_va && !(src = rt_stream(pb->stream_va, pb->vertex_count)))
        return;

    full_consts(b, &f);
    fill_vp_alpha(&k, rs);
    wbuf_fill(&k, rs, b);
    fs = rc_fs(&f, &k, wbuf_on(rs) ? 2 : 0);   /* before the arrays: rc_check sets its own */

    pc.pa[0] = pb->aa_sx;
    pc.pa[1] = pb->aa_sy;
    pc.pa[2] = pb->near_z;
    pc.pa[3] = pb->clip_near_z ? 1.0f : 0.0f;
    pc.pf[0] = pb->fog_enable ? 1.0f : 0.0f;
    pc.pf[1] = (float)pb->fog_mode;
    pc.pf[2] = pb->fog_param[0];
    pc.pf[3] = pb->fog_param[1];
    /* Only oFog.x is read. A program that writes it hides what was there, which
     * differs from draw to draw where nothing else of UP does. */
    pc.cf[0] = pc.cf[1] = pc.cf[2] = 0.0f;
    pc.cf[3] = 1.0f;
#ifdef NV2A_BACKEND_HAS_CARRY_FOG
    if (!p->fog)
        memcpy(pc.cf, pb->carry_fog, sizeof pc.cf);
#endif
    memset(pc.pt, 0, sizeof pc.pt);
    memset(pc.ps, 0, sizeof pc.ps);
    memset(pc.sf, 0, sizeof pc.sf);
    if (pb->points) {
        pc.pt[0] = pb->point_size;
        pc.pt[1] = pb->point_sprite ? 1.0f : 0.0f;
        for (i = 0; i < 4; i++)
            memcpy(pc.ps[i], pb->point_scale[i], sizeof pb->point_scale[i]);
    }
    if (src) {
        pc.sf[0] = (pb->stream_va - src->va) / 4;
        pc.sf[1] = src->w;
        if (src->swz)
            xbox_swizzle_masks(src->w, src->h, &pc.sf[2], &pc.sf[3]);
        tex_bind(UNIT_STREAM, GL_TEXTURE_2D, src->tex);
    }
    if (!prog_put(pb, s_wide ? hud_inputs(s, b) : pb->inputs,
                  pb->vertex_count * (uint32_t)p->stride, &k, &f, &pc, &voff, &ioff))
        return;
    if (elt != s_db.buf)
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elt = s_db.buf);
    /* The vertices start at a multiple of their stride: with the first one's
     * number in the draw, the arrays stay as they are from draw to draw. */
    if (!pb->points && !safe(SAFE_FORMAT)) {
        base = p->stride ? voff / (uint32_t)p->stride : 0;
        voff = 0;
    }
    if (voff || mask != s_attr_prog) {
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            if ((mask >> i) & 1)
                attr(i, 4, GL_FLOAT, GL_FALSE, p->stride, voff + 16 * n++);
        s_attr_prog = voff ? 0 : mask;
    }
    attr_mask(mask);

    use_stages(p->vs, fs);
    clip_dist(1);
    raster_clip(rs);
    set_output_state(rs);
    td_draw(pb->index_count == 6 && pb->vertex_count == 4);
    if (pb->points) {
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            if ((mask >> i) & 1)
                glVertexAttribDivisor(i, 1);
        glDrawArraysInstanced(GL_TRIANGLE_FAN, 0, 4, (GLsizei)pb->vertex_count);
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            if ((mask >> i) & 1)
                glVertexAttribDivisor(i, 0);
        tex_bind(UNIT_STREAM, GL_TEXTURE_2D, 0);    /* drawn into again later */
    } else {
        glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)pb->index_count, GL_UNSIGNED_INT,
                                 (const void *)(uintptr_t)ioff, (GLint)base);
    }
    td_end();
    s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->gen++;
    gl_check("draw_program");
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    const GLsizei stride = sizeof(Nv2aVertex);
    GLuint tex = 0;
    Consts k;
    uint32_t bytes = b->count * (uint32_t)sizeof(Nv2aVertex), off = 0;

    s_tm.draws++;
    if (reflect_skip(s))
        return;
    if (b->program) {
        draw_program(s, b);
        return;
    }
    if (!b->count || !device_up() || !bind(s, rs))
        return;
    if (s_log_draws)
        log_draw(b->full ? "combiner" : b->texture ? "textured" : "untextured", s, b);
    if (b->full && !safe(SAFE_RC)) {
        s_path[2]++;
        if (!resolve_alias(b))
            draw_full(b);
        return;
    }
    if (safe(SAFE_BGRA)) {
        /* 0xAARRGGBB is B, G, R, A in memory: swap to R, G, B, A. */
        static Nv2aVertex *cv;
        static uint32_t cap;
        uint32_t i;
        if (cap < b->count) {
            Nv2aVertex *n = (Nv2aVertex *)realloc(cv, b->count * sizeof *cv);
            if (!n)
                return;
            cv = n;
            cap = b->count;
        }
        for (i = 0; i < b->count; i++) {
            uint32_t d = b->vertices[i].diffuse;
            cv[i] = b->vertices[i];
            cv[i].diffuse = (d & 0xFF00FF00u) | ((d >> 16) & 0xFFu) | ((d & 0xFFu) << 16);
        }
        if (!ring_put(&s_vb, cv, bytes, 16, &off))
            return;
    } else if (!ring_put(&s_vb, b->vertices, bytes, 16, &off)) {
        return;
    }
    attr(0, 3, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertex, x));
    attr(1, 1, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertex, rhw));
    if (safe(SAFE_BGRA))
        attr(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, off + offsetof(Nv2aVertex, diffuse));
    else
        attr(2, GL_BGRA, GL_UNSIGNED_BYTE, GL_TRUE, stride, off + offsetof(Nv2aVertex, diffuse));
    attr(3, 2, GL_FLOAT, GL_FALSE, stride, off + offsetof(Nv2aVertex, u));
    attr_mask(0xF);

    if (b->texture) {
        tex = tex_get(b->texture);
        if (!tex)
            s_path[3]++;
    }
    s_path[tex ? 0 : 1]++;

    fill_vp_alpha(&k, rs);
    k.tx[0] = tex ? 1.0f / (float)b->texture->width : 0.0f;
    k.tx[1] = tex ? 1.0f / (float)b->texture->height : 0.0f;
    wbuf_fill(&k, rs, b);
    if (!ub_put(UB_C, &k, sizeof k))
        return;

    if (tex) {
        tex_bind(0, GL_TEXTURE_2D, tex);
        samp_bind(0, sampler(b->texture));
        use_stages(s_vs_simple, s_fs_simple[wbuf_on(rs) ? 2 : 0]);
    } else {
        use_stages(s_vs_simple, s_fs_simple[wbuf_on(rs) ? 3 : 1]);
    }
    clip_dist(0);
    raster_clip(rs);
    set_output_state(rs);
    td_draw(b->count == 6);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)b->count);
    td_end();
    s_cur_rt->dirty = s_cur_rt->drawn = 1;
    s_cur_rt->gen++;
    gl_check("draw");
}

/* ---- Shadow comparison (RECOMP_GPUBE_SHADOW) ------------------------------
 *
 * The CPU rasteriser drew the frame into guest memory and this back end drew
 * the same input into its own surfaces. At each flip every surface drawn into
 * is read back and compared with guest memory, RGB only (alpha of an X8
 * surface means nothing). A frame that differs by more than a rounding step
 * is written to logs/compare/ as three BMPs: the CPU's, this back end's and
 * their difference (x4). Every 50 flips a summary, with the draws by path. */

static uint32_t s_cmp_frames, s_cmp_bad, s_cmp_dumps, s_cmp_worst_px;
static uint32_t s_cmp_worst_frame, s_cmp_worst_va;

static void cmp_rgb(uint32_t px, uint32_t bpp, int *r, int *g, int *b)
{
    if (bpp == 4) {
        *r = (px >> 16) & 0xFF; *g = (px >> 8) & 0xFF; *b = px & 0xFF;
    } else {
        *r = (int)d3d8_expand_channel((px >> 11) & 0x1F, 5);
        *g = (int)d3d8_expand_channel((px >> 5) & 0x3F, 6);
        *b = (int)d3d8_expand_channel(px & 0x1F, 5);
    }
}

static uint32_t cmp_px(const uint8_t *row, uint32_t x, uint32_t bpp)
{
    return bpp == 4 ? ((const uint32_t *)row)[x] : ((const uint16_t *)row)[x];
}

/* 24-bit BMP of a w x h image; pixel(x, y) returns 0x00RRGGBB. */
static void cmp_write_bmp(const char *path, uint32_t w, uint32_t h,
                          const uint8_t *base, uint32_t pitch, uint32_t bpp,
                          const uint8_t *base2, uint32_t pitch2)
{
    uint32_t row = w * 3, pad = (4 - (row & 3)) & 3, size = 54 + (row + pad) * h, x, y;
    uint8_t hdr[54], *line;
    FILE *f = fopen(path, "wb");

    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &size, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    line = (uint8_t *)calloc(1, row + pad);
    for (y = h; y-- > 0;) {                     /* bottom-up */
        const uint8_t *a = base + (size_t)y * pitch;
        const uint8_t *b2 = base2 ? base2 + (size_t)y * pitch2 : NULL;
        for (x = 0; x < w; x++) {
            int r, g, b;
            cmp_rgb(cmp_px(a, x, bpp), bpp, &r, &g, &b);
            if (b2) {                           /* difference image */
                int r2, g2, bb2;
                cmp_rgb(cmp_px(b2, x, bpp), bpp, &r2, &g2, &bb2);
                r = abs(r - r2) * 4; g = abs(g - g2) * 4; b = abs(b - bb2) * 4;
                if (r > 255) r = 255;
                if (g > 255) g = 255;
                if (b > 255) b = 255;
            }
            if (line) {
                line[x * 3 + 0] = (uint8_t)b;
                line[x * 3 + 1] = (uint8_t)g;
                line[x * 3 + 2] = (uint8_t)r;
            }
        }
        if (line)
            fwrite(line, 1, row + pad, f);
    }
    free(line);
    fclose(f);
}

static void shadow_compare(Rt *r)
{
    const uint8_t *cpu = GUEST(r->va);
    uint32_t cpu_pitch = r->pitch, gpu_pitch = r->w * r->bpp;
    uint8_t *lin = NULL, *gpu;
    uint32_t x, y, diff = 0, big = 0, maxd = 0;

    gpu = (uint8_t *)malloc((size_t)gpu_pitch * r->h);
    if (!gpu)
        return;
    /* The rasteriser's swizzled surface, row-major, to compare like for like. */
    if (r->swz) {
        lin = (uint8_t *)malloc((size_t)r->w * r->h * r->bpp);
        if (!lin) {
            free(gpu);
            return;
        }
        rt_swz_copy(r, lin, r->w * r->bpp, 0);
        cpu = lin;
        cpu_pitch = r->w * r->bpp;
    }
    rt_read(r, gpu);
    for (y = 0; y < r->h; y++) {
        const uint8_t *a = cpu + (size_t)y * cpu_pitch;
        const uint8_t *g = gpu + (size_t)y * gpu_pitch;
        for (x = 0; x < r->w; x++) {
            int r1, g1, b1, r2, g2, b2, d;
            cmp_rgb(cmp_px(a, x, r->bpp), r->bpp, &r1, &g1, &b1);
            cmp_rgb(cmp_px(g, x, r->bpp), r->bpp, &r2, &g2, &b2);
            d = abs(r1 - r2);
            if (abs(g1 - g2) > d) d = abs(g1 - g2);
            if (abs(b1 - b2) > d) d = abs(b1 - b2);
            if (d) diff++;
            if (d > 8) big++;
            if ((uint32_t)d > maxd) maxd = (uint32_t)d;
        }
    }
    s_cmp_frames++;
    if (big) {
        s_cmp_bad++;
        if (big > s_cmp_worst_px) {
            s_cmp_worst_px = big;
            s_cmp_worst_frame = s_frame;
            s_cmp_worst_va = r->va;
        }
        /* The first differing frames, then one in every 100 and every frame
         * that differs badly (an outlier is the interesting one), at most 40. */
        if (s_cmp_dumps < 40 && (s_cmp_dumps < 6 || s_frame % 100 == 0 || big > 10000)) {
            char p[160];
            mkdir("logs", 0755);
            mkdir("logs/compare", 0755);
            snprintf(p, sizeof p, "logs/compare/f%05u_%08X_cpu.bmp", s_frame, r->va);
            cmp_write_bmp(p, r->w, r->h, cpu, cpu_pitch, r->bpp, NULL, 0);
            snprintf(p, sizeof p, "logs/compare/f%05u_%08X_gpu.bmp", s_frame, r->va);
            cmp_write_bmp(p, r->w, r->h, gpu, gpu_pitch, r->bpp, NULL, 0);
            snprintf(p, sizeof p, "logs/compare/f%05u_%08X_diff.bmp", s_frame, r->va);
            cmp_write_bmp(p, r->w, r->h, cpu, cpu_pitch, r->bpp, gpu, gpu_pitch);
            glog("[GPUBE-SHADOW] frame %u surface %08X %ux%u: %u px differ, "
                            "%u by more than 8, max %u -> logs/compare/f%05u_%08X_*.bmp\n",
                    s_frame, r->va, r->w, r->h, diff, big, maxd, s_frame, r->va);
            /* The next frame's draws, after the first difference and after
             * every tenth dump. */
            if (s_cmp_dumps % 10 == 0)
                s_log_draws = 2;
            s_cmp_dumps++;
        }
    }
    free(gpu);
    free(lin);
}

static void shadow_report(void)
{
    if (s_frame % 50)
        return;
    glog("[GPUBE-SHADOW] %u surfaces compared, %u differ (worst: frame %u "
                    "surface %08X, %u px); draws: %u textured, %u untextured, %u combiner, "
                    "%u missing texture, %u missing stage texture\n",
            s_cmp_frames, s_cmp_bad, s_cmp_worst_frame, s_cmp_worst_va, s_cmp_worst_px,
            s_path[0], s_path[1], s_path[2], s_path[3], s_path[4]);
    fflush(stderr);
    s_cmp_frames = s_cmp_bad = s_cmp_worst_px = 0;
    memset(s_path, 0, sizeof s_path);
}

/* RECOMP_GPUBE_SHOT=<frame>,<frame>,...: at those flips, every surface
 * drawn in the frame, from the GPU as it was drawn (row-major, at the drawn
 * size), to shot_f<frame>_<address>.bmp in the working folder. For
 * comparing runs frame for frame: guest memory may be behind or never
 * written (resident_on, writeback_on). */
static void shot_frame(void)
{
    const char *e = getenv("RECOMP_GPUBE_SHOT"), *q;
    uint32_t i;
    if (!e)
        return;
    for (q = e; *q; ) {
        char *end;
        unsigned long f = strtoul(q, &end, 10);
        if (end == q)
            break;
        if (f == s_frame)
            break;
        q = *end ? end + 1 : end;
        if (!*q)
            return;
    }
    if (!*q)
        return;
    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        uint8_t *px;
        char path[64];
        if (!r->tex || r->frame != s_frame || !(px = (uint8_t *)malloc((size_t)r->tw * r->th * r->bpp)))
            continue;
        rt_read(r, px);
        snprintf(path, sizeof path, "shot_f%05u_%08X.bmp", s_frame, r->va);
        cmp_write_bmp(path, r->tw, r->th, px, r->tw * r->bpp, r->bpp, NULL, 0);
        free(px);
    }
}

static void be_flip(void)
{
    uint32_t i;

    shot_frame();

    if (!s_ready)
        return;
    if (nv2a_backend_shadow()) {
        /* s_log_draws: 2 = set during this frame's comparison, log the next
         * one; 1 = that frame has been logged, stop. */
        if (s_log_draws == 1) {
            s_log_draws = 0;
            glog("[GPUBE-DRAW] --- end of frame %u\n", s_frame);
        }
        for (i = 0; i < MAX_RT; i++)
            if (s_rt[i].tex && s_rt[i].drawn) {
                shadow_compare(&s_rt[i]);
                s_rt[i].drawn = 0;
            }
        if (s_log_draws == 2) {
            s_log_draws = 1;
            s_log_seq = 0;
            glog("[GPUBE-DRAW] --- draws of frame %u\n", s_frame + 1);
        }
        shadow_report();
    }
    if (resident_on()) {
        /* Last flip's readbacks, which the GPU has finished, then this one's;
         * none without writeback_on. */
        rt_complete_all();
        if (writeback_on())
            for (i = 0; i < MAX_RT; i++)
                if (s_rt[i].tex)
                    rt_queue(&s_rt[i]);
    } else {
        for (i = 0; i < MAX_RT; i++)
            if (s_rt[i].tex)
                rt_queue(&s_rt[i]);
        rt_complete_all();      /* one wait for the GPU, not one per surface */
    }
    /* Read the surface in again on the next draw: between frames the CPU
     * may write it (image blits, a title clearing it by hand). */
    s_cur_rt = NULL;
    wide_flip();
    s_frame++;
    s_epoch++;
    s_tm.frames++;
    for (i = 0; i < MAX_RT; i++)
        if (s_rt[i].tex)
            watch_guard(&s_rt[i], 1);
    tm_gpu_frame();
    tm_report();
    gl_check("flip");
    if (texstat_on())
        texstat_report();
    if (s_check_tex && (s_frame % 100) == 0) {
        glog("[GPUBE-TEXCHECK] %u textures checked, %u mismatches\n",
                s_check_tex, s_check_bad);
        fflush(stderr);
    }
}

/* A semaphore release: what the GPU drew before it is in memory when the
 * title sees the release (D3D waits on it before it locks a surface). The
 * current target is written back when it is left or at the flip, as before. */
static void be_sync(void)
{
    s_tm.syncs++;
    s_epoch++;
    if (s_ready && !resident_on()) {
        rt_complete_all();
        gl_check("sync");
    }
}

/* ---- Showing the frame (Switch) ----------------------------------------
 *
 * Where the platform gives the context a window (nf_gl_window: the Switch's
 * default NWindow), the surface the title flipped to is shown here, right
 * after be_flip has written it to guest memory: drawn as one textured quad
 * to the default framebuffer, 4:3 or 16:9 (wide_flip) and as large as the
 * window allows, black around it (not glBlitFramebuffer, which Switch Mesa
 * misplaces), then the overlay (xboxrecomp video/overlay.c) over the 640x480
 * picture, then nf_gl_swap. A surface drawn this frame is shown from its texture; any
 * other is read from guest memory -- what the CPU wrote, or nothing yet. A
 * 2x-wide anti-aliased surface is filtered down by the quad. */
void xbox_FramebufferWindowSetPresenter(void (*fn)(uint32_t fb_va, uint32_t pitch));
void xbox_OverlayInput(unsigned edges);
void xbox_OverlayRects(void (*rect)(void *u, int x, int y, int w, int h,
                                    uint8_t r, uint8_t g, uint8_t b, uint8_t a),
                       void *u, double fps);
#ifdef __SWITCH__
unsigned xbox_nx_menu_edges(void);      /* xboxrecomp input/xinput_nx.c */
#endif

static const char s_show_vs[] =
    "uniform vec4 box;      /* x0, y0, x1, y1 in clip space */\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 c = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1));\n"
    "    gl_Position = vec4(mix(box.xy, box.zw, c), 0.0, 1.0);\n"
    "    v_uv = vec2(c.x, 1.0 - c.y);   /* surface row 0 at the top */\n"
    "}\n";
static const char s_show_fs[] =
    "in vec2 v_uv;\n"
    "uniform sampler2D t0;\n"
    "layout(location = 0) out vec4 o_c;\n"
    "void main() { o_c = vec4(texture(t0, v_uv).rgb, 1.0); }\n";
/* The overlay: rectangles in the 640x480 picture, one batch. */
static const char s_ovl_vs[] =
    "uniform vec4 box;\n"
    "layout(location = 0) in vec2 a_p; layout(location = 1) in vec4 a_c;\n"
    "out vec4 v_c;\n"
    "void main() {\n"
    "    gl_Position = vec4(box.x + a_p.x / 640.0 * (box.z - box.x),\n"
    "                       box.w - a_p.y / 480.0 * (box.w - box.y), 0.0, 1.0);\n"
    "    v_c = a_c;\n"
    "}\n";
static const char s_ovl_fs[] =
    "in vec4 v_c;\n"
    "layout(location = 0) out vec4 o_c;\n"
    "void main() { o_c = v_c; }\n";

typedef struct { float x, y; uint8_t c[4]; } OvlV;

static GLuint s_show_prog, s_ovl_prog, s_show_tex, s_show_samp;
static GLint  s_show_box, s_ovl_box;
static uint32_t s_show_w, s_show_h, s_show_bpp;
static OvlV  *s_ovl;
static uint32_t s_novl, s_ovl_cap;

static void ovl_rect(void *u, int x, int y, int w, int h,
                     uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    static const float k[6][2] = { {0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1} };
    uint32_t i;
    (void)u;
    if (s_novl + 6 > s_ovl_cap) {
        uint32_t cap = s_ovl_cap ? s_ovl_cap * 2 : 6 * 512;
        OvlV *n = (OvlV *)realloc(s_ovl, cap * sizeof *n);
        if (!n)
            return;
        s_ovl = n;
        s_ovl_cap = cap;
    }
    for (i = 0; i < 6; i++) {
        OvlV *v = &s_ovl[s_novl++];
        v->x = (float)x + k[i][0] * (float)w;
        v->y = (float)y + k[i][1] * (float)h;
        v->c[0] = r; v->c[1] = g; v->c[2] = b; v->c[3] = a;
    }
}

/* The texture to show for the surface at fb_va: its own when drawn this
 * frame, else guest memory uploaded (640 pixels a row at 2 or 4 bytes, or
 * 1280 at 4: the driving image's anti-aliased surface). */
static GLuint show_tex(uint32_t fb_va, uint32_t pitch)
{
    uint32_t i, bpp, w = 640, h = 480;

    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        if (r->tex && r->va == fb_va && r->pitch == pitch && !r->swz && r->frame + 1 == s_frame)
            return r->tex;
    }
    bpp = pitch % 640 ? 0 : pitch / 640;
    if (bpp == 8) {
        bpp = 4;
        w = 1280;
    }
    if ((bpp != 2 && bpp != 4) || !guest_range_ok(fb_va, pitch * h))
        return 0;
    if (!s_show_tex)
        glGenTextures(1, &s_show_tex);
    tex_bind(UNIT_SCRATCH, GL_TEXTURE_2D, s_show_tex);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(pitch / bpp));
    if (w != s_show_w || h != s_show_h || bpp != s_show_bpp) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, (GLint)rt_ifmt(bpp), (GLsizei)w, (GLsizei)h, 0,
                     rt_fmt(bpp), rt_type(bpp), GUEST(fb_va));
        s_show_w = w;
        s_show_h = h;
        s_show_bpp = bpp;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, rt_fmt(bpp),
                        rt_type(bpp), GUEST(fb_va));
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    return s_show_tex;
}

static void be_present(uint32_t fb_va, uint32_t pitch)
{
    static double t_fps, fps;
    static uint32_t flips;
    float box[4], ax, ay, shape = s_show_wide ? 16.0f / 9.0f : 4.0f / 3.0f;
    int sw, sh;
    GLuint tex;
    double now;

    if (!s_ready || !nf_gl_window(&sw, &sh))
        return;
    now = texstat_now_ms();
    flips++;
    if (!t_fps) {
        t_fps = now;
    } else if (now - t_fps >= 1000.0) {
        fps = flips * 1000.0 / (now - t_fps);
        flips = 0;
        t_fps = now;
    }
#ifdef __SWITCH__
    {
        unsigned k = xbox_nx_menu_edges();
        if (k)
            xbox_OverlayInput(k);
    }
#endif
    if (!s_show_prog) {
        const char *v[2] = { s_glsl_head, s_show_vs }, *f[2] = { s_glsl_head, s_show_fs };
        const char *ov[2] = { s_glsl_head, s_ovl_vs }, *of[2] = { s_glsl_head, s_ovl_fs };
        s_show_prog = build(v, 2, f, 2, "present");
        s_ovl_prog = build(ov, 2, of, 2, "overlay");
        if (!s_show_prog || !s_ovl_prog) {
            be_fail("present shaders did not build");
            return;
        }
        s_show_box = glGetUniformLocation(s_show_prog, "box");
        s_ovl_box = glGetUniformLocation(s_ovl_prog, "box");
        glGenSamplers(1, &s_show_samp);
        glSamplerParameteri(s_show_samp, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri(s_show_samp, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameteri(s_show_samp, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glSamplerParameteri(s_show_samp, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    tex = show_tex(fb_va, pitch);

    /* As large as fits, centred. */
    ax = (float)sh * shape <= (float)sw ? (float)sh * shape / (float)sw : 1.0f;
    ay = (float)sw / shape < (float)sh ? (float)sw / shape / (float)sh : 1.0f;
    box[0] = -ax; box[1] = -ay; box[2] = ax; box[3] = ay;

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, sw, sh);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    clip_dist(0);
    {
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        glClearBufferfv(GL_COLOR, 0, black);
    }
    td_begin("present to the window");
    if (tex) {
        attr_mask(0);
        use_prog(s_show_prog);
        glUniform4f(s_show_box, box[0], box[1], box[2], box[3]);
        tex_bind(0, GL_TEXTURE_2D, tex);
        samp_bind(0, s_show_samp);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    s_novl = 0;
    xbox_OverlayRects(ovl_rect, NULL, fps);
    if (s_novl) {
        uint32_t off;
        if (ring_put(&s_vb, s_ovl, s_novl * (uint32_t)sizeof(OvlV), 16, &off)) {
            attr(0, 2, GL_FLOAT, GL_FALSE, sizeof(OvlV), off + offsetof(OvlV, x));
            attr(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(OvlV), off + offsetof(OvlV, c));
            attr_mask(0x3);
            use_prog(s_ovl_prog);
            glUniform4f(s_ovl_box, box[0], box[1], box[2], box[3]);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glBlendEquation(GL_FUNC_ADD);
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)s_novl);
            glDisable(GL_BLEND);
        }
    }
    td_end();
    gl_check("present");
    {
        double t1 = texstat_now_ms();
        nf_gl_swap();
        s_tm.swap_ms += texstat_now_ms() - t1;
        s_tm.present_ms += t1 - now;
    }
    /* Back to the surfaces; the next bind sets target and viewport. */
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_fbo);
    gl_check("swap");
    s_tm.in_ms += texstat_now_ms() - now;
}

/* The executor is about to read guest memory as vertex data (Nightfire's
 * driving image reads a 128x128 render target as per-vertex colours): what
 * this file drew there goes to guest memory first. */
static void be_memory(uint32_t va, uint32_t bytes)
{
    uint32_t i, hi = va + bytes;
    if (!s_ready)
        return;
    for (i = 0; i < MAX_RT; i++) {
        Rt *r = &s_rt[i];
        if (!r->tex || r->va >= hi || r->va + rt_bytes(r) <= va || !(r->dirty || r->pending))
            continue;
        s_tm.vtx++;
        rt_download(r);
    }
}

static int be_stream(uint32_t va, uint32_t count, const Nv2aSurface *target)
{
    Rt *r = s_ready ? rt_stream(va, count) : NULL;
    uint32_t bytes = SURF_SWZ(target)
        ? SURF_SWZ_W(target) * SURF_SWZ_H(target) * target->bytes_per_pixel
        : target->pitch * target->height;

    if (!r || (target->color_va < r->va + rt_bytes(r) && r->va < target->color_va + bytes))
        return 0;
    r->last_use = ++s_use;      /* bind(target) must not push it out */
    return 1;
}

/* The executor's calls, timed for RECOMP_GPUBE_TIMING (s_tm.in_ms). */
static void tm_clear(const Nv2aSurface *s, const Nv2aRenderState *rs, uint32_t flags,
                     uint32_t argb, uint32_t zstencil)
{
    double t0 = texstat_now_ms();
    be_clear(s, rs, flags, argb, zstencil);
    s_tm.in_ms += texstat_now_ms() - t0;
}

static void tm_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    double t0 = texstat_now_ms();
    be_draw(s, b);
    s_tm.in_ms += texstat_now_ms() - t0;
}

static void tm_flip(void)
{
    double t0 = texstat_now_ms();
    be_flip();
    s_tm.in_ms += texstat_now_ms() - t0;
}

static void tm_sync(void)
{
    double t0 = texstat_now_ms();
    be_sync();
    s_tm.in_ms += texstat_now_ms() - t0;
}

/* Vertex programs run here unless RECOMP_GPU_VSH=0 (the executor asks). */
static Nv2aBackend s_backend = { tm_clear, tm_draw, tm_flip, tm_sync,
                                 NV2A_BACKEND_CAP_PROGRAM | NV2A_BACKEND_CAP_POINTS, be_memory,
                                 be_stream };

/* No GL: hand the work back to the CPU rasteriser, from the next batch on.
 * Called on the NV2A thread, between the executor's calls into this file. */
static void be_fail(const char *why)
{
    glog("[GPUBE] %s: the CPU rasteriser draws instead\n", why);
    nv2a_backend_register(NULL);
}

void nightfire_gpu_backend_register(void)
{
    if (safe(SAFE_VSH))
        s_backend.caps &= ~NV2A_BACKEND_CAP_PROGRAM;
    if (safe(SAFE_POINTS))
        s_backend.caps &= ~NV2A_BACKEND_CAP_POINTS;
    if (safe(SAFE_VTEX))
        s_backend.stream = NULL;
    nv2a_backend_register(&s_backend);
    xbox_FramebufferWindowSetPresenter(be_present);
    glog("[GPUBE] GL back end registered\n");
}

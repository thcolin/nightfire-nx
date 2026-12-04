/*
 * The GL context of the GL back end (nv2a_gl_backend.c) on the Switch.
 *
 * Desktop GL 4.1 core through switch-mesa's EGL, offscreen as on macOS
 * (gl_context_cgl.c): the back end draws into framebuffer objects only and
 * the SDL window shows guest memory, so the context needs no drawable. It is
 * made current without a surface (EGL_KHR_surfaceless_context), or on a
 * 16x16 pbuffer where the driver refuses that. switch-mesa has no pbuffer
 * config: a window config, used surfaceless, then. SDL keeps the default
 * NWindow for its own renderer, so this context must not take it.
 *
 * Created the first time it is asked for and made current on the calling
 * thread (the NV2A thread); a later call only makes it current again. The
 * display is the one SDL initialised too: it is never terminated here.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdio.h>
#include <stdlib.h>
#include <switch.h>

#include "nightfire.h"

static EGLDisplay s_dpy = EGL_NO_DISPLAY;
static EGLContext s_ctx = EGL_NO_CONTEXT;
static EGLSurface s_surf = EGL_NO_SURFACE;

static int egl_fail(const char *what)
{
    fprintf(stderr, "[GPUBE] EGL: %s failed (0x%04X)\n", what, (unsigned)eglGetError());
    return 0;
}

int nf_gl_init(void)
{
    if (s_ctx == EGL_NO_CONTEXT) {
        static const EGLint cfg_attr[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_NONE
        };
        static const EGLint ctx_attr[] = {
            EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
            EGL_CONTEXT_MAJOR_VERSION_KHR, 4,
            EGL_CONTEXT_MINOR_VERSION_KHR, 1,
            EGL_NONE
        };
        EGLConfig cfg;
        EGLint n = 0;

        s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (s_dpy == EGL_NO_DISPLAY)
            return egl_fail("eglGetDisplay");
        if (!eglInitialize(s_dpy, NULL, NULL))
            return egl_fail("eglInitialize");
        if (!eglBindAPI(EGL_OPENGL_API))
            return egl_fail("eglBindAPI(EGL_OPENGL_API)");
        /* switch-mesa lists window configs only: without a pbuffer one,
         * any desktop-GL config, then current without a surface. */
        if (!eglChooseConfig(s_dpy, cfg_attr, &cfg, 1, &n) || n < 1) {
            static const EGLint any_attr[] = {
                EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
                EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                EGL_NONE
            };
            if (!eglChooseConfig(s_dpy, any_attr, &cfg, 1, &n) || n < 1)
                return egl_fail("eglChooseConfig");
        }
        s_ctx = eglCreateContext(s_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
        if (s_ctx == EGL_NO_CONTEXT)
            return egl_fail("eglCreateContext (GL 4.1 core)");
        /* NF_GL_WINDOW=1 (diagnostic, with RECOMP_FB_WINDOW=0): the default
         * NWindow as this context's surface, the way the other ports draw. */
        if (getenv("NF_GL_WINDOW") && *getenv("NF_GL_WINDOW") == '1') {
            s_surf = eglCreateWindowSurface(s_dpy, cfg, (EGLNativeWindowType)nwindowGetDefault(), NULL);
            if (s_surf == EGL_NO_SURFACE)
                return egl_fail("eglCreateWindowSurface");
        } else if (!eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s_ctx)) {
            static const EGLint pb_attr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
            s_surf = eglCreatePbufferSurface(s_dpy, cfg, pb_attr);
            if (s_surf == EGL_NO_SURFACE)
                return egl_fail("eglCreatePbufferSurface");
        }
        fprintf(stderr, "[GPUBE] EGL GL 4.1 core context, %s\n",
                s_surf == EGL_NO_SURFACE ? "surfaceless" : "on a 16x16 pbuffer");
    }
    /* Per thread: SDL binds GLES on its own thread. */
    if (!eglBindAPI(EGL_OPENGL_API))
        return egl_fail("eglBindAPI(EGL_OPENGL_API)");
    if (!eglMakeCurrent(s_dpy, s_surf, s_surf, s_ctx))
        return egl_fail("eglMakeCurrent");
    return 1;
}

void *nf_gl_proc(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

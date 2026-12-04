/*
 * The GL context of the GL back end (nv2a_gl_backend.c) on the Switch.
 *
 * Desktop GL 4.1 core through switch-mesa's EGL, on a window surface on the
 * default NWindow, the way the other Switch ports draw: the back end draws
 * into framebuffer objects, and at every flip shows the finished surface on
 * this window itself (nf_gl_window, nf_gl_swap). There is no SDL window
 * beside it (main.c sets RECOMP_FB_WINDOW=0): a second context next to SDL's
 * GLES renderer, surfaceless, took the process down at the first movie frame
 * with no report.
 *
 * Created the first time it is asked for and made current on the calling
 * thread (the NV2A thread); a later call only makes it current again.
 *
 * The window is 1920x1080 when the console starts docked, 1280x720 in the
 * hand; the system scales it if the mode changes later.
 * RECOMP_GPUBE_VSYNC=1 waits for vblank at each swap (eglSwapInterval 1);
 * by default it does not, as the title paces itself with its flip hold.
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
static EGLConfig  s_cfg;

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
            EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
            EGL_NONE
        };
        static const EGLint ctx_attr[] = {
            EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
            EGL_CONTEXT_MAJOR_VERSION_KHR, 4,
            EGL_CONTEXT_MINOR_VERSION_KHR, 1,
            EGL_NONE
        };
        NWindow *win = nwindowGetDefault();
        EGLConfig cfg;
        EGLint n = 0, w = 0, h = 0;
        const char *e = getenv("RECOMP_GPUBE_VSYNC");

        if (appletGetOperationMode() == AppletOperationMode_Console)
            nwindowSetDimensions(win, 1920, 1080);
        else
            nwindowSetDimensions(win, 1280, 720);
        s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (s_dpy == EGL_NO_DISPLAY)
            return egl_fail("eglGetDisplay");
        if (!eglInitialize(s_dpy, NULL, NULL))
            return egl_fail("eglInitialize");
        if (!eglBindAPI(EGL_OPENGL_API))
            return egl_fail("eglBindAPI(EGL_OPENGL_API)");
        if (!eglChooseConfig(s_dpy, cfg_attr, &cfg, 1, &n) || n < 1)
            return egl_fail("eglChooseConfig");
        s_surf = eglCreateWindowSurface(s_dpy, cfg, (EGLNativeWindowType)win, NULL);
        if (s_surf == EGL_NO_SURFACE)
            return egl_fail("eglCreateWindowSurface");
        s_cfg = cfg;
        s_ctx = eglCreateContext(s_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
        if (s_ctx == EGL_NO_CONTEXT)
            return egl_fail("eglCreateContext (GL 4.1 core)");
        if (!eglMakeCurrent(s_dpy, s_surf, s_surf, s_ctx))
            return egl_fail("eglMakeCurrent");
        eglSwapInterval(s_dpy, e && *e == '1' ? 1 : 0);
        eglQuerySurface(s_dpy, s_surf, EGL_WIDTH, &w);
        eglQuerySurface(s_dpy, s_surf, EGL_HEIGHT, &h);
        fprintf(stderr, "[GPUBE] EGL GL 4.1 core context on the default window, %dx%d, "
                        "swap interval %d\n", w, h, e && *e == '1' ? 1 : 0);
        return 1;
    }
    if (!eglMakeCurrent(s_dpy, s_surf, s_surf, s_ctx))
        return egl_fail("eglMakeCurrent");
    return 1;
}

/* The compile thread's context: shares the first one's objects, current
 * with no surface (EGL_KHR_surfaceless_context). RECOMP_GPUBE_ASYNC_COMPILE=0
 * in the back end does without it. */
int nf_gl_worker(void)
{
    static const EGLint ctx_attr[] = {
        EGL_CONTEXT_OPENGL_PROFILE_MASK_KHR, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT_KHR,
        EGL_CONTEXT_MAJOR_VERSION_KHR, 4,
        EGL_CONTEXT_MINOR_VERSION_KHR, 1,
        EGL_NONE
    };
    EGLContext c;

    if (s_ctx == EGL_NO_CONTEXT || !eglBindAPI(EGL_OPENGL_API))
        return 0;
    c = eglCreateContext(s_dpy, s_cfg, s_ctx, ctx_attr);
    if (c == EGL_NO_CONTEXT)
        return egl_fail("eglCreateContext (compile thread)");
    if (!eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c))
        return egl_fail("eglMakeCurrent (compile thread, no surface)");
    fprintf(stderr, "[GPUBE] EGL compile context, sharing the first\n");
    return 1;
}

void *nf_gl_proc(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

/* The window, once per flip: also where the applet's messages are taken in.
 * With the back end drawing on the default window there is no SDL event
 * loop (main.c, RECOMP_FB_WINDOW=0), and nothing else pumps them: the
 * application never heard that it had left the foreground and went on
 * presenting to a display it no longer had -- libnx binder NoInit, an
 * Atmosphere fatal 2349-0008 when HOME was pressed (2026-12-04). Out of
 * focus nothing is presented; an exit request ends the process. */
int nf_gl_window(int *w, int *h)
{
    EGLint ew = 0, eh = 0;
    if (s_surf == EGL_NO_SURFACE)
        return 0;
    if (!appletMainLoop()) {
        fprintf(stderr, "[GPUBE] the system asks the application to exit\n");
        fflush(stderr);
        exit(0);
    }
    if (appletGetFocusState() != AppletFocusState_InFocus)
        return 0;
    eglQuerySurface(s_dpy, s_surf, EGL_WIDTH, &ew);
    eglQuerySurface(s_dpy, s_surf, EGL_HEIGHT, &eh);
    /* switch-mesa answers 0x0: the NWindow knows its own size. */
    if (ew <= 0 || eh <= 0) {
        u32 nw = 0, nh = 0;
        if (R_SUCCEEDED(nwindowGetDimensions(nwindowGetDefault(), &nw, &nh)) && nw && nh) {
            ew = (EGLint)nw;
            eh = (EGLint)nh;
        } else {
            ew = 1280;
            eh = 720;
        }
    }
    *w = ew;
    *h = eh;
    return ew > 0 && eh > 0;
}

/* Held around each swap: eglSwapBuffers takes the EGL display's lock and the
 * NWindow's, which nf_gl_shutdown and libnx's exit (__nx_win_exit) need. */
static Mutex s_swap_gate;

void nf_gl_swap(void)
{
    static int shown;
    mutexLock(&s_swap_gate);
    eglSwapBuffers(s_dpy, s_surf);
    mutexUnlock(&s_swap_gate);
    /* The handoff's measure: system ticks run across both images. */
    if (!shown++)
        fprintf(stderr, "[HANDOFF] first frame at system tick %llu ms\n",
                (unsigned long long)(armTicksToNs(armGetSystemTick()) / 1000000ull));
}

int nf_gl_hold_swaps(void)
{
    for (int i = 0; i < 100; i++) {
        if (mutexTryLock(&s_swap_gate))
            return 1;
        svcSleepThread(10000000ull);
    }
    return 0;
}

/* Called with every other thread paused: the contexts current on the NV2A
 * and compile threads stay theirs, eglTerminate frees the rest. */
int nf_gl_shutdown(void)
{
    EGLBoolean mc, dc = EGL_TRUE, ds = EGL_TRUE, t;

    if (s_dpy == EGL_NO_DISPLAY)
        return 0;
    mc = eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (s_ctx != EGL_NO_CONTEXT)
        dc = eglDestroyContext(s_dpy, s_ctx);
    if (s_surf != EGL_NO_SURFACE)
        ds = eglDestroySurface(s_dpy, s_surf);
    t = eglTerminate(s_dpy);
    eglReleaseThread();
    fprintf(stderr, "[GPUBE] EGL torn down: make current none %d, destroy context %d, "
                    "destroy surface %d, terminate %d\n", mc, dc, ds, t);
    s_ctx = EGL_NO_CONTEXT;
    s_surf = EGL_NO_SURFACE;
    s_dpy = EGL_NO_DISPLAY;
    return t == EGL_TRUE;
}

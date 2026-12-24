/*
 * The GL context of the GL back end (nv2a_gl_backend.c) on Linux.
 *
 * EGL on Mesa's surfaceless platform: no display server and no drawable, the
 * GPU through /dev/dri or llvmpipe without one. As on macOS (gl_context_cgl.c)
 * the back end draws into framebuffer objects only and the SDL window, when
 * there is one, shows guest memory.
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdio.h>

#include "nightfire.h"

static EGLDisplay s_dpy = EGL_NO_DISPLAY;
static EGLContext s_ctx = EGL_NO_CONTEXT;

static int egl_fail(const char *what)
{
    fprintf(stderr, "[GPUBE] EGL: %s failed (0x%04X)\n", what, (unsigned)eglGetError());
    return 0;
}

/* A GL 4.1 core context sharing share's objects, current on this thread. */
static EGLContext context_new(EGLContext share)
{
    static const EGLint attr[] = {
        EGL_CONTEXT_MAJOR_VERSION, 4,
        EGL_CONTEXT_MINOR_VERSION, 1,
        EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE
    };
    EGLContext c;

    if (!eglBindAPI(EGL_OPENGL_API)) {
        egl_fail("eglBindAPI(EGL_OPENGL_API)");
        return EGL_NO_CONTEXT;
    }
    c = eglCreateContext(s_dpy, EGL_NO_CONFIG_KHR, share, attr);
    if (c == EGL_NO_CONTEXT) {
        egl_fail("eglCreateContext (GL 4.1 core)");
    } else if (!eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
        egl_fail("eglMakeCurrent");
        eglDestroyContext(s_dpy, c);
        c = EGL_NO_CONTEXT;
    }
    return c;
}

int nf_gl_init(void)
{
    if (s_ctx != EGL_NO_CONTEXT)
        return eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, s_ctx)
            || egl_fail("eglMakeCurrent");
    s_dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (s_dpy == EGL_NO_DISPLAY)
        return egl_fail("eglGetPlatformDisplay (surfaceless)");
    if (!eglInitialize(s_dpy, NULL, NULL))
        return egl_fail("eglInitialize");
    s_ctx = context_new(EGL_NO_CONTEXT);
    return s_ctx != EGL_NO_CONTEXT;
}

int nf_gl_worker(void)
{
    return s_ctx != EGL_NO_CONTEXT && context_new(s_ctx) != EGL_NO_CONTEXT;
}

void *nf_gl_proc(const char *name)
{
    return (void *)eglGetProcAddress(name);
}

/* Offscreen: the SDL window shows guest memory. */
int nf_gl_window(int *w, int *h)
{
    (void)w;
    (void)h;
    return 0;
}

void nf_gl_swap(void) {}

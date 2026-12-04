/*
 * The GL context of the GL back end (nv2a_gl_backend.c) on macOS.
 *
 * An offscreen CGL context: the back end draws into framebuffer objects only
 * and the window shows guest memory, so no drawable is needed. Unlike an SDL
 * window's context it needs neither the main thread nor its run loop, which a
 * headless run (RECOMP_HEADLESS=1) gives to the guest: it is created and made
 * current on the NV2A thread, the first time the back end draws. OpenGL.framework
 * exports the whole 4.1 core profile, so the back end links against it and
 * needs no loader: nf_gl_proc is left to the platforms that do.
 */
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <stdio.h>

#include "nightfire.h"

static CGLContextObj s_ctx, s_worker;

int nf_gl_init(void)
{
    if (!s_ctx) {
        CGLPixelFormatAttribute a[] = {
            kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
            kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, (CGLPixelFormatAttribute)0
        };
        CGLPixelFormatObj pf = NULL;
        GLint n = 0;
        CGLError e = CGLChoosePixelFormat(a, &pf, &n);

        if (e != kCGLNoError || !pf) {
            fprintf(stderr, "[GPUBE] no 4.1 core pixel format: %s\n", CGLErrorString(e));
            return 0;
        }
        e = CGLCreateContext(pf, NULL, &s_ctx);
        if (e == kCGLNoError)
            CGLCreateContext(pf, s_ctx, &s_worker);    /* nf_gl_worker's */
        CGLDestroyPixelFormat(pf);
        if (e != kCGLNoError) {
            fprintf(stderr, "[GPUBE] no GL context: %s\n", CGLErrorString(e));
            s_ctx = NULL;
            return 0;
        }
    }
    return CGLSetCurrentContext(s_ctx) == kCGLNoError;
}

int nf_gl_worker(void)
{
    return s_worker && CGLSetCurrentContext(s_worker) == kCGLNoError;
}

/* Offscreen: the SDL window shows guest memory. */
int nf_gl_window(int *w, int *h)
{
    (void)w;
    (void)h;
    return 0;
}

void nf_gl_swap(void) {}

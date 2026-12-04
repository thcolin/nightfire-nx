/* 007: Nightfire - what main.c, the manual overrides and the platform glue
 * share. */
#ifndef NIGHTFIRE_H
#define NIGHTFIRE_H

#include <stddef.h>

/* platform_*.c: the executable's folder (and on the Switch, the settings
 * file read into the environment), then starting the other image. */
void nf_platform_init(int argc, char **argv, char *exe_dir, size_t cap);
void nf_platform_exec(const char *prog);

/* The host GPU back end (nv2a_gl_backend.c); without one the executor
 * rasterises on the CPU. */
void nightfire_gpu_backend_register(void);

/* Its GL 4.1 core context, from the platform glue (gl_context_cgl.c on
 * macOS). Called on the NV2A thread, the first time the back end draws:
 * create a context or make it current on the calling thread, 0 on failure
 * (the CPU rasteriser then keeps drawing). nf_gl_proc returns an entry point
 * by name, core functions included (eglGetProcAddress); unused on macOS,
 * which links them. */
int nf_gl_init(void);
void *nf_gl_proc(const char *name);

int nf_enhanced(void);

#endif

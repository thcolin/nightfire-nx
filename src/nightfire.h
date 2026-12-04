/* 007: Nightfire - what main.c, the manual overrides and the platform glue
 * share. */
#ifndef NIGHTFIRE_H
#define NIGHTFIRE_H

#include <stddef.h>

/* platform_*.c: the executable's folder (and on the Switch, the settings
 * file read into the environment), then starting the other image. */
void nf_platform_init(int argc, char **argv, char *exe_dir, size_t cap);
void nf_platform_exec(const char *prog);

/* The host GPU back end; without one the executor rasterises on the CPU. */
void nightfire_gpu_backend_register(void);

int nf_enhanced(void);

#endif

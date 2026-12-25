/* 007: Nightfire - what main.c, the manual overrides and the platform glue
 * share. */
#ifndef NIGHTFIRE_H
#define NIGHTFIRE_H

#include <stddef.h>
#include <stdint.h>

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

/* The context's window, where the platform gives the back end one to show
 * its frames in (the Switch): its size in pixels, 1; else 0 and the back
 * end only draws into guest memory (macOS: the SDL window shows that).
 * nf_gl_swap shows what was drawn to it. */
int nf_gl_window(int *w, int *h);
void nf_gl_swap(void);

/* A second context sharing nf_gl_init's objects, current on the calling
 * thread (the back end's compile thread); 0 when the platform has none.
 * Called once, after nf_gl_init. */
int nf_gl_worker(void);

/* The Switch's in-process handoff: the context released and the display
 * terminated, so the next image starts on a closed GPU channel. 1 when
 * eglTerminate succeeded. */
int nf_gl_shutdown(void);
/* No swap in progress, and none after: 0 when one has not ended within 1 s.
 * Before the threads are paused for the in-process handoff. */
int nf_gl_hold_swaps(void);

/* A folder for files kept from run to run (the GL program cache):
 * cache/ beside the executable. */
const char *nf_cache_dir(void);

int nf_enhanced(void);

/* RECOMP_DISPLAY_ASPECT=16:9 (main.c), and whether the title draws for a
 * widescreen TV now (manual_*.c). */
int nf_wide(void);
int nf_title_wide(void);

/* record.c: NF_RECORD and NF_REPLAY. In the main game nf_replay_step opens each
 * logic step (-1: no replay, 1: the recorded step had no picture, 0: it had
 * one); nf_replay_present follows Present; nf_record_step runs the title's own
 * reading of the controllers. In the driving one nf_record_start comes before
 * the title's loop, nf_record_hook gives what replaces the function at va, if
 * anything does. nf_record_end comes before the other program takes over. */
int nf_replay_step(void);
void nf_replay_present(void);
void nf_record_step(int no_picture, void (*commands)(void));
void nf_record_start(void);
void (*nf_record_hook(uint32_t va))(void);
void nf_record_end(void);

#endif

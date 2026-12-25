/**
 * 007: Nightfire - recompiled game entry point, POSIX hosts (macOS, Switch).
 *
 * One source for both executables: nightfire (default.xbe) and, built with
 * NIGHTFIRE_DRIVING, nightfire_driving (Driving.xbe). Adapted from
 * stefredcore/Nightfire-Recomp's Windows main.c: same boot sequence, same
 * runtime defaults, without the PC launcher, mouse and keyboard settings.
 *
 * XBEs (European PAL disc, base 0x00010000):
 *   default.xbe  entry 0x000EB2AC
 *   Driving.xbe  entry 0x0010E777
 * The North-American disc's XBEs are the same bytes apart from the header's
 * signature and certificate, so every address here and in manual_*.c holds
 * for both.
 */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xbox/xboxrecomp.h>
#include "ohci.h"
#include "nightfire.h"

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern ptrdiff_t g_xbox_mem_offset;
typedef struct MCPXAPUState MCPXAPUState;
extern MCPXAPUState *g_apu_state;
extern MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);

extern void xbe_entry_point(void);
extern int recomp_dispatch_init(void);
extern int xbox_HostWindowMain(int (*guest_main)(void));
extern int xbox_PosixMmioFault(void *ucv, uintptr_t fault);
extern void xbox_path_init(const char *game_dir, const char *save_dir);
extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);
extern void xbox_Nv2aBindSoftwareMethodEvent(uint32_t method, uint32_t guest_va);

#ifdef NIGHTFIRE_DRIVING
#define NF_ENTRY_POINT  0x0010E777
#define NF_XBE_NAME     "Driving.xbe"
#else
#define NF_ENTRY_POINT  0x000EB2AC
#define NF_XBE_NAME     "default.xbe"
#endif

/* ── Game files ────────────────────────────────────────────── */

/* The extracted disc: RECOMP_GAME_DIR, else game/ in the working directory,
 * else game/ beside the executable. */
static char g_game_dir[1024];
static char g_exe_dir[1024] = ".";

static int nf_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int nf_dir_has_xbe(const char *dir)
{
    char path[1100];
    snprintf(path, sizeof path, "%s/" NF_XBE_NAME, dir);
    return nf_exists(path);
}

static int nf_find_game_dir(void)
{
    const char *env = getenv("RECOMP_GAME_DIR");

    if (env && *env) {
        snprintf(g_game_dir, sizeof g_game_dir, "%s", env);
        return nf_dir_has_xbe(g_game_dir);
    }
    snprintf(g_game_dir, sizeof g_game_dir, "game");
    if (nf_dir_has_xbe(g_game_dir))
        return 1;
    snprintf(g_game_dir, sizeof g_game_dir, "%s/game", g_exe_dir);
    return nf_dir_has_xbe(g_game_dir);
}

/* Which console the disc was made for, from its XBE certificate's game
 * region (cert +0xA0): 1 North America, 2 Japan, 4 rest of the world. An
 * unreadable header counts as the European disc. */
static int nf_disc_is_pal(void)
{
    char path[1100];
    unsigned char h[0x1000];
    uint32_t base, cert, region;
    size_t n = 0;
    FILE *f;

    snprintf(path, sizeof path, "%s/" NF_XBE_NAME, g_game_dir);
    if ((f = fopen(path, "rb")) != NULL) {
        n = fread(h, 1, sizeof h, f);
        fclose(f);
    }
    if (n < 0x120 || memcmp(h, "XBEH", 4) != 0)
        return 1;
    memcpy(&base, h + 0x104, 4);
    memcpy(&cert, h + 0x118, 4);
    if (cert < base || cert - base + 0xA4 > n)
        return 1;
    memcpy(&region, h + (cert - base) + 0xA0, 4);
    return (region & 4) || !(region & 3);
}

#ifdef NIGHTFIRE_DRIVING
/* Whether the EA BIGF archive <game>/<viv> holds a file whose name starts
 * with prefix (case ignored). Header: "BIGF", total size, then big-endian
 * entry count and header size; each entry a big-endian offset and size and
 * the NUL-terminated name. */
static int nf_viv_has(const char *viv, const char *prefix)
{
    char path[1100];
    unsigned char h[16], *dir;
    uint32_t count, hsize, i, o = 16;
    size_t plen = strlen(prefix);
    int found = 0;
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", g_game_dir, viv);
    if ((f = fopen(path, "rb")) == NULL)
        return 0;
    if (fread(h, 1, sizeof h, f) != sizeof h || memcmp(h, "BIGF", 4) != 0) {
        fclose(f);
        return 0;
    }
    count = (uint32_t)h[8] << 24 | h[9] << 16 | h[10] << 8 | h[11];
    hsize = (uint32_t)h[12] << 24 | h[13] << 16 | h[14] << 8 | h[15];
    if (hsize <= 16 || hsize > (1u << 20) || (dir = malloc(hsize + 1)) == NULL) {
        fclose(f);
        return 0;
    }
    rewind(f);
    if (fread(dir, 1, hsize, f) == hsize) {
        dir[hsize] = '\0';
        for (i = 0; i < count && o + 8 < hsize && !found; i++) {
            const char *name = (const char *)dir + o + 8;
            found = strncasecmp(name, prefix, plen) == 0;
            o += 8 + (uint32_t)strlen(name) + 1;
        }
    }
    free(dir);
    fclose(f);
    return found;
}
#endif

static int load_xbe(const char *path, void **out_data, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    void *data;

    if (!f) {
        fprintf(stderr, "Cannot open XBE: %s\n", path);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || (data = malloc((size_t)size)) == NULL) {
        fclose(f);
        return 0;
    }
    if (fread(data, 1, (size_t)size, f) != (size_t)size) {
        free(data);
        fclose(f);
        return 0;
    }
    fclose(f);
    *out_data = data;
    *out_size = (size_t)size;
    return 1;
}

/* ── D3D fence semaphore ───────────────────────────────────── */

/* Both XBEs link the XDK's D3D, which waits for GPU progress by spinning on
 * the word BACK_END_WRITE_SEMAPHORE_RELEASE (0x1D70) writes, and keeps the
 * pointer to it at device+0x34. A host thread waits for the device and hands
 * the word to the executor, in case a device is created again
 * (manual_main.c sub_00106220_enter registers the first one). */
#ifdef NIGHTFIRE_DRIVING
#define NF_D3D_DEVICE_VA  0x00175418u
#else
#define NF_D3D_DEVICE_VA  0x001117C0u
#endif
#define NF_D3D_SEM_PTR    0x34u
/* The device's pushbuffer-space event: D3D's fence wait patches NO_OPERATION
 * 5 into the pushbuffer and sleeps here; on the console only that interrupt
 * sets it. */
#define NF_D3D_SPACE_EVENT 0x2564u
#define NF_SOFTMETHOD_SPACE 5u

static void *d3d_semaphore_thread(void *unused)
{
    const uint8_t *mem = (const uint8_t *)g_xbox_mem_offset;
    uint32_t current = 0;
    (void)unused;

    for (;;) {
        uint32_t dev = *(volatile const uint32_t *)(mem + NF_D3D_DEVICE_VA);
        uint32_t sem = dev ? *(volatile const uint32_t *)
                                 (mem + dev + NF_D3D_SEM_PTR) : 0;
        if (sem && sem != current) {
            nv2a_pb_set_semaphore_target(sem);
            xbox_Nv2aBindSoftwareMethodEvent(NF_SOFTMETHOD_SPACE, dev + NF_D3D_SPACE_EVENT);
            fprintf(stderr, "[BOOT] D3D device 0x%08X: fence semaphore at 0x%08X\n",
                    dev, sem);
            current = sem;
        }
        usleep(current ? 50000 : 1000);
    }
    return NULL;
}

static void nf_thread(void *(*fn)(void *))
{
    pthread_t t;
    if (pthread_create(&t, NULL, fn, NULL) == 0)
        pthread_detach(t);
}

/* ── Faults ────────────────────────────────────────────────── */

#if !defined(__SWITCH__)
/* Trapped device pages (APU, AC'97, USB OHCI) fault here and are serviced;
 * anything else is reported with the guest registers and ends the run. */
static void nf_fault(int sig, siginfo_t *si, void *ucv)
{
    uintptr_t fault = (uintptr_t)si->si_addr;

    if ((sig == SIGBUS || sig == SIGSEGV) && xbox_PosixMmioFault(ucv, fault))
        return;
    fprintf(stderr, "[CRASH] signal %d at host 0x%llX (guest VA 0x%08X)\n", sig,
            (unsigned long long)fault, (uint32_t)(fault - (uintptr_t)g_xbox_mem_offset));
    fprintf(stderr, "  Xbox regs: eax=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X\n",
            g_eax, g_ecx, g_edx, g_esp);
    fprintf(stderr, "  Xbox regs: ebx=0x%08X esi=0x%08X edi=0x%08X\n",
            g_ebx, g_esi, g_edi);
    if (g_esp >= 0x00010000u && g_esp < 0x04000000u) {
        const uint8_t *mem = (const uint8_t *)g_xbox_mem_offset;
        int i, shown = 0;
        fprintf(stderr, "  guest stack:");
        for (i = 0; i < 512 && shown < 24; i++) {
            uint32_t v = *(const uint32_t *)(mem + g_esp + i * 4);
            if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(stderr, " %08X", v);
                shown++;
            }
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void nf_install_fault_handler(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = nf_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
}
#else
/* Horizon has no signals: the device registers are reached through the MMIO
 * accessors (tools/lift.sh), and platform_switch.c's CPU exception handler
 * reports crashes. */
static void nf_install_fault_handler(void) {}
#endif

static void *log_flush_thread(void *unused)
{
    (void)unused;
    for (;;) {
        usleep(250000);
        fflush(stderr);
    }
    return NULL;
}

/* ── Mode and settings ─────────────────────────────────────── */

/* NF_MODE=enhanced turns on what the console does not have (manual_*.c ask
 * nf_enhanced() first); the default plays the game as on the console. */
int nf_enhanced(void)
{
    static int s = -1;
    if (s < 0) {
        const char *m = getenv("NF_MODE");
        s = m && strcasecmp(m, "enhanced") == 0;
    }
    return s;
}

/* RECOMP_DISPLAY_ASPECT=16:9: the console says widescreen, the title draws for
 * it, and the GL back end shows its frames at that shape. In both modes. Not
 * where the SDL window shows them, at 4:3 only (fb_present_sdl.c): macOS, and
 * the CPU rasteriser. */
int nf_wide(void)
{
    static int s = -1;
    if (s < 0) {
        const char *a = getenv("RECOMP_DISPLAY_ASPECT"), *gb = getenv("RECOMP_GPU_BACKEND");
        s = a && strcmp(a, "16:9") == 0 && !(gb && *gb == '0');
#ifdef __APPLE__
        s = 0;
#endif
    }
    return s;
}

static void nf_default(const char *name, const char *value)
{
    setenv(name, value, 0);
}

/* Runtime defaults, as stefredcore's launcher sets them (values already in
 * the environment win, so a test run can change one at a time). */
static void nf_setup(void)
{
    /* The console the disc expects: on a PAL one the main game takes
     * eurocom/25_fps and the driving image pal/<lang>, vblanks at 50 Hz. */
    nf_default("RECOMP_CONSOLE_REGION", nf_disc_is_pal() ? "pal" : "ntsc");
    /* French, the dashboard language the game starts in (XC_LANGUAGE). */
    nf_default("RECOMP_LANGUAGE", "4");
    if (nf_wide())
        nf_default("RECOMP_VIDEO_FLAGS", "0x10000");    /* XC_VIDEO: widescreen */
    nf_default("RECOMP_AC97_READY", "1");
    nf_default("RECOMP_WATCHDOG_SECS", "60");
    nf_default("RECOMP_PB_EXEC", "1");
    nf_default("RECOMP_TITLE_KEVENTS", "1");
    nf_default("RECOMP_PB_REPORT_MS", "10000");
#ifdef __SWITCH__
    /* The GL back end shows its frames itself, on the default NWindow
     * (gl_context_egl.c): no SDL window beside it, unless the CPU
     * rasteriser draws. */
    {
        const char *gb = getenv("RECOMP_GPU_BACKEND");
        nf_default("RECOMP_FB_WINDOW", gb && *gb == '0' ? "1" : "0");
    }
#else
    nf_default("RECOMP_FB_WINDOW", "1");
#endif
    nf_default("RECOMP_D3D_PRESENT", "1");
    nf_default("RECOMP_USB", "1");
    nf_default("RECOMP_USB_PADS", "4");
    nf_default("RECOMP_AUDIO_BUF_SAMPLES", "2048");
    nf_default("RECOMP_AUDIO_BUF_COUNT", "8");
    nf_default("RECOMP_MISSING_FILES", "1");
    /* As on the console's one core: DPCs never run beside code that raised
     * the IRQL (the DirectSound DPC and the game thread otherwise walked the
     * same voice lists at once). */
    nf_default("RECOMP_DISPATCH_GATE", "1");
    nf_default("RECOMP_DPC_ON_RAISE", "0");
    /* The console's pace: vblanks on the display clock, each flip held until
     * its vblank. */
    nf_default("RECOMP_VBLANK", "paced");
    nf_default("RECOMP_FLIP_PACING", "1");
    /* The pushbuffer read as the DMA engine reads it (JUMP, CALL, RETURN). */
    nf_default("RECOMP_PB_WALK", "dma");
#ifdef NIGHTFIRE_DRIVING
    /* A driving mission streams the track: freed contiguous memory must be
     * reused or the 64 MB window runs out after a minute and a half. */
    nf_default("RECOMP_HEAP_RECLAIM", "1");
#endif
}

/* ── Handoff between the two images ────────────────────────── */

/* XLaunchNewImage from either image lands here (kernel_bridge.c): the page
 * goes to a file beside the saves, the other program starts in place of this
 * one and rebuilds the page from it (kernel_bridge.c, RECOMP_LAUNCH_*). */
void xbox_relaunch(const char *xbe, const char *path, const uint8_t *page, size_t len)
{
    char file[1100], prog[1100];
    const char *target;
    FILE *f;

    if (strcasecmp(xbe, "driving.xbe") == 0)
        target = "nightfire_driving";
    else if (strcasecmp(xbe, "default.xbe") == 0)
        target = "nightfire";
    else
        return;

    snprintf(file, sizeof file, "%s/nightfire_launch_data.bin",
             getenv("RECOMP_SAVE_DIR") ? getenv("RECOMP_SAVE_DIR") : g_exe_dir);
    if ((f = fopen(file, "wb")) != NULL) {
        fwrite(page, 1, len, f);
        fclose(f);
        setenv("RECOMP_LAUNCH_DATA_FILE", file, 1);
    }
    setenv("RECOMP_LAUNCH_PATH", path, 1);
    setenv("RECOMP_LAUNCH_TITLEID", "0x45410026", 1);
    setenv("RECOMP_CMDLINE", "Default", 1);
    /* The driving image's own defaults do not travel back. */
    if (strcmp(target, "nightfire") == 0)
        unsetenv("RECOMP_HEAP_RECLAIM");

    snprintf(prog, sizeof prog, "%s/%s", g_exe_dir, target);
#ifndef NIGHTFIRE_DRIVING
    nf_record_flush();
#endif
    fprintf(stderr, "[HANDOFF] %s -> %s\n", xbe, prog);
    fflush(stderr);
    nf_platform_exec(prog);
    fprintf(stderr, "[HANDOFF] could not start %s: %s\n", prog, strerror(errno));
}

/* ── Boot ──────────────────────────────────────────────────── */

static int guest_main(void)
{
    void *xbe_data = NULL;
    size_t xbe_size = 0;
    char xbe_path[1100];

    printf("=== 007: Nightfire - Static Recompilation ===\n");
    snprintf(xbe_path, sizeof xbe_path, "%s/" NF_XBE_NAME, g_game_dir);
    fprintf(stderr, "[BOOT] game files: %s\n", g_game_dir);
    if (!load_xbe(xbe_path, &xbe_data, &xbe_size))
        return 1;

    if (!xbox_MemoryLayoutInit(xbe_data, xbe_size)) {
        fprintf(stderr, "Failed to initialize Xbox memory layout.\n");
        free(xbe_data);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    fprintf(stderr, "[BOOT] Xbox memory offset 0x%llX\n",
            (unsigned long long)g_xbox_mem_offset);

    xbox_OhciInit();

    /* The emulated APU, gated on the variable that unmaps its registers. */
    if (getenv("RECOMP_AC97_READY")) {
        g_apu_state = mcpx_apu_init_standalone((uint8_t *)xbox_GetMemoryBase());
        fprintf(stderr, "[BOOT] emulated APU %s\n",
                g_apu_state ? "up" : "FAILED to initialise");
    }

    xbox_kernel_init();
    xbox_path_init(g_game_dir, NULL);
    xbox_kernel_bridge_init();
    g_esp = XBOX_STACK_TOP;

    if (!recomp_dispatch_init())
        fprintf(stderr, "[BOOT] flat dispatch unavailable\n");
    xbox_WatchdogStart();

    /* The host GPU, unless RECOMP_GPU_BACKEND=0 asks for the CPU rasteriser. */
    {
        const char *gb = getenv("RECOMP_GPU_BACKEND");
        if (!gb || !*gb || *gb != '0')
            nightfire_gpu_backend_register();
    }

    nf_thread(d3d_semaphore_thread);

#ifdef NIGHTFIRE_DRIVING
    /* Driving plays its own mission movies (<region>/eng/*.mad, gated by the
     * byte at 0x1B7057). With RECOMP_CONSOLE_REGION=pal the image asks for
     * pal/eng, which the European disc carries inside driving/misc.viv; an
     * NTSC console needs ntsc/eng, or the mission waits on its loading screen
     * for good. Off when the files are not there. */
    {
        const char *r = getenv("RECOMP_CONSOLE_REGION");
        if (!(r && (r[0] | 0x20) == 'p')) {
            char ntsc[1100];
            snprintf(ntsc, sizeof ntsc, "%s/NTSC", g_game_dir);
            if (!nf_exists(ntsc) && !nf_viv_has("driving/misc.viv", "ntsc\\eng\\")) {
                *((uint8_t *)g_xbox_mem_offset + 0x1B7057) = 0;
                fprintf(stderr, "[BOOT] no %s: driving movies off\n", ntsc);
            }
        }
    }
#endif

    fprintf(stderr, "[BOOT] entry point 0x%08X\n", NF_ENTRY_POINT);
    fflush(stderr);
    xbe_entry_point();

    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    free(xbe_data);
    return 0;
}

int main(int argc, char **argv)
{
    nf_platform_init(argc, argv, g_exe_dir, sizeof g_exe_dir);

    if (!nf_find_game_dir()) {
        fprintf(stderr, "Game files not found (" NF_XBE_NAME "): put the extracted "
                        "disc in game/ or set RECOMP_GAME_DIR.\n");
        return 1;
    }
    nf_setup();

    /* stderr, the log, buffered and written out four times a second: one
     * write per line under the shared stream lock made hitches. */
    if (!getenv("RECOMP_STDERR_UNBUFFERED")) {
        static char errbuf[1 << 20];
        setvbuf(stderr, errbuf, _IOFBF, sizeof errbuf);
        nf_thread(log_flush_thread);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    nf_install_fault_handler();

    return xbox_HostWindowMain(guest_main);
}

/*
 * Nintendo Switch glue (libnx homebrew, hbloader): the program's folder, the
 * settings file, the log, clocks, crashes, and starting the other image.
 * Adapted from flatout2-sw's src/switch_nx.c.
 *
 *   folder    the NRO's own (argv[0]), sdmc:/switch/nightfire by default
 *   settings  nightfire_env.txt there, KEY=VALUE per line, '#' comments --
 *             a console has no environment
 *   log       nightfire_log.txt there: stdout and stderr go to memory and a
 *             thread writes them to the card twice a second (an SD write per
 *             flush made boot half a minute long in the NFSU2 port); an
 *             nxlink host gets them instead when the NRO was sent with
 *             `nxlink -s`
 *   handoff   XLaunchNewImage (main.c xbox_relaunch) asks hbloader to load
 *             the other NRO next and leaves; the variables that carry the
 *             launch travel in nightfire_handoff.txt (see nf_platform_exec)
 *
 * Kept apart from main.c: <switch.h> and the runtime's Win32 vocabulary
 * define some of the same names.
 */
#include <switch.h>
#include <SDL.h>

#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "nightfire.h"

#define NF_DIR_DEFAULT "sdmc:/switch/nightfire"

extern ptrdiff_t g_xbox_mem_offset;
extern __thread uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
/* win32_compat.c: every guest memory view unmapped, heap pages handed back. */
void xbox_nx_release_memory(void);

static char s_dir[256] = NF_DIR_DEFAULT;
static u64 s_t0;

/* ── The log ───────────────────────────────────────────────────── */

#define LOG_CAP (512u * 1024u)

static Mutex  s_log_lock;
static char  *s_log_buf;
static size_t s_log_len;
static int    s_log_fd = -1;          /* >= 0 once the file exists */
static int    s_log_bol = 1;
static char   s_log_path[300];

/* Opened and closed at every write: Horizon refuses to read a file another
 * process holds open, and the log is read over FTP while the game runs. */
static void log_write_all(const char *p, size_t n)
{
    int fd = open(s_log_path, O_WRONLY | O_APPEND);
    size_t off = 0;
    if (fd < 0)
        return;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
    close(fd);
}

static void log_drain_locked(void)
{
    if (s_log_len)
        log_write_all(s_log_buf, s_log_len);
    s_log_len = 0;
}

static void log_put_locked(const char *p, size_t n)
{
    if (s_log_len + n > LOG_CAP)
        log_drain_locked();
    if (n > LOG_CAP) {
        log_write_all(p, n);
        return;
    }
    memcpy(s_log_buf + s_log_len, p, n);
    s_log_len += n;
}

static ssize_t log_write_r(struct _reent *r, void *fd, const char *ptr, size_t len)
{
    size_t i = 0;
    (void)r; (void)fd;
    mutexLock(&s_log_lock);
    while (i < len) {
        const char *nl;
        size_t n;
        if (s_log_bol) {
            /* Integer formatting only: this runs inside the fprintf that
             * wrote the line, and a nested %f shares newlib's per-thread
             * dtoa buffer with it (flatout2-sw). */
            char ts[24];
            u64 ms = armTicksToNs(armGetSystemTick() - s_t0) / 1000000ull;
            int k = snprintf(ts, sizeof ts, "[%4llu.%03llu] ",
                             (unsigned long long)(ms / 1000),
                             (unsigned long long)(ms % 1000));
            if (k > 0)
                log_put_locked(ts, (size_t)k);
            s_log_bol = 0;
        }
        nl = memchr(ptr + i, '\n', len - i);
        n = nl ? (size_t)(nl - (ptr + i)) + 1 : len - i;
        log_put_locked(ptr + i, n);
        i += n;
        if (nl)
            s_log_bol = 1;
    }
    mutexUnlock(&s_log_lock);
    return (ssize_t)len;
}

static int log_open_r(struct _reent *r, void *fs, const char *path, int flags, int mode)
{
    (void)r; (void)fs; (void)path; (void)flags; (void)mode;
    return 0;
}

static int log_close_r(struct _reent *r, void *fd)
{
    (void)r; (void)fd;
    return 0;
}

static int log_fstat_r(struct _reent *r, void *fd, struct stat *st)
{
    (void)r; (void)fd;
    memset(st, 0, sizeof *st);
    st->st_mode = S_IFCHR;
    return 0;
}

static const devoptab_t s_log_dev = {
    .name       = "log",
    .structSize = sizeof(int),
    .open_r     = log_open_r,
    .close_r    = log_close_r,
    .write_r    = log_write_r,
    .fstat_r    = log_fstat_r,
};

/* locked_ok = 0 on the crash and exit paths: a stopped thread may hold the
 * lock, and the buffer is written out anyway. */
static void log_flush(int locked_ok)
{
    if (locked_ok) {
        fflush(stdout);
        fflush(stderr);
    }
    if (s_log_fd < 0)
        return;
    if (locked_ok) {
        mutexLock(&s_log_lock);
        log_drain_locked();
        mutexUnlock(&s_log_lock);
    } else {
        int got = mutexTryLock(&s_log_lock);
        log_drain_locked();
        if (got)
            mutexUnlock(&s_log_lock);
    }
}

static void thread_report(void);

static Thread s_log_thread;
static int s_log_thread_up;
static volatile int s_log_stop;

static void log_flusher(void *arg)
{
    unsigned n = 0;
    (void)arg;
    while (!s_log_stop) {
        svcSleepThread(500000000ull);
        if (++n % 20 == 0)
            thread_report();
        log_flush(1);
    }
}

/* append: started by the other image, whose log this continues. */
static int log_open(int append)
{
    char path[300];

    snprintf(path, sizeof path, "%s/nightfire_log.txt", s_dir);
    s_log_buf = (char *)malloc(LOG_CAP);
    snprintf(s_log_path, sizeof s_log_path, "%s", path);
    s_log_fd = open(path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0644);
    if (s_log_fd >= 0)
        close(s_log_fd);
    if (!s_log_buf || s_log_fd < 0 || AddDevice(&s_log_dev) < 0)
        return 0;
    if (!freopen("log:", "w", stdout))
        return 0;
    dup2(fileno(stdout), fileno(stderr));
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    /* A libnx thread, not a pthread: it is not stopped with the others on
     * the way out (nx_exit), and it is what keeps the tail of a hang that is
     * closed from HOME, which flushes nothing. */
    if (R_SUCCEEDED(threadCreate(&s_log_thread, log_flusher, NULL, NULL, 0x4000, 0x2C, -2))
            && R_SUCCEEDED(threadStart(&s_log_thread)))
        s_log_thread_up = 1;
    return 1;
}

/* ── Settings ──────────────────────────────────────────────────── */

/* KEY=VALUE lines into the environment. Returns 0 when there is no file. */
static int load_env_file(const char *name)
{
    char path[300], line[1024];
    FILE *f;

    snprintf(path, sizeof path, "%s/%s", s_dir, name);
    if (!(f = fopen(path, "r")))
        return 0;
    while (fgets(line, sizeof line, f)) {
        char *eq, *end = line + strlen(line);
        while (end > line && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
            *--end = 0;
        if (!line[0] || line[0] == '#' || !(eq = strchr(line, '=')) || eq == line)
            continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        printf("[switch] %s: %s=%s\n", name, line, eq + 1);
    }
    fclose(f);
    return 1;
}

/* ── Clocks ────────────────────────────────────────────────────────
 *
 * NF_CPU_MHZ / NF_GPU_MHZ / NF_MEM_MHZ in nightfire_env.txt: run the CPU,
 * GPU and memory at that clock (the closest the hardware lists, never above
 * the request; capped at 1785 / 921.6 / 1600 MHz). Unset = the system's.
 * Through clkrst (8.0.0+) or pcv; the old rates come back on exit. The
 * system resets clocks on dock/undock, after sleep and back from HOME, so a
 * thread applies them again every second while the game has focus, and
 * every 250 ms for 5 s after a focus, dock or performance-mode change.
 * NF_DOCK_BOOST=1 with those unset: 1785 / 768 / 1600 MHz while docked only.
 * A clock manager (sys-clk, Horizon OC) wins unless NF_CLOCK_FORCE=1; a rate
 * already at or above the request is left alone; a module put back more than
 * 5 times in 30 s without an applet event is given up to whoever does it. */
static struct {
    const char *env, *name;
    PcvModule mod;
    PcvModuleId id;
    u32 cap_hz, want_hz, old_hz, set_hz;
    int open, fights;
    u64 fight_t0;
    ClkrstSession s;
} s_clk[3] = {
    { "NF_CPU_MHZ", "CPU",    PcvModule_CpuBus, PcvModuleId_CpuBus, 1785000000u },
    { "NF_GPU_MHZ", "GPU",    PcvModule_GPU,    PcvModuleId_GPU,    921600000u },
    { "NF_MEM_MHZ", "memory", PcvModule_EMC,    PcvModuleId_EMC,    1600000000u },
};
static int s_clk_rst = -1;                 /* 1 clkrst, 0 pcv, -1 not up */
static int s_dock_only;
static volatile int s_clk_stop;
static Thread s_clk_thread;
static int s_clk_thread_up;
static UEvent s_clk_wake;
static AppletHookCookie s_clk_hook;

static Result clk_get(int i, u32 *hz)
{
    return s_clk_rst ? clkrstGetClockRate(&s_clk[i].s, hz) : pcvGetClockRate(s_clk[i].mod, hz);
}

static Result clk_set(int i, u32 hz)
{
    return s_clk_rst ? clkrstSetClockRate(&s_clk[i].s, hz) : pcvSetClockRate(s_clk[i].mod, hz);
}

/* The highest listed rate not above want (want itself without a list). */
static u32 clk_pick(int i, u32 want)
{
    u32 rates[64], best = 0;
    s32 n = 0;
    PcvClockRatesListType type;
    Result rc = s_clk_rst
        ? clkrstGetPossibleClockRates(&s_clk[i].s, rates, 64, &type, &n)
        : pcvGetPossibleClockRates(s_clk[i].mod, rates, 64, &type, &n);
    if (R_FAILED(rc) || n <= 0 || type != PcvClockRatesListType_Discrete)
        return want;
    for (s32 k = 0; k < n; k++)
        if (rates[k] <= want && rates[k] > best)
            best = rates[k];
    return best ? best : want;
}

/* Is another process serving this name? (sys-clk's own check.) */
static int clk_service_running(const char *name)
{
    Handle h;
    Result rc = smRegisterService(&h, smEncodeName(name), false, 1);
    if (R_SUCCEEDED(rc)) {
        smUnregisterService(smEncodeName(name));
        svcCloseHandle(h);
        return 0;
    }
    return rc == MAKERESULT(21, 4);       /* sm: AlreadyRegistered */
}

static int is_docked(void)
{
    return appletGetOperationMode() == AppletOperationMode_Console;
}

static void clk_restore(void)
{
    int i;
    if (s_clk_rst < 0)
        return;
    s_clk_stop = 1;
    appletUnhook(&s_clk_hook);
    ueventSignal(&s_clk_wake);
    if (s_clk_thread_up) {
        threadWaitForExit(&s_clk_thread);
        threadClose(&s_clk_thread);
        s_clk_thread_up = 0;
    }
    for (i = 0; i < 3; i++)
        if (s_clk[i].set_hz && s_clk[i].old_hz)
            clk_set(i, s_clk[i].old_hz);
    for (i = 0; i < 3; i++)
        if (s_clk[i].open)
            clkrstCloseSession(&s_clk[i].s);
    if (s_clk_rst)
        clkrstExit();
    else
        pcvExit();
    s_clk_rst = -1;
}

/* Runs on the thread that pumps applet messages (SDL's event loop). */
static void clk_hook(AppletHookType hook, void *param)
{
    (void)param;
    if (hook == AppletHookType_OnFocusState || hook == AppletHookType_OnOperationMode
        || hook == AppletHookType_OnPerformanceMode || hook == AppletHookType_OnResume)
        ueventSignal(&s_clk_wake);
}

static void clk_keeper(void *arg)
{
    unsigned logged = 0, fast = 0;
    u64 freq = armGetSystemTickFreq();
    (void)arg;
    while (!s_clk_stop) {
        if (R_SUCCEEDED(waitSingle(waiterForUEvent(&s_clk_wake),
                                   fast ? 250000000ull : 1000000000ull)))
            fast = 20;
        else if (fast)
            fast--;
        if (s_clk_stop || appletGetFocusState() != AppletFocusState_InFocus)
            continue;
        if (s_dock_only && !is_docked())
            continue;
        for (int i = 0; i < 3; i++) {
            u32 hz = 0;
            u64 now;
            if (!s_clk[i].set_hz || R_FAILED(clk_get(i, &hz)) || hz == s_clk[i].set_hz)
                continue;
            if (hz > s_clk[i].set_hz) {
                printf("[clock] %s raised to %u MHz by someone else: left to them\n",
                       s_clk[i].name, hz / 1000000u);
                s_clk[i].set_hz = 0;
                continue;
            }
            now = armGetSystemTick();
            if (!fast) {
                if (!s_clk[i].fights || now - s_clk[i].fight_t0 > 30 * freq) {
                    s_clk[i].fights = 0;
                    s_clk[i].fight_t0 = now;
                }
                if (++s_clk[i].fights > 5) {
                    printf("[clock] %s keeps going back to %u MHz: another clock tool "
                           "has it\n", s_clk[i].name, hz / 1000000u);
                    s_clk[i].set_hz = 0;
                    continue;
                }
            }
            clk_set(i, s_clk[i].set_hz);
            if (logged++ < 8)
                printf("[clock] %s was reset to %u MHz, back to %u MHz\n", s_clk[i].name,
                       hz / 1000000u, s_clk[i].set_hz / 1000000u);
        }
    }
}

static void clk_apply(void)
{
    static const double boost_mhz[3] = { 1785, 768, 1600 };
    const char *db = getenv("NF_DOCK_BOOST");
    int i, any = 0;

    for (i = 0; i < 3; i++) {
        const char *e = getenv(s_clk[i].env);
        double mhz = e ? atof(e) : 0;
        s_clk[i].want_hz = mhz > 0 ? (u32)(mhz * 1e6 + 0.5) : 0;
        if (s_clk[i].want_hz > s_clk[i].cap_hz)
            s_clk[i].want_hz = s_clk[i].cap_hz;
        any |= s_clk[i].want_hz != 0;
    }
    if (!any && db && *db == '1') {
        for (i = 0; i < 3; i++)
            s_clk[i].want_hz = (u32)(boost_mhz[i] * 1e6);
        s_dock_only = any = 1;
    }
    if (any) {
        const char *f = getenv("NF_CLOCK_FORCE");
        const char *tool = clk_service_running("hoc:clk") ? "Horizon OC"
                         : clk_service_running("sys:clk") ? "sys-clk" : NULL;
        if (tool && !(f && *f == '1')) {
            printf("[clock] %s is running: NF_*_MHZ / NF_DOCK_BOOST ignored "
                   "(NF_CLOCK_FORCE=1 overrides)\n", tool);
            any = 0;
        }
    }
    if (any) {
        if (hosversionAtLeast(8, 0, 0) && R_SUCCEEDED(clkrstInitialize()))
            s_clk_rst = 1;
        else if (R_SUCCEEDED(pcvInitialize()))
            s_clk_rst = 0;
        else {
            printf("[clock] neither clkrst nor pcv is available: clocks unchanged\n");
            any = 0;
        }
    }
    if (!any)
        return;
    for (i = 0; i < 3; i++) {
        u32 hz, now = 0;
        Result rc;
        if (!s_clk[i].want_hz)
            continue;
        if (s_clk_rst) {
            if (R_FAILED(rc = clkrstOpenSession(&s_clk[i].s, s_clk[i].id, 3))) {
                printf("[clock] %s: no clkrst session (0x%X)\n", s_clk[i].name, rc);
                continue;
            }
            s_clk[i].open = 1;
        }
        clk_get(i, &s_clk[i].old_hz);
        hz = clk_pick(i, s_clk[i].want_hz);
        if (s_dock_only && !is_docked()) {
            s_clk[i].set_hz = hz;           /* the keeper sets it once docked */
            continue;
        }
        if (s_clk[i].old_hz >= hz) {
            printf("[clock] %s already at %u MHz (asked %u): left alone\n", s_clk[i].name,
                   s_clk[i].old_hz / 1000000u, s_clk[i].want_hz / 1000000u);
            continue;
        }
        rc = clk_set(i, hz);
        clk_get(i, &now);
        if (R_SUCCEEDED(rc))
            s_clk[i].set_hz = now ? now : hz;
        printf("[clock] %s %u -> %u MHz (asked %u)%s\n", s_clk[i].name,
               s_clk[i].old_hz / 1000000u, now / 1000000u, s_clk[i].want_hz / 1000000u,
               R_FAILED(rc) ? " -- refused" : "");
    }
    ueventCreate(&s_clk_wake, true);
    appletHook(&s_clk_hook, clk_hook, NULL);
    /* Above the guest threads (0x3B): at 0x3F they starved it (flatout2-sw). */
    if (R_SUCCEEDED(threadCreate(&s_clk_thread, clk_keeper, NULL, NULL, 0x4000, 0x2C, -2))
        && R_SUCCEEDED(threadStart(&s_clk_thread)))
        s_clk_thread_up = 1;
}

/* The overlay menu's CLOCKS row (xboxrecomp video/overlay.c): the rates the
 * port set, or the system's; switching it raises them to 1785 / 768 / 1600
 * MHz over any clock tool, or gives the old ones back. */
static void clk_row_get(char *val, size_t n)
{
    u32 cpu = 0, gpu = 0;
    if (s_clk_rst < 0) {
        snprintf(val, n, "SYSTEM");
        return;
    }
    if (s_clk[0].open || !s_clk_rst)
        clk_get(0, &cpu);
    if (s_clk[1].open || !s_clk_rst)
        clk_get(1, &gpu);
    snprintf(val, n, "CPU %u GPU %u", cpu / 1000000u, gpu / 1000000u);
}

static void clk_row_set(int dir)
{
    (void)dir;
    if (s_clk_rst >= 0) {
        clk_restore();
        return;
    }
    setenv("NF_CPU_MHZ", "1785", 1);
    setenv("NF_GPU_MHZ", "768", 1);
    setenv("NF_MEM_MHZ", "1600", 1);
    setenv("NF_CLOCK_FORCE", "1", 1);
    s_clk_stop = 0;
    for (int i = 0; i < 3; i++)
        s_clk[i].open = 0, s_clk[i].set_hz = 0, s_clk[i].fights = 0;
    clk_apply();
}

/* ── Threads, and leaving ──────────────────────────────────────────
 *
 * hbloader runs the next NRO in this same process once main() returns, and
 * unmaps this one first. Horizon cannot end another thread, so every thread
 * still running would execute unmapped code; they are paused instead
 * (svcSetThreadActivity), which needs their handles: every pthread goes
 * through __wrap_pthread_create (CMake --wrap), SDL's own threads included. The guest memory, code memory over heap
 * blocks, is unmapped so the next image's heap gets those pages back. The
 * exit itself has to happen on the main thread: the next NRO takes the
 * thread it is entered on for its main thread, with the main thread's
 * handle, and libnx mutexes name their owner by that handle. */
#define NX_MAX_THREADS 512
static Handle s_threads[NX_MAX_THREADS];
/* What each slot is named by in [perf] and [prof] lines: the function it
 * runs (nf_nx_thread_entry renames a guest worker after its lifted
 * routine), 0 for the main thread. */
static uintptr_t s_entry[NX_MAX_THREADS];
static volatile int s_next_load;
/* SDL's audio device thread, the one that asks for TIME_CRITICAL below: it
 * keeps running while the others are paused, so that SDL can close it. */
static Handle s_audio_thread;
static Thread s_prof_thread;            /* RECOMP_NX_PROFILE, below */
static int s_prof_up;

static void reg_add(Handle h, uintptr_t entry)
{
    for (int i = 0; i < NX_MAX_THREADS; i++) {
        Handle z = 0;
        if (__atomic_compare_exchange_n(&s_threads[i], &z, h, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            s_entry[i] = entry;
            return;
        }
    }
}

/* kernel_bridge.c, on a guest worker's start: every one runs the same
 * trampoline, so the slot takes the lifted routine's name instead. */
void nf_nx_thread_entry(void *entry)
{
    Handle h = threadGetCurHandle();
    for (int i = 0; i < NX_MAX_THREADS; i++)
        if (s_threads[i] == h) {
            s_entry[i] = (uintptr_t)entry;
            return;
        }
}

static void reg_del(Handle h)
{
    for (int i = 0; i < NX_MAX_THREADS; i++) {
        Handle x = h;
        if (__atomic_compare_exchange_n(&s_threads[i], &x, 0, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return;
    }
}

/* libnx starts every pthread at priority 59 with the process's core mask
 * but on core 0, where they would all stay: Horizon does not migrate them.
 * Each new thread gets the next of cores 0-2 as its preferred core. Never
 * core 3: Eden reports mask 0xF, and priority 59 does not time-slice there
 * (nfsu2-sw: busy threads on it starved each other). */
static void nx_spread(void)
{
    static int next = 1;                 /* core 0 has the main thread */
    u64 mask = 0;
    int k, core;

    if (R_FAILED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)))
        return;
    mask &= 0x7u;
    if (!mask || !(mask & (mask - 1)))
        return;                          /* one core: nothing to spread */
    k = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
    if (k == 1)
        fprintf(stderr, "[switch] threads spread over core mask 0x%llX\n",
                (unsigned long long)mask);
    k %= __builtin_popcountll(mask);
    for (core = 0; core < 3; core++)
        if (((mask >> core) & 1u) && k-- == 0)
            break;
    svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, (u32)mask);
}

struct nx_start { void *(*fn)(void *); void *arg; };

static void *nx_thread_start(void *p)
{
    struct nx_start s = *(struct nx_start *)p;
    Handle h = threadGetCurHandle();
    void *r;

    free(p);
    reg_add(h, (uintptr_t)s.fn);
    nx_spread();
    r = s.fn(s.arg);
    reg_del(h);
    return r;
}

int __real_pthread_create(pthread_t *t, const pthread_attr_t *a,
                          void *(*fn)(void *), void *arg);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a,
                          void *(*fn)(void *), void *arg)
{
    struct nx_start *s = (struct nx_start *)malloc(sizeof *s);
    int rc;

    if (!s)
        return EAGAIN;
    s->fn = fn;
    s->arg = arg;
    rc = __real_pthread_create(t, a, nx_thread_start, s);
    if (rc)
        free(s);
    return rc;
}

/* SDL's audio thread asks for SDL_THREAD_PRIORITY_TIME_CRITICAL, which SDL's
 * Switch port maps to 59, the time-sliced priority: it waited behind busy
 * guest threads in 10 ms slices and the output had gaps (flatout2-sw). It
 * gets 0x2B instead; RECOMP_NX_AUDIO_PRIO=0 leaves it at 59. */
int __real_SDL_SYS_SetThreadPriority(int prio);
int __wrap_SDL_SYS_SetThreadPriority(int prio)
{
    const char *e = getenv("RECOMP_NX_AUDIO_PRIO");
    if (prio == 3)
        s_audio_thread = threadGetCurHandle();
    if (prio == 3 /* SDL_THREAD_PRIORITY_TIME_CRITICAL */ && !(e && *e == '0')
            && R_SUCCEEDED(svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2B)))
        return 0;
    return __real_SDL_SYS_SetThreadPriority(prio);
}

/* The loader's main thread runs at 0x2C, which is not time-sliced: while the
 * title polls the GPU, no thread of that priority or below gets core 0. 0x3B
 * is what every pthread has; RECOMP_NX_MAIN_PRIO=0 leaves the loader's. */
static s32 s_loader_prio = -1;          /* >= 0 once changed, for nx_exit */

static void main_prio_apply(void)
{
    const char *e = getenv("RECOMP_NX_MAIN_PRIO");
    s32 old = -1, prio = -1;
    Result rc = svcGetThreadPriority(&old, CUR_THREAD_HANDLE);

    if (R_SUCCEEDED(rc) && !(e && *e == '0')
            && R_SUCCEEDED(rc = svcSetThreadPriority(CUR_THREAD_HANDLE, 0x3B)))
        s_loader_prio = old;
    if (R_FAILED(rc))
        fprintf(stderr, "[switch] main thread priority not changed (0x%X)\n", rc);
    if (R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE)))
        fprintf(stderr, "[switch] main thread: priority 0x%X (loader's 0x%X), core %u\n",
                (unsigned)prio, (unsigned)old, (unsigned)svcGetCurrentProcessorNumber());
}

static u64 tick_ms(void)
{
    return armTicksToNs(armGetSystemTick()) / 1000000ull;
}

/* Every registered thread but this one and `keep`; the profiler first, which
 * would let a thread it sampled run again. */
static int pause_threads(Handle keep)
{
    Handle self = threadGetCurHandle();
    int paused = 0;

    if (s_prof_up)
        svcSetThreadActivity(s_prof_thread.handle, ThreadActivity_Paused);
    for (int i = 0; i < NX_MAX_THREADS; i++) {
        Handle h = s_threads[i];
        if (h && h != self && h != keep
                && R_SUCCEEDED(svcSetThreadActivity(h, ThreadActivity_Paused)))
            paused++;
    }
    return paused;
}

void xa2_shutdown(void);  /* xboxrecomp apu/apu_sdl2.c */

static void teardown_body(void *arg)
{
    (void)arg;
    if (s_audio_thread) {
        xa2_shutdown();
        fprintf(stderr, "[switch] torn down: SDL audio device and subsystem (audren)\n");
    }
    if (nf_gl_shutdown())
        fprintf(stderr, "[switch] torn down: EGL display (nvdrv channels, nvmap)\n");
}

/* Before an in-process handoff: what the next image would otherwise find
 * still open in the process. A paused thread may sit inside SDL or Mesa with
 * one of their locks, so it runs on a thread of its own, given 2 s: past
 * that it is paused like the others and the handoff goes on. hid, fs, the
 * applet and the window are libnx's own services, which _exit closes
 * (__libnx_exit -> __appExit, in libnx's init.c). */
static void chain_teardown(void)
{
    Thread t;
    Result rc;

    if (R_FAILED(threadCreate(&t, teardown_body, NULL, NULL, 0x20000, 0x2C, -2))
            || R_FAILED(threadStart(&t))) {
        fprintf(stderr, "[switch] teardown thread not started: nothing torn down\n");
        return;
    }
    rc = waitSingleHandle(t.handle, 2000000000ull);
    if (R_FAILED(rc)) {
        svcSetThreadActivity(t.handle, ThreadActivity_Paused);
        fprintf(stderr, "[switch] teardown still busy after 2 s (0x%X): left paused\n", rc);
        return;
    }
    threadClose(&t);
}

/* NF_HANDOFF relaunch: the system starts the application again, so the
 * process only has to end. The kernel and the services free what it held. */
static void __attribute__((noreturn)) nx_end_process(void)
{
    int paused = pause_threads(0);
    clk_restore();
    fprintf(stderr, "[switch] %d threads paused, process ends for the relaunch\n", paused);
    log_flush(0);
    svcExitProcess();
    __builtin_unreachable();
}

static void nx_exit(void)
{
    Handle self = threadGetCurHandle();
    int paused;

    clk_restore();
    if (self != envGetMainThreadHandle()) {
        /* exit() from a guest thread (the title quitting): hbloader cannot
         * take over from here, see above. Back to the HOME menu. */
        pause_threads(0);
        fprintf(stderr, "[switch] exit on a guest thread: ending the process\n");
        log_flush(0);
        svcExitProcess();
    }
    if (s_next_load) {
        if (!nf_gl_hold_swaps())
            fprintf(stderr, "[switch] a swap still runs after 1 s: EGL may stay locked\n");
        paused = pause_threads(s_audio_thread);
        fprintf(stderr, "[switch] %d threads paused, tearing down for the other image\n",
                paused);
        chain_teardown();
        pause_threads(0);   /* the audio thread, if SDL did not end it */
    } else {
        paused = pause_threads(0);
    }
    fprintf(stderr, "[switch] %d threads paused, %s\n", paused,
            s_next_load ? "starting the other image" : "back to hbloader");
    xbox_nx_release_memory();
    /* The flusher ends before the image is unmapped: it would wake in code
     * that is gone (the driving image's start died there). */
    if (s_log_thread_up) {
        s_log_stop = 1;
        threadWaitForExit(&s_log_thread);
        threadClose(&s_log_thread);
        s_log_thread_up = 0;
    }
    if (s_loader_prio >= 0)              /* hbloader goes on with this thread */
        svcSetThreadPriority(CUR_THREAD_HANDLE, (u32)s_loader_prio);
    /* Not exit's stdio cleanup: a paused thread may hold a stream's lock.
     * _exit still closes libnx's services (__appExit). */
    _exit(0);
}

/* libnx's __appExit calls it before the card is unmounted: every exit and
 * _exit comes here, the watchdog's too (xbox_memory_layout.c). */
void userAppExit(void);
void userAppExit(void)
{
    log_flush(0);
}

/* ── Per-thread CPU use, and the sampling profiler ─────────────────
 *
 * The console has no profiler, and an emulator's costs are not the
 * console's. Every 10 s the log gets how much of a core each registered
 * thread used, as Horizon counts it ("[perf] % of a core per thread": entry
 * offset=percent, 1% and up), which tells a busy GPU thread from a busy
 * audio or guest thread.
 *
 * RECOMP_NX_PROFILE=1: a thread above every other one wakes every
 * millisecond, pauses each busy thread (svcSetThreadActivity), reads its pc,
 * lr and the return addresses of 5 frames up the x29 chain with
 * svcGetThreadContext3, and lets it run again. "Busy" is decided again every
 * 100 ms from the thread tick counts: over 10% of a core (=2: over 2%).
 * Samples go to <folder>/prof.bin (prof_driving.bin for the driving image)
 * every 10 s as 32-byte records (thread slot, time, pc, lr, 5 return
 * addresses, as offsets into the NRO, which are ELF addresses), and the log
 * names the slots ("[prof] slots:"); tools/prof_report.py turns the file into
 * per-thread function tables with the ELF. RECOMP_NX_PROFILE_AFTER=<s>:
 * only from <s> seconds after start. Costs a few percent of one core.
 * Adapted from flatout2-sw's src/switch_nx.c. */

#ifdef NIGHTFIRE_DRIVING
#define PROF_FILE "prof_driving.bin"
#else
#define PROF_FILE "prof.bin"
#endif

/* The NRO load address: _start, the first instruction (ELF address 0). Not
 * __start__, an absolute 0 that is not relocated. */
extern void _start(void);

static u32 prof_off(u64 a)
{
    u64 b = (u64)(uintptr_t)&_start;
    return a >= b && a - b < 0xFFFFFFFFull ? (u32)(a - b) : 0xFFFFFFFFu;
}

/* Thread ticks count at 19.2 MHz, like the system tick. */
static int thread_ticks(Handle h, u64 *out)
{
    return R_SUCCEEDED(svcGetInfo(out, InfoType_ThreadTickCount, h, (u64)-1))
        || R_SUCCEEDED(svcGetInfo(out, InfoType_ThreadTickCountDeprecated, h, (u64)-1));
}

static void thread_report(void)
{
    static u64 last[NX_MAX_THREADS];
    static u64 t_last;
    u64 now = armGetSystemTick(), span = now - t_last;
    char line[1024];
    int len, live = 0, failed = 0;

    len = snprintf(line, sizeof line, "[perf] %% of a core per thread:");
    for (int i = 0; i < NX_MAX_THREADS; i++) {
        Handle h = s_threads[i];
        u64 t = 0, d;
        if (!h)
            continue;
        live++;
        if (!thread_ticks(h, &t)) {
            failed++;
            continue;
        }
        d = t - last[i];
        last[i] = t;
        if (!t_last || d * 100 < span || len > (int)sizeof line - 40)
            continue;                                   /* under 1% */
        len += snprintf(line + len, sizeof line - len, " %s%x=%.0f",
                        s_entry[i] ? "" : "main:",
                        s_entry[i] ? prof_off(s_entry[i]) : 0u, 100.0 * d / span);
    }
    if (t_last && live && failed == live)
        snprintf(line + len, sizeof line - len, " (thread tick counts unavailable)");
    if (t_last)
        fprintf(stderr, "%s\n", line);
    t_last = now;
}

typedef struct { u16 slot, when; u32 pc, lr, ret[5]; } ProfSample;   /* 32 bytes */
#define PROF_MAX 120000
#define PROF_FRAMES 5
static ProfSample *s_prof;
static unsigned s_prof_n;
static int s_prof_all;          /* RECOMP_NX_PROFILE=2 */
static u64 s_prof_after;        /* RECOMP_NX_PROFILE_AFTER, in ticks since start */
static char s_prof_path[300];

static void prof_flush(void)
{
    FILE *f;
    if (!s_prof_n)
        return;
    if ((f = fopen(s_prof_path, "ab")) != NULL) {
        fwrite(s_prof, sizeof s_prof[0], s_prof_n, f);
        fclose(f);
    }
    fprintf(stderr, "[prof] %u samples written\n", s_prof_n);
    s_prof_n = 0;
}

static void prof_thread(void *arg)
{
    static u64 last_ticks[NX_MAX_THREADS];
    static Handle h[NX_MAX_THREADS];
    static u8 busy[NX_MAX_THREADS];
    u64 t_list = 0, t_flush = armGetSystemTick(), freq = armGetSystemTickFreq();
    (void)arg;
    remove(s_prof_path);
    for (;;) {
        u64 now;
        int i;
        svcSleepThread(1000000ull);
        now = armGetSystemTick();
        if (now - s_t0 < s_prof_after) {
            t_flush = now;
            continue;
        }
        if (now - t_list > freq / 10) {                 /* who is busy */
            u64 span = now - t_list;
            int counted = 0;
            for (i = 0; i < NX_MAX_THREADS; i++) {
                u64 t = 0;
                h[i] = s_threads[i];
                if (!h[i] || !thread_ticks(h[i], &t))
                    t = 0;
                counted |= t != 0;
                busy[i] = h[i] && t_list
                          && (t - last_ticks[i]) * (s_prof_all ? 50 : 10) > span;
                last_ticks[i] = t;
            }
            if (!counted)          /* no tick counts (an emulator): the main thread */
                for (i = 0; i < NX_MAX_THREADS; i++)
                    busy[i] = h[i] == envGetMainThreadHandle();
            t_list = now;
        }
        for (i = 0; i < NX_MAX_THREADS && s_prof_n < PROF_MAX; i++) {
            ThreadContext ctx;
            /* A thread that ended since: its handle is closed and the call
             * fails. */
            if (!busy[i] || R_FAILED(svcSetThreadActivity(h[i], ThreadActivity_Paused)))
                continue;
            if (R_SUCCEEDED(svcGetThreadContext3(&ctx, h[i]))) {
                ProfSample *o = &s_prof[s_prof_n++];
                MemoryInfo mi;
                u32 pi;
                o->slot = (u16)i;
                /* 10 ms units since start: wraps after 655 s */
                o->when = (u16)((armGetSystemTick() - s_t0) / (freq / 100));
                o->pc = prof_off(ctx.pc.x);
                o->lr = prof_off(ctx.lr);
                memset(o->ret, 0xFF, sizeof o->ret);
                /* The x29 chain, within the stack's own mapping: the thread
                 * is paused, and its stack is our memory. */
                if ((ctx.fp & 7) == 0 && R_SUCCEEDED(svcQueryMemory(&mi, &pi, ctx.fp))
                        && (mi.perm & Perm_R)) {
                    u64 fp = ctx.fp, lo = mi.addr, hi = mi.addr + mi.size;
                    for (int k = 0; k < PROF_FRAMES && fp >= lo && fp + 16 <= hi && !(fp & 7);
                         k++) {
                        const u64 *fr = (const u64 *)(uintptr_t)fp;
                        o->ret[k] = prof_off(fr[1]);
                        if (fr[0] <= fp)
                            break;
                        fp = fr[0];
                    }
                }
            }
            svcSetThreadActivity(h[i], ThreadActivity_Runnable);
        }
        if (now - t_flush > freq * 10) {
            char line[1024];
            int len = snprintf(line, sizeof line, "[prof] slots:");
            for (i = 0; i < NX_MAX_THREADS && len < (int)sizeof line - 24; i++)
                if (s_threads[i])
                    len += snprintf(line + len, sizeof line - len, " %d=%x", i,
                                    s_entry[i] ? prof_off(s_entry[i]) : 0u);
            fprintf(stderr, "%s\n", line);
            prof_flush();
            t_flush = armGetSystemTick();
        }
    }
}

static void prof_start(void)
{
    const char *e = getenv("RECOMP_NX_PROFILE");
    if (!e || (*e != '1' && *e != '2'))
        return;
    s_prof_all = *e == '2';
    /* A problem that starts late in a long session: the file grows about
     * 1 MB per 10 s. */
    if ((e = getenv("RECOMP_NX_PROFILE_AFTER")) && atoi(e) > 0)
        s_prof_after = (u64)atoi(e) * armGetSystemTickFreq();
    snprintf(s_prof_path, sizeof s_prof_path, "%s/" PROF_FILE, s_dir);
    /* Off by default: the 3.8 MB buffer only when asked for. 0x2A: above
     * every game and host thread, so it samples on time. */
    if (!(s_prof = (ProfSample *)malloc(PROF_MAX * sizeof *s_prof))
            || R_FAILED(threadCreate(&s_prof_thread, prof_thread, NULL, NULL, 0x4000, 0x2A, -2))
            || R_FAILED(threadStart(&s_prof_thread))) {
        fprintf(stderr, "[prof] could not start the profiler thread\n");
        return;
    }
    s_prof_up = 1;
    fprintf(stderr, "[prof] sampling busy threads at 1 kHz into %s (NRO base %p)\n",
            s_prof_path, (void *)&_start);
}

/* ── Crashes ───────────────────────────────────────────────────── */

alignas(16) u8 __nx_exception_stack[0x4000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

/* What is still in the RAM log, then the last lines, without stdio: the
 * thread that stopped may hold a stream's lock. It may hold the log's too, so
 * the wait for that one ends. Without it, lines the other threads add while
 * the card is written are dropped. */
static void log_last_words(const char *text)
{
    int got = 0;
    if (s_log_fd < 0)
        return;
    for (int i = 0; i < 200 && !(got = mutexTryLock(&s_log_lock)); i++)
        svcSleepThread(1000000ull);
    log_drain_locked();
    log_write_all(text, strlen(text));
    if (got)
        mutexUnlock(&s_log_lock);
}

void __real_abort(void);
void __wrap_abort(void)
{
    char line[160];
    snprintf(line, sizeof line, "[ABORT] abort() called from 0x%lx (nf_platform_init at %p)\n",
             (unsigned long)__builtin_return_address(0), (void *)nf_platform_init);
    log_last_words(line);
    __real_abort();
    for (;;) {}
}

void __libnx_exception_handler(ThreadExceptionDump *ctx)
{
    char text[600];
    snprintf(text, sizeof text,
             "[CRASH] exception %u at PC=0x%lx far=0x%lx (guest VA 0x%08X)\n"
             "  lr=0x%lx sp=0x%lx (nf_platform_init at %p: subtract to get an"
             " ELF address)\n"
             "  Xbox regs: eax=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X\n"
             "  Xbox regs: ebx=0x%08X esi=0x%08X edi=0x%08X\n",
             ctx->error_desc, (unsigned long)ctx->pc.x, (unsigned long)ctx->far.x,
             (uint32_t)(ctx->far.x - (uintptr_t)g_xbox_mem_offset),
             (unsigned long)ctx->lr.x, (unsigned long)ctx->sp.x,
             (void *)nf_platform_init,
             g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi);
    log_last_words(text);
    /* Back to the kernel as unhandled: Atmosphere then writes its crash
     * report (every thread, the module map) to /atmosphere/crash_reports. */
}

/* The GL program cache's folder (nightfire.h). */
const char *nf_cache_dir(void)
{
    static char dir[300];
    snprintf(dir, sizeof dir, "%s/cache", s_dir);
    return dir;
}

/* ── The two calls main.c makes ────────────────────────────────── */

#define NF_HANDOFF_FILE "nightfire_handoff.txt"
/* Its first line, NF_HANDOFF_TIME, is the wall clock when it was written: a
 * file older than this was left by a handoff that did not reach its image.
 * The image is up about 3 s after XLaunchNewImage. */
#define NF_HANDOFF_MAX_S 30
/* The title of our forwarder, which starts <folder>/nightfire.nro. */
#define NF_FORWARDER_ID 0x01FF3030374E0000ull

static char s_argv0[300];

void nf_platform_init(int argc, char **argv, char *exe_dir, size_t cap)
{
    char handoff[300];
    struct stat st;
    FILE *f;
    int handed = 0;
    long long written = 0, now = 0;
    Result redirect_rc = 0;

    s_t0 = armGetSystemTick();
    reg_add(envGetMainThreadHandle(), 0);
    if (argc > 0 && argv[0])
        snprintf(s_argv0, sizeof s_argv0, "%s", argv[0]);
    if (argc > 0 && argv[0] && strncmp(argv[0], "sdmc:/", 6) == 0) {
        char *slash;
        snprintf(s_dir, sizeof s_dir, "%s", argv[0]);
        if ((slash = strrchr(s_dir, '/')) != NULL && slash > s_dir + 5)
            *slash = 0;
        else
            snprintf(s_dir, sizeof s_dir, NF_DIR_DEFAULT);
        /* Sent by hbmenu's netloader the NRO lands in sdmc:/switch/, away
         * from the game: the default folder then. */
        {
            char game[320];
            snprintf(game, sizeof game, "%s/game", s_dir);
            if (stat(game, &st) != 0)
                snprintf(s_dir, sizeof s_dir, NF_DIR_DEFAULT);
        }
    }
    snprintf(exe_dir, cap, "%s", s_dir);
    mkdir(s_dir, 0755);
    snprintf(handoff, sizeof handoff, "%s/" NF_HANDOFF_FILE, s_dir);
    if ((f = fopen(handoff, "r")) != NULL) {
        now = (long long)time(NULL);
        /* From -1: libnx reads the clock in whole seconds at each program's
         * start, so the next image's time() can be up to 1 s behind. */
        handed = fscanf(f, "NF_HANDOFF_TIME=%lld", &written) == 1 && written > 0
            && now - written >= -1 && now - written <= NF_HANDOFF_MAX_S;
        fclose(f);
        if (!handed)
            remove(handoff);
    }

#ifndef NIGHTFIRE_DRIVING
    /* A relaunch for the driving image (nf_platform_exec): the forwarder
     * always starts this NRO, which hands over to the driving one at once,
     * before any GPU, audio or SDL state exists. The driving image reads and
     * deletes the handoff file. */
    if (handed && load_env_file(NF_HANDOFF_FILE)
            && getenv("NF_HANDOFF_TARGET")
            && strcmp(getenv("NF_HANDOFF_TARGET"), "nightfire_driving") == 0) {
        char nro[300];
        Result rc = 0;
        snprintf(nro, sizeof nro, "%s/nightfire_driving.nro", s_dir);
        if (stat(nro, &st) == 0 && envHasNextLoad()
                && R_SUCCEEDED(rc = envSetNextLoad(nro, nro))) {
            FILE *lf;
            snprintf(s_log_path, sizeof s_log_path, "%s/nightfire_log.txt", s_dir);
            if ((lf = fopen(s_log_path, "a")) != NULL) {
                fprintf(lf, "[HANDOFF] nightfire.nro started at system tick %llu ms:"
                            " straight on to %s\n", (unsigned long long)tick_ms(), nro);
                fclose(lf);
            }
            exit(0);
        }
        unsetenv("NF_HANDOFF_TARGET");
        handed = 0;
        remove(handoff);   /* this image boots: no launch data for it */
        redirect_rc = rc ? rc : 1;
    }
#endif

    /* The log file always: sent by a netloader that is no nxlink client
     * (the test harness), nxlinkStdio took stdout away from it. */
    if (!log_open(handed))
        fprintf(stderr, "[switch] log device unavailable\n");
    if (redirect_rc)
        fprintf(stderr, "[HANDOFF] driving image named by the handoff file, not startable"
                        " (0x%X): normal boot\n", redirect_rc);
    if (now && !handed && !redirect_rc)
        fprintf(stderr, "[HANDOFF] handoff file dropped, written at %lld, now %lld"
                        " (%d s at most): normal boot\n", written, now, NF_HANDOFF_MAX_S);
    atexit(nx_exit);

    if (!load_env_file("nightfire_env.txt"))
        printf("[switch] no %s/nightfire_env.txt: default settings\n", s_dir);
    /* Mesa does not create its shader cache folder. */
    mkdir(nf_cache_dir(), 0755);
    if (getenv("MESA_SHADER_CACHE_DIR"))
        mkdir(getenv("MESA_SHADER_CACHE_DIR"), 0755);
    /* Last, over the settings: what the other image handed over. */
    if (handed) {
        load_env_file(NF_HANDOFF_FILE);
        remove(handoff);
    }
    main_prio_apply();
    {
        char game[300];
        snprintf(game, sizeof game, "%s/game", s_dir);
        setenv("RECOMP_GAME_DIR", game, 0);
    }
    {
        u64 total = 0, used = 0;
        AppletType at = appletGetAppletType();
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        printf("[switch] %s, applet type %d (%s), memory %lu MB total / %lu MB used\n",
               argc > 0 && argv[0] ? argv[0] : "?", (int)at,
               (at == AppletType_Application || at == AppletType_SystemApplication)
                   ? "title override, full memory"
                   : "applet mode: start it from a game (hold R) for full memory",
               (unsigned long)(total >> 20), (unsigned long)(used >> 20));
    }
    if (handed)
        printf("[HANDOFF] %s started at system tick %llu ms\n",
               s_argv0[0] ? s_argv0 : "?", (unsigned long long)tick_ms());
    clk_apply();
    {
        extern void xbox_OverlayAddRow(const char *, void (*)(char *, size_t), void (*)(int));
        xbox_OverlayAddRow("CLOCKS", clk_row_get, clk_row_set);
    }
    prof_start();
}

/* NF_HANDOFF=relaunch|chain, else relaunch when this process is our forwarder
 * running an NRO of the game's folder: the system then starts a fresh
 * process, as the Xbox reboots between images. Chain otherwise: applet mode
 * cannot relaunch, and under hbmenu's forwarder or a netloader a relaunch
 * would start hbmenu, not the game. */
static int handoff_relaunch(void)
{
    const char *m = getenv("NF_HANDOFF");
    u64 pid = 0;
    AppletType at = appletGetAppletType();
    size_t n = strlen(s_dir);
    int app = at == AppletType_Application || at == AppletType_SystemApplication;
    int ours;

    svcGetInfo(&pid, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    ours = app && pid == NF_FORWARDER_ID
        && strncmp(s_argv0, s_dir, n) == 0 && s_argv0[n] == '/';
    fprintf(stderr, "[HANDOFF] program %016llX, applet type %d, argv[0] %s: %s\n",
            (unsigned long long)pid, (int)at, s_argv0[0] ? s_argv0 : "?",
            ours ? "our forwarder" : "not our forwarder");
    if (m && strcmp(m, "chain") == 0)
        return 0;
    if (m && strcmp(m, "relaunch") == 0) {
        if (!app)
            fprintf(stderr, "[HANDOFF] NF_HANDOFF=relaunch in applet mode: chain instead\n");
        return app;
    }
    return ours;
}

/* prog: <folder>/nightfire or <folder>/nightfire_driving (main.c). The
 * environment does not survive the handoff, so the variables main.c just set
 * for the other image go through NF_HANDOFF_FILE, with the image they are
 * for (NF_HANDOFF_TARGET); that image's nf_platform_init reads and deletes
 * it. Two ways to get there:
 *   relaunch  appletRestartProgram, and this process ends; the forwarder
 *             starts nightfire.nro, which hands over to the driving NRO at
 *             once when the file names it (nf_platform_init)
 *   chain     hbloader loads <prog>.nro once this program has left, in this
 *             same process (nx_exit tears down what it can)
 * Returns only when the handoff could not be set up (errno says why). */
void nf_platform_exec(const char *prog)
{
    static const char *const carry[] = {
        "RECOMP_LAUNCH_PATH", "RECOMP_LAUNCH_TITLEID", "RECOMP_CMDLINE",
        "RECOMP_LAUNCH_DATA_FILE",
    };
    const char *base = strrchr(prog, '/');
    char nro[300], handoff[300];
    struct stat st;
    FILE *f;
    Result rc;

    fprintf(stderr, "[HANDOFF] XLaunchNewImage at system tick %llu ms\n",
            (unsigned long long)tick_ms());
    snprintf(nro, sizeof nro, "%s.nro", prog);
    if (stat(nro, &st) != 0) {
        errno = ENOENT;
        return;
    }
    snprintf(handoff, sizeof handoff, "%s/" NF_HANDOFF_FILE, s_dir);
    if (!(f = fopen(handoff, "w")))
        return;
    fprintf(f, "NF_HANDOFF_TIME=%lld\n", (long long)time(NULL));
    fprintf(f, "NF_HANDOFF_TARGET=%s\n", base ? base + 1 : prog);
    for (size_t i = 0; i < sizeof carry / sizeof carry[0]; i++)
        if (getenv(carry[i]))
            fprintf(f, "%s=%s\n", carry[i], getenv(carry[i]));
    fclose(f);

    if (handoff_relaunch()) {
        /* The system may end the process before nx_end_process flushes. */
        log_flush(1);
        if (R_SUCCEEDED(rc = appletRestartProgram(NULL, 0))) {
            fprintf(stderr, "[HANDOFF] relaunch requested for %s\n", nro);
            nx_end_process();
        }
        fprintf(stderr, "[HANDOFF] appletRestartProgram failed (0x%X): chain instead\n", rc);
    }
    if (!envHasNextLoad()) {
        fprintf(stderr, "[switch] this loader cannot start another NRO\n");
        remove(handoff);
        errno = ENOSYS;
        return;
    }
    if (R_FAILED(rc = envSetNextLoad(nro, nro))) {
        fprintf(stderr, "[switch] envSetNextLoad(%s) failed: 0x%X\n", nro, rc);
        remove(handoff);
        errno = EIO;
        return;
    }
    s_next_load = 1;
    fprintf(stderr, "[switch] next load: %s\n", nro);
    if (threadGetCurHandle() == envGetMainThreadHandle())
        exit(0);
    /* A guest thread: the main thread runs the window (fb_present_sdl.c),
     * which leaves through exit(0) on SDL_QUIT. This thread waits to be
     * paused there. */
    {
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = SDL_QUIT;
        if (SDL_PushEvent(&ev) <= 0) {
            fprintf(stderr, "[switch] cannot reach the main thread (%s)\n", SDL_GetError());
            exit(0);
        }
    }
    for (;;)
        svcSleepThread(1000000000ull);
}

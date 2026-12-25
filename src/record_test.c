/* record_test.c -- record.c on a title of a few lines: what it recorded, played
 * again with other controllers in hand, a longer movie and sounds that end at
 * other times, gives the same steps. Nothing recorded is overwritten, and a file
 * cut short only loses its end.
 *   cc -Wall -Wextra -Wno-unused-function -pthread -Isrc -Igen/main \
 *      -o /tmp/record_test src/record_test.c -lm && /tmp/record_test
 * and the same with -DNIGHTFIRE_DRIVING -Igen/driving in place of -Igen/main. */
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>

#include "record.c"

ptrdiff_t g_xbox_mem_offset;
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;

int nf_enhanced(void) { return 0; }

enum { MENU = 40, PLAY = 3000 };
static uint32_t s_seed;         /* what is not the title's: it changes each run */

static uint32_t outside(void) { return s_seed = s_seed * 1103515245u + 12345u, s_seed >> 16; }

#ifndef NIGHTFIRE_DRIVING

void sub_000DCCC0(void) { MEM32(MOVIE) = 0; g_esp += 4; }

/* The title: what it does of its controllers, its random numbers and its sounds. */
static void commands(void)
{
    uint32_t i, r = MEM32(0x18CDF8), x = MEM32(0x1F6680);

    for (i = 0; i < 4; i++)
        if (MEM32(PAD(i)))
            x = (x ^ MEM32(PAD(i) + PAD_READ) ^ MEM32(PAD(i) + PAD_READ + 16)) * 16777619u;
    for (i = 0; i < 64; i++)
        x += (MEM32(SOUND(i) + 0x3C) >> 3 & 1) << (i & 7);
    MEM32(0x18CDF8) = r * 69069u + 1 + (x & 1);
    MEM32(0x1F6680) = x + MEM32(MISSION_TIME) + (MEM32(MOVIE) ? 5 : 0);
    MEM32(MISSION_TIME) += outside() % 3;
    MEM8(0x1DF138 + (x >> 24)) = (uint8_t)x;
    if (x % 7 == 0) {           /* a sound starts */
        i = x / 7 % 64;
        MEM32(SOUND(i)) = 0x1000 + i;
        MEM32(SOUND(i) + 0x28) = 0x2000 + i;
        MEM32(SOUND(i) + 0x3C) |= 9;
    }
}

static void step(uint32_t level, uint32_t state, FILE *trace)
{
    uint32_t i, k, skip;

    MEM32(0x1F658C) = level;
    MEM16(0x17BFE8) = 1;
    MEM32(0x17BFF0) = state;
    MEM32(0x1F65B4)++;
    MEM32(0x1F65BC)++;
    for (i = 0; i < 4; i++) {
        MEM32(PAD(i)) = outside() % 3 ? 0x9000 + i : 0;
        for (k = 0; k < 5; k++)
            MEM32(PAD(i) + PAD_READ + k * 4) = outside() % 4 ? 0 : outside();
    }
    skip = nf_replay_step() < 0 ? outside() % 4 == 0 : (s_step[W_STATE] & NO_PICTURE) != 0;
    nf_record_step((int)skip, commands);
    if (trace)
        fprintf(trace, "%08X %u %u %08X\n", level, MEM32(0x1F65B4), skip, MEM32(0x1F6680));
    if (skip)
        return;
    nf_replay_present();
    for (i = 0; i < 64; i++)    /* sub_000E19C0 */
        if (MEM32(SOUND(i) + 0x28)) {
            k = MEM32(SOUND(i) + 0x3C) & ~8u;
            MEM32(SOUND(i) + 0x3C) = outside() % 20 ? k | 8 : k & ~0x40u;
            if (!(MEM32(SOUND(i) + 0x3C) & 0x28))
                MEM32(SOUND(i)) = MEM32(SOUND(i) + 0x28) = 0;
        }
}

/* The title from its start: menus, a movie of so many steps, a level. */
static void title(int movie, FILE *t)
{
    int i;

    g_esp = 0x90000;
    MEM32(0x18CDF8) = 1;
    for (i = 0; i < MENU; i++) {
        if (i == 1)
            MEM32(MOVIE) = 0x07370048;
        if (outside() % 10 == 0)
            MEM32(MOVIE) = 0;
        step(0x07000048, 2, t);
    }
    MEM32(MOVIE) = 0;
    for (i = 0; i < movie; i++)
        step(0x07000005, 6, NULL);
    memset((void *)XBOX_PTR(SOUND(0)), 0, 64 * 0x40);      /* a load starts afresh */
    memset((void *)XBOX_PTR(0x1DF138), 0, 256);
    MEM32(0x1F6680) = MEM32(MISSION_TIME) = 0;
    for (i = 0; i < PLAY; i++)
        step(0x07000005, 2, t);
}

#else

volatile uint32_t g_icall_trace[16], g_icall_trace_idx;
volatile uint64_t g_icall_count;

enum { SOUND = 0x13000, SIMULATION = 0x14000, LOGIC = 0x1F0000 };     /* the title's memory */

/* What record.c calls of the title: the clock, the controllers as they are,
 * what the title does of them, a sound that is played when it likes. */
void sub_0010AE10(void)
{
    MEM32(0x242428)++;
    MEM32(TASK_CLOCK)++;
    MEM32(0x1E5208) += ++MEM32(CLOCK) % 2 == 0;
    g_esp += 4 + 0x14;
}
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return NULL; }
void sub_00051580(void) { g_eax = 0x1E45A0; g_esp += 4; }
void sub_0010A6C0(void) { g_eax = MEM32(0x242428); g_esp += 4; }
void sub_00108490(void)
{
    uint32_t i, k;

    for (i = 0; i < 4; i++) {
        MEM32(PAD(i) + PAD_HANDLE) = outside() % 3 ? 0x9000 + i : 0;
        for (k = 0; k < 7; k++)
            MEM32(PAD(i) + k * 4) = outside() % 4 ? 0 : outside();
    }
    g_esp += 4;
}
void sub_00050EE0(void) { g_esp += 4; }
void sub_0004EAA0(void)         /* sub_00049790: the streams, then sub_00123A30 */
{
    uint32_t i;

    g_ecx = SOUND;
    nf_record_hook(STREAM)();
    for (i = 0; i < 40; i++) {
        PUSH32(g_esp, 0x123B48u);
        __wrap_sub_0013CC00();
        MEM32(LOGIC) += g_eax << i % 32;
    }
}
void sub_00051650(void)
{
    uint32_t i, k, x = MEM32(LOGIC) + MEM32(0x1E45A0 + 0x94);

    for (i = 0; i < 4; i++)
        for (k = 0; k < 7 && MEM32(PAD(i) + PAD_HANDLE); k++)
            x = (x ^ MEM32(PAD(i) + k * 4)) * 16777619u;
    MEM32(LOGIC) = x;
    g_esp += 4;
}
void __real_sub_0013CC00(void) { g_eax = outside() % 2; g_esp += 4; }
void sub_0013B950(void) { g_esp += 4; }
void sub_0013B970(void) { g_esp += 4; }
void __real_sub_0013C740(void) { MEM32(MEM32(g_esp + 8)) = outside() % 3; g_esp += 4; }
void __real_sub_0013C160(void) { g_eax = outside() % 9 ? 0x100 : 0xFFFFFFFFu; g_esp += 4; }
void sub_00122580(void)
{
    g_esp -= 12;
    MEM32(g_esp + 8) = SOUND + 0x14;
    __wrap_sub_0013C740();
    MEM32(SOUND + 0x48) = 1;
    if (MEM32(SOUND + 0x14) < 2) {
        g_esp -= 4;
        __wrap_sub_0013C160();
        MEM32(SOUND + 0x48) = g_eax;
    }
    g_esp += 8;
}

/* A race: turns of the main loop, as sub_0005AA80, sub_0010AC40 and
 * sub_0005BA80 make them, the timer counting beside it. */
static void race(int turns, uint32_t seconds, FILE *t)
{
    uint32_t i, f, done, x;

    MEM32(0x234E34) = 0;
    while (seconds--)           /* the load */
        nf_record_hook(TIMER)();
    MEM32(SIMULATION + 0x14) = MEM32(CLOCK);
    MEM32(LOGIC) = 7;
    while (turns) {
        for (i = outside() % 3; i--; g_esp -= 4 + 0x14)
            nf_record_hook(TIMER)();
        for (i = 0; i < 16; i++) {
            if (!(f = MEM32(TASK(i))) || MEM32(TASK(i) + 8) > MEM32(TASK_CLOCK))
                continue;
            g_esp -= 0x1C;
            MEM32(g_esp + 0x18) = MAIN_LOOP;
            nf_record_hook(f)();
            g_esp += 0x18;
            MEM32(TASK(i) + 8) = MEM32(TASK_CLOCK) + MEM32(TASK(i) + 4);
        }
        done = MEM32(SIMULATION + 0x14);
        MEM32(SIMULATION + 0x14) = MEM32(CLOCK);
        if (done == MEM32(CLOCK))
            continue;
        for (x = MEM32(LOGIC); done != MEM32(CLOCK); done++) {
            MEM32(0x234E34)++;
            x = x * 69069u + MEM32(SOUND + 0x14) + MEM32(SOUND + 0x48);
        }
        MEM32(LOGIC) = MEM32(0x1D187C) = x;
        for (i = MEM32(LOGIC) % 50 ? 1 : 7; i--;)       /* 7: a scene passed */
            nf_record_hook(SOUNDS)();
        fprintf(t, "%u %u %08X\n", MEM32(0x234E34), MEM32(CLOCK), x);
        turns--;
    }
}

static void title(int load, FILE *t)
{
    g_esp = 0x90000;
    MEM32(0x244504) = 5;
    MEM32(0x1E520C) = SIMULATION;
    MEM8(0x1E45A0) = 1;
    MEM32(SOUND + 0x94) = SOUND + 0x100;
    MEM8(SOUND + 0x130) = 'S';
    MEM32(SOUND + 0xC0) = SOUND;
    MEM32(TASK(0)) = PADS;
    MEM32(TASK(0) + 4) = 2;
    nf_record_start();
    race(PLAY / 3, load, t);
    race(PLAY, 200 - load / 2, t);
    step_end();
}

#endif

/* One start of the title, in a process of its own. */
static void run(uint32_t seed, int movie, const char *trace, const char *replay)
{
    int status;

    fflush(NULL);
    if (fork() == 0) {
        FILE *t = fopen(trace, "w");
        g_xbox_mem_offset = (ptrdiff_t)calloc(1, 0x400000);
        s_seed = seed;
        setenv("NF_RECORD", "/tmp/record_test.rec", 1);
        if (replay)
            setenv("NF_REPLAY", replay, 1);
        title(movie, t);
        fclose(t);
        nf_record_flush();
        _exit(0);
    }
    wait(&status);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
    assert(system("rm -f /tmp/record_test.rec.* /tmp/record_test.t*") == 0);
    run(1, 200, "/tmp/record_test.t0", NULL);
    run(2, 260, "/tmp/record_test.t1", "/tmp/record_test.rec.000");     /* and .001 */
    assert(system("cmp /tmp/record_test.t0 /tmp/record_test.t1") == 0);
    run(3, 150, "/tmp/record_test.t2", "/tmp/record_test.rec.001");     /* a replay's own */
    assert(system("cmp /tmp/record_test.t0 /tmp/record_test.t2") == 0);
    run(4, 200, "/tmp/record_test.t3", NULL);
    assert(system("cmp -s /tmp/record_test.t0 /tmp/record_test.t3") != 0);
    assert(system("head -c 20000 /tmp/record_test.rec.000 > /tmp/record_test.rec.cut") == 0);
    run(5, 200, "/tmp/record_test.t4", "/tmp/record_test.rec.cut");
    assert(system("cmp -n 1000 /tmp/record_test.t0 /tmp/record_test.t4") == 0);
    puts("record_test: ok");
    return 0;
}

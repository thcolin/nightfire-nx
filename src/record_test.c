/* record_test.c -- record.c on a title of a few lines: what it recorded, played
 * again with other controllers in hand, a longer movie and sounds that end at
 * other times, gives the same steps. Nothing recorded is overwritten, and a file
 * cut short only loses its end.
 *   cc -Wall -Wextra -Wno-unused-function -pthread -Isrc -Igen/main \
 *      -o /tmp/record_test src/record_test.c -lm && /tmp/record_test */
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>

#include "record.c"

ptrdiff_t g_xbox_mem_offset;

int nf_enhanced(void) { return 0; }

enum { MENU = 40, PLAY = 3000 };
static uint32_t s_seed;         /* what is not the title's: it changes each run */

static uint32_t outside(void) { return s_seed = s_seed * 1103515245u + 12345u, s_seed >> 16; }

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
    MEM32(0x1F6680) = x + MEM32(MISSION_TIME);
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

/* One start of the title, in a process of its own. */
static void run(uint32_t seed, int movie, const char *trace, const char *replay)
{
    int i, status;

    fflush(NULL);
    if (fork() == 0) {
        FILE *t = fopen(trace, "w");
        g_xbox_mem_offset = (ptrdiff_t)calloc(1, 0x400000);
        s_seed = seed;
        setenv("NF_RECORD", "/tmp/record_test.rec", 1);
        if (replay)
            setenv("NF_REPLAY", replay, 1);
        MEM32(0x18CDF8) = 1;
        for (i = 0; i < MENU; i++)
            step(0x07000048, 2, t);
        for (i = 0; i < movie; i++)
            step(0x07000005, 6, NULL);
        memset((void *)XBOX_PTR(SOUND(0)), 0, 64 * 0x40);      /* a load starts afresh */
        memset((void *)XBOX_PTR(0x1DF138), 0, 256);
        MEM32(0x1F6680) = MEM32(MISSION_TIME) = 0;
        for (i = 0; i < PLAY; i++)
            step(0x07000005, 2, t);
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

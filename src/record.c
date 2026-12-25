/* record.c -- a game of default.xbe recorded one logic step at a time, and
 * played again. Off without its variables:
 *
 *   NF_RECORD=<file>  writes <file>.000, or the first number not taken: one
 *                     for each start of default.xbe, so nothing is overwritten
 *                     by the way back from Driving.xbe or by the next day
 *   NF_REPLAY=<file>  one of those: the controllers come from it. With
 *                     NF_RECORD too, the replay is recorded in its turn, and
 *                     tools/record.py says where the two part
 *
 * What the logic takes from outside:
 *   the controllers, read once a step (sub_0006CF50);
 *   which sounds have ended, asked at the end of each picture (sub_000E19C0):
 *   a guard ends his sentence before he goes on;
 *   whether the step had a picture (NF_CATCH_UP): the drawing takes random
 *   numbers, and marks what it saw for the logic;
 *   the time a mission took, which counts in its score (sub_000B05C0).
 * The rest follows, except that a load, a movie or a fade does not last as
 * many steps each time. So the steps are grouped by level and state of the
 * title (sub_0006ACA0's: 2 playing, 3 loading, 6 movie), a replay goes from
 * one group to the next with the title, and each group starts from the
 * counters and the random numbers it had.
 *
 * A replay needs the start the recording had: its launch page (tools/record.py
 * --page), its save folder, and the settings the title sees (language,
 * RECOMP_DISPLAY_ASPECT, NF_MODE, NF_PAL60). Not covered: Driving.xbe, which
 * follows the clock, and the match clock of the split screen, which does too.
 *
 * File, little endian: "NFREC01\n", words per step, size of the launch page,
 * the page (the one Driving.xbe or a test gave this start, 0 bytes without).
 * Then one record per step: how many words are not what the step before
 * foretells, and for each its number and its value (u8, u32). The three
 * counters are foretold one up, the others unchanged. A file cut short loses
 * its last record. 4 to 8 MB an hour. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "recomp_types.h"
#include "nightfire.h"

enum {
    W_LEVEL,                    /* level loaded, [0x1F658C] */
    W_STATE,                    /* state, 0x100 no picture, 0x1000 << port: plugged in */
    W_TIC,                      /* [0x1F65B4], the logic's steps, stopped in pause */
    W_TURNS,                    /* [0x1F65BC], all steps */
    W_CLOCK,                    /* [0x1F65B8], as W_TIC */
    W_RANDOM,                   /* [0x18CDF8], [0x18CDFC], sub_000D5310's */
    W_SOUNDS = W_RANDOM + 2,    /* which of the 64 play, a bit each */
    W_PADS = W_SOUNDS + 2,      /* 4 ports: left x y, right x y (floats), buttons */
    W_TIME = W_PADS + 20,       /* spent in the mission, [0x278EA0], for the score */
    W_PLAYER,                   /* place x y z, heading, sine of the pitch, health */
    W_SCENE = W_PLAYER + 6,     /* scripted scene, [0x1F6678] */
    W_MISSION,                  /* phase and result, [0x17E540] */
    W_OBJECTS = W_MISSION + 2,  /* every object's place and heading, hashed */
    W_EVENTS,                   /* [0x1DF138] to [0x1DF237]: objectives, scripts */
    WORDS = W_EVENTS + 64
};
#define COUNTER(i)   ((i) >= W_TIC && (i) <= W_CLOCK)
#define NO_PICTURE   0x100u
#define PLUGGED(i)   (0x1000u << (i))
#define PAD(i)       (0x2FF49Cu + 0xA8u * (i))   /* sub_000E76A0: handle, */
#define PAD_READ     0x1Cu                       /* then what it made of the report */
#define SOUND(i)     (0x2AE8C0u + 0x40u * (i))   /* sub_000E19C0: DirectSound buffer, +0x28 */
                                                 /* its samples, +0x3C flags, 8: plays */
#define MISSION_TIME 0x278EA0u

static const char k_magic[] = "NFREC01\n";

/* -- Writing: the game's thread fills a buffer, another empties it twice a
 * second, so that the card never holds up a step. Opened and closed at each
 * write, as the Switch's log: what was written is safe from any end. -- */

#define CAP (256u * 1024u)
static uint8_t s_buf[2][CAP];
static size_t s_len;
static int s_cur, s_recording;
static char s_path[1100];
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;     /* the buffer */
static pthread_mutex_t s_io = PTHREAD_MUTEX_INITIALIZER;       /* the file */

void nf_record_flush(void)
{
    const uint8_t *p;
    size_t n;
    int fd;

    if (!s_recording)
        return;
    pthread_mutex_lock(&s_io);
    pthread_mutex_lock(&s_lock);
    p = s_buf[s_cur];
    n = s_len;
    s_cur ^= 1;
    s_len = 0;
    pthread_mutex_unlock(&s_lock);
    if (n) {
        fd = open(s_path, O_WRONLY | O_APPEND);
        while (fd >= 0 && n) {
            ssize_t w = write(fd, p, n);
            if (w <= 0)
                break;
            p += w;
            n -= (size_t)w;
        }
        if (fd >= 0)
            close(fd);
        if (n) {        /* a hole would make the rest useless */
            s_recording = 0;
            fprintf(stderr, "[RECORD] %s: %s, recording stopped\n", s_path, strerror(errno));
        }
    }
    pthread_mutex_unlock(&s_io);
}

static void *flush_thread(void *unused)
{
    (void)unused;
    while (s_recording) {
        usleep(500000);
        nf_record_flush();
    }
    return NULL;
}

static void put(const void *p, size_t n)
{
    pthread_mutex_lock(&s_lock);
    if (s_len + n > CAP) {      /* minutes without a write: wait for the card */
        pthread_mutex_unlock(&s_lock);
        nf_record_flush();
        pthread_mutex_lock(&s_lock);
    }
    memcpy(s_buf[s_cur] + s_len, p, n);
    s_len += n;
    pthread_mutex_unlock(&s_lock);
}

static void put_step(const uint32_t *w)
{
    static uint32_t prev[WORDS];
    uint8_t rec[1 + 5 * WORDS];
    size_t n = 1;
    int i;

    for (i = 0; i < WORDS; i++)
        if (w[i] != prev[i] + COUNTER(i)) {
            rec[n] = (uint8_t)i;
            memcpy(rec + n + 1, &w[i], 4);
            n += 5;
        }
    rec[0] = (uint8_t)(n / 5);
    memcpy(prev, w, sizeof prev);
    put(rec, n);
}

static void record_open(const char *base)
{
    const char *page = getenv("RECOMP_LAUNCH_DATA_FILE");
    uint8_t data[0x1000];
    uint32_t head[2] = { WORDS, 0 };
    pthread_t t;
    FILE *f;
    int i, fd;

    for (i = 0; i < 1000; i++) {
        snprintf(s_path, sizeof s_path, "%s.%03d", base, i);
        if (access(s_path, F_OK) != 0)
            break;
    }
    if (i == 1000 || (fd = open(s_path, O_WRONLY | O_CREAT, 0644)) < 0) {
        fprintf(stderr, "[RECORD] %s: %s, nothing recorded\n", s_path, strerror(errno));
        return;
    }
    close(fd);
    if (getenv("RECOMP_LAUNCH_PATH") && page && (f = fopen(page, "rb")) != NULL) {
        head[1] = (uint32_t)fread(data, 1, sizeof data, f);
        fclose(f);
    }
    s_recording = 1;
    put(k_magic, 8);
    put(head, sizeof head);
    put(data, head[1]);
    if (pthread_create(&t, NULL, flush_thread, NULL) == 0)
        pthread_detach(t);
    fprintf(stderr, "[RECORD] %s\n", s_path);
    if (nf_enhanced())
        fprintf(stderr, "[RECORD] NF_MODE=enhanced: the keyboard and the mouse are not recorded\n");
}

/* -- Reading -- */

typedef struct {
    uint32_t level, state, steps, before[WORDS];    /* the words of the step before it */
    size_t at;
} Group;

static uint8_t *s_file;
static size_t s_size;
static Group *s_group;
static int s_groups, s_g = -1;
static size_t s_at;
static uint32_t s_left, s_step[WORDS];
static int s_alone;             /* a step the recording does not have */

/* The step at *at into w, over the step before; 0 at the end. */
static int get_step(size_t *at, uint32_t *w)
{
    size_t p = *at, n;
    int i;

    if (p >= s_size || p + 1 + (n = s_file[p]) * 5 > s_size)
        return 0;
    for (i = W_TIC; i <= W_CLOCK; i++)
        w[i]++;
    for (p++; n--; p += 5)
        if (s_file[p] < WORDS)
            memcpy(&w[s_file[p]], s_file + p + 1, 4);
    *at = p;
    return 1;
}

static int is_group(int g, uint32_t level, uint32_t state)
{
    return g >= 0 && g < s_groups && s_group[g].level == level && s_group[g].state == state;
}

static void replay_open(const char *path)
{
    uint32_t head[2] = { 0, 0 }, w[WORDS] = { 0 }, before[WORDS], steps = 0;
    size_t at, next;
    Group *g;
    FILE *f = fopen(path, "rb");
    long size = 0;

    if (f && fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0
            && (s_file = malloc((size_t)size)) != NULL) {
        rewind(f);
        s_size = fread(s_file, 1, (size_t)size, f);
    }
    if (f)
        fclose(f);
    if (s_size >= 16)
        memcpy(head, s_file + 8, 8);
    if (s_size < 16 || memcmp(s_file, k_magic, 8) || head[0] != WORDS || head[1] > s_size - 16) {
        fprintf(stderr, "[REPLAY] %s: not a recording this build reads\n", path);
        exit(1);        /* a game nobody plays is no test */
    }
    for (at = next = 16 + head[1]; memcpy(before, w, sizeof w), get_step(&next, w); at = next, steps++) {
        if (!is_group(s_groups - 1, w[W_LEVEL], w[W_STATE] & 0xFF)) {
            if (s_groups % 64 == 0 && !(s_group = realloc(s_group, (size_t)(s_groups + 64) * sizeof *s_group)))
                exit(1);
            g = &s_group[s_groups++];
            g->level = w[W_LEVEL];
            g->state = w[W_STATE] & 0xFF;
            g->steps = 0;
            g->at = at;
            memcpy(g->before, before, sizeof before);
        }
        s_group[s_groups - 1].steps++;
    }
    fprintf(stderr, "[REPLAY] %s: %u steps in %d groups\n", path, steps, s_groups);
}

/* Present comes just before sub_000E19C0 asks DirectSound which sounds have
 * ended and gives up their places in the table, and nothing runs from there to
 * the next step. So the table as Present left it is what that step corrects. */
static uint32_t s_sound[64][3];

void nf_replay_present(void)
{
    int i;

    for (i = 0; s_file && i < 64; i++) {
        s_sound[i][0] = MEM32(SOUND(i));
        s_sound[i][1] = MEM32(SOUND(i) + 0x28);
        s_sound[i][2] = MEM32(SOUND(i) + 0x3C);
    }
}

/* The end of sub_000E19C0 (0xE1A8D) again, with the recorded answers. */
static void replay_sounds(void)
{
    uint32_t i, flags, plays;

    for (i = 0; i < 64; i++) {
        flags = MEM32(SOUND(i) + 0x3C);
        plays = s_step[W_SOUNDS + i / 32] >> (i & 31) & 1;
        if ((flags >> 3 & 1) == plays)
            continue;
        if (plays) {
            if (!s_sound[i][1])
                continue;
            MEM32(SOUND(i)) = s_sound[i][0];
            MEM32(SOUND(i) + 0x28) = s_sound[i][1];
            flags |= 8 | (s_sound[i][2] & 0x40);
        } else {
            flags &= ~8u;
            if (!(flags & 0x20)) {
                flags &= ~0x40u;
                if (!(flags & 4))
                    MEM32(SOUND(i)) = MEM32(SOUND(i) + 0x28) = 0;
            }
        }
        MEM32(SOUND(i) + 0x3C) = flags;
    }
}

static uint32_t title_state(void)
{
    uint32_t depth = MEM16(0x17BFE8);
    return depth ? MEM32(0x17BFEC + depth * 4) & 0xFF : 0;
}

/* At the start of a logic step: -1 without a replay, 1 when the recorded step
 * had no picture, else 0. */
int nf_replay_step(void)
{
    static const struct { uint32_t at; int word; } k_start[] = {
        { 0x1F65B4, W_TIC }, { 0x1F65BC, W_TURNS }, { 0x1F65B8, W_CLOCK },
        { 0x18CDF8, W_RANDOM }, { 0x18CDFC, W_RANDOM + 1 },
    };
    static int on = -1, told = -1;
    uint32_t level = MEM32(0x1F658C), state = title_state();
    size_t i;
    int g, first = 0;

    if (on < 0) {
        const char *e = getenv("NF_REPLAY");
        if ((on = e && *e))
            replay_open(e);
    }
    if (!on)
        return -1;
    if (!is_group(s_g, level, state)) {
        for (g = s_g + 1; g < s_groups && !is_group(g, level, state); g++)
            ;
        if (g < s_groups) {
            if (s_left)
                fprintf(stderr, "[REPLAY] group %d left %u steps early\n", s_g + 1, s_left);
            s_g = g;
            s_at = s_group[g].at;
            s_left = s_group[g].steps;
            memcpy(s_step, s_group[g].before, sizeof s_step);
            first = 1;
        }
    }
    s_alone = !is_group(s_g, level, state) || !s_left;
    if (s_alone) {      /* longer than recorded: nobody touches the controllers */
        if (told != s_g)
            fprintf(stderr, "[REPLAY] %08X state %u: %s\n", level, state,
                    s_g + 1 < s_groups ? "nothing recorded from here" : "end of the recording");
        told = s_g;
        return 0;
    }
    get_step(&s_at, s_step);
    s_left--;
    replay_sounds();
    MEM32(MISSION_TIME) = s_step[W_TIME];
    if (first) {
        fprintf(stderr, "[REPLAY] group %d of %d: %08X state %u, %u steps\n", s_g + 1, s_groups,
                level, state, s_group[s_g].steps);
        for (i = 0; i < sizeof k_start / sizeof k_start[0]; i++)
            if (MEM32(k_start[i].at) != s_step[k_start[i].word]) {
                fprintf(stderr, "[REPLAY]   [%06X] %08X, recorded %08X\n", k_start[i].at,
                        MEM32(k_start[i].at), s_step[k_start[i].word]);
                MEM32(k_start[i].at) = s_step[k_start[i].word];
            }
    }
    return (s_step[W_STATE] & NO_PICTURE) != 0;
}

/* -- One step -- */

static int in_ram(uint32_t p)
{
    return (p >= 0x10000 && p < 0x04000000) || (p >= 0x80000000 && p < 0x84000000);
}

static void take(uint32_t *w, int no_picture)
{
    uint32_t i, k, o, a, n;

    memset(w, 0, WORDS * sizeof *w);
    w[W_LEVEL] = MEM32(0x1F658C);
    w[W_STATE] = title_state() | (no_picture ? NO_PICTURE : 0);
    w[W_TIC] = MEM32(0x1F65B4);
    w[W_TURNS] = MEM32(0x1F65BC);
    w[W_CLOCK] = MEM32(0x1F65B8);
    w[W_RANDOM] = MEM32(0x18CDF8);
    w[W_RANDOM + 1] = MEM32(0x18CDFC);
    for (i = 0; i < 64; i++)
        w[W_SOUNDS + i / 32] |= (MEM32(SOUND(i) + 0x3C) >> 3 & 1) << (i & 31);
    for (i = 0; i < 4; i++) {
        if (MEM32(PAD(i)))
            w[W_STATE] |= PLUGGED(i);
        for (k = 0; k < 5; k++)
            w[W_PADS + i * 5 + k] = MEM32(PAD(i) + PAD_READ + k * 4);
    }
    w[W_TIME] = MEM32(MISSION_TIME);
    w[W_SCENE] = MEM32(0x1F6678);
    w[W_MISSION] = MEM32(0x17E540);
    w[W_MISSION + 1] = MEM32(0x17E544);
    for (i = 0; i < 64; i++)
        w[W_EVENTS + i] = MEM32(0x1DF138 + i * 4);
    if ((w[W_STATE] & 0xFF) != 2 || !w[W_LEVEL] || w[W_LEVEL] == 0x07000048)
        return;
    o = MEM32(0x1F6654);
    if (in_ram(o)) {
        for (i = 0; i < 3; i++)
            w[W_PLAYER + i] = MEM32(o + 0x24 + i * 4);
        w[W_PLAYER + 3] = MEM32(o + 0x40);
        a = MEM32(0x1F661C);
        if (in_ram(a))
            w[W_PLAYER + 4] = MEM32(a + 0x12C);
        a = MEM32(o + 0xBC);
        if (in_ram(a))
            w[W_PLAYER + 5] = MEM32(a + 0x824);
    }
    for (o = MEM32(0x1DF34C), n = 0; in_ram(o) && n < 4096; o = MEM32(o + 0x14), n++)
        for (i = 0; i < 4; i++)
            w[W_OBJECTS] = (w[W_OBJECTS] ^ MEM32(o + (i < 3 ? 0x24 + i * 4 : 0x40))) * 16777619u;
}

/* Around sub_000DE720, which makes the players' commands from the controllers
 * sub_000E76A0 has just read: those of the replay in their place, then the
 * step written. */
void nf_record_step(int no_picture, void (*commands)(void))
{
    static int on = -1;
    uint32_t w[WORDS], handle[4], i, k;
    int replay = s_file != NULL;

    if (on < 0) {
        const char *e = getenv("NF_RECORD");
        on = 0;
        if (e && *e)
            record_open(e);
    }
    if (replay)
        for (i = 0; i < 4; i++) {
            handle[i] = MEM32(PAD(i));      /* the title only asks if it is 0 */
            MEM32(PAD(i)) = (s_step[W_STATE] & PLUGGED(i)) != 0;
            for (k = 0; k < 5; k++)
                MEM32(PAD(i) + PAD_READ + k * 4) = s_alone ? 0 : s_step[W_PADS + i * 5 + k];
        }
    if (s_recording) {
        take(w, no_picture);
        put_step(w);
    }
    commands();
    if (replay)
        for (i = 0; i < 4; i++)
            MEM32(PAD(i)) = handle[i];
}

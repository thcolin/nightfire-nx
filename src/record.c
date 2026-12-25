/* record.c -- a game recorded one logic step at a time, and played again. Off
 * without its variables:
 *
 *   NF_RECORD=<file>  writes <file>.000, or the first number not taken: one
 *                     for each start of either program, so a whole game is
 *                     recorded, driving missions and ways back included, and
 *                     nothing is overwritten by the next day
 *   NF_REPLAY=<file>  one of those: the controllers come from it. With
 *                     NF_RECORD too, the replay is recorded in its turn, and
 *                     tools/record.py says where the two part. It stops where
 *                     the title starts the other program: tools/replay.py goes
 *                     through a folder of them
 *
 * What the logic of default.xbe takes from outside:
 *   the controllers, read once a step (sub_0006CF50);
 *   which sounds have ended, asked at the end of each picture (sub_000E19C0):
 *   a guard ends his sentence before he goes on;
 *   whether the step had a picture (NF_CATCH_UP): the drawing takes random
 *   numbers, and marks what it saw for the logic;
 *   the time a mission took, which counts in its score (sub_000B05C0).
 * And that of Driving.xbe, second part of this file: the controllers, how many
 * tics of its clock each picture stands for, and which sounds have ended.
 * The rest follows, except that a load, a movie or a fade does not last as
 * many steps each time. So the steps are grouped by level and state of the
 * title (sub_0006ACA0's: 2 playing, 3 loading, 6 movie; one group for each
 * race of Driving.xbe), a replay goes from one group to the next with the
 * title, and each group starts from the counters and the random numbers it had.
 *
 * A replay needs the start the recording had: its launch page (tools/record.py
 * --page), its save folder, and the settings the title sees (language,
 * RECOMP_DISPLAY_ASPECT, NF_MODE, NF_PAL60). Not covered: the match clock of
 * the split screen, which follows the clock.
 *
 * File, little endian: "NFREC01\n" for default.xbe, "NFDRV01\n" for
 * Driving.xbe, words per step, size of the launch page, the page (the one the
 * other program or a test gave this start, 0 bytes without). Then one record
 * per step: how many words are not what the step before foretells, and for each
 * its number and its value (u8, u32). The three counters are foretold one up,
 * the others unchanged. A file cut short loses its last record. 4 to 8 MB an
 * hour on foot, 12 driving. */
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

#ifndef NIGHTFIRE_DRIVING

enum {
    W_LEVEL,                    /* level loaded, [0x1F658C] */
    W_STATE,                    /* state, NO_PICTURE, NO_MOVIE, 0x1000 << port: plugged in */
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
#define NO_PICTURE   0x100u
#define NO_MOVIE     0x200u     /* none plays; the first recordings do not say */
#define MOVIE        0x2AE288u  /* the one that plays (sub_000DCCD0), 0 once it has ended */
#define PAD(i)       (0x2FF49Cu + 0xA8u * (i))   /* sub_000E76A0: handle, */
#define PAD_READ     0x1Cu                       /* then what it made of the report */
#define SOUND(i)     (0x2AE8C0u + 0x40u * (i))   /* sub_000E19C0: DirectSound buffer, +0x28 */
                                                 /* its samples, +0x3C flags, 8: plays */
#define MISSION_TIME 0x278EA0u

static const char k_magic[] = "NFREC01\n";
/* What a group of steps starts from, the words above hold it. */
static const struct { uint32_t at; int word; } k_start[] = {
    { 0x1F65B4, W_TIC }, { 0x1F65BC, W_TURNS }, { 0x1F65B8, W_CLOCK },
    { 0x18CDF8, W_RANDOM }, { 0x18CDFC, W_RANDOM + 1 },
};

#else

enum {
    W_LEVEL,                    /* 0x09000000, which race of this start << 16, mission */
    W_STATE,                    /* 2, POLLED, MORE, 0x1000 << port: plugged in */
    W_TIC,                      /* [0x1E5204], the simulation's clock */
    W_TURNS,                    /* [0x24242C], the system tasks' */
    W_CLOCK,                    /* what the simulation has done of W_TIC */
    W_HALF,                     /* [0x1E5208], W_TIC / 2 */
    W_RANDOM,                   /* [0x1D187C] to [0x1D1890], sub_00108A50's */
    W_PADS = W_RANDOM + 6,      /* 4 ports, [0x241C50] + 0x90 i: sticks (floats), buttons */
    W_VOICES = W_PADS + 28,     /* which of the picture's 128 first sounds have ended */
    W_STREAMS = W_VOICES + 4,   /* music then speech: pieces left to play, piece asked for */
    W_STREAMED = W_STREAMS + 4, /* what became of it, 8 bytes each: ended, silent, loops */
    W_RACE = W_STREAMED + 4,    /* tics since the start, [0x234E34], and phase, [0x234E24] */
    W_MISSION = W_RACE + 2,     /* 3 won, 4 lost, health, armour, score; [0x244508] */
    W_PLAYER = W_MISSION + 5,   /* place of the left wheels, x y z each, then the speed */
    W_CARS = W_PLAYER + 7,      /* every car's wheels and speeds, hashed */
    WORDS
};
#define POLLED       0x100u
#define MORE         0x200u         /* not a turn: the sounds once more in the one before */
#define PAD(i)       (0x241C50u + 0x90u * (i))   /* sub_00108490: what it made of the report */
#define PAD_HANDLE   0x88u

static const char k_magic[] = "NFDRV01\n";
#define CLOCKS       4          /* of these, the first */
static const struct { uint32_t at; int word; } k_start[] = {
    { 0x1E5204, W_TIC }, { 0x24242C, W_TURNS }, { 0x242428, W_TURNS }, { 0x1E5208, W_HALF },
    { 0x1D187C, W_RANDOM }, { 0x1D1880, W_RANDOM + 1 }, { 0x1D1884, W_RANDOM + 2 },
    { 0x1D1888, W_RANDOM + 3 }, { 0x1D188C, W_RANDOM + 4 }, { 0x1D1890, W_RANDOM + 5 },
};

#endif
#define COUNTER(i)   ((i) >= W_TIC && (i) <= W_CLOCK)
#define PLUGGED(i)   (0x1000u << (i))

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

static void nf_record_flush(void)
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

/* The recorded step of this level and state into s_step: 0 when there is none
 * left, 2 for the first of its group. */
static int replay_next(uint32_t level, uint32_t state)
{
    static int told = -1;
    int g, first = 1;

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
            first = 2;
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
    return first;
}

static void group_start(void)
{
    size_t i;

    fprintf(stderr, "[REPLAY] group %d of %d: %08X state %u, %u steps\n", s_g + 1, s_groups,
            s_group[s_g].level, s_group[s_g].state, s_group[s_g].steps);
    for (i = 0; i < sizeof k_start / sizeof k_start[0]; i++)
        if (MEM32(k_start[i].at) != s_step[k_start[i].word]) {
            fprintf(stderr, "[REPLAY]   [%06X] %08X, recorded %08X\n", k_start[i].at,
                    MEM32(k_start[i].at), s_step[k_start[i].word]);
            MEM32(k_start[i].at) = s_step[k_start[i].word];
        }
}

static int in_ram(uint32_t p)
{
    return (p >= 0x10000 && p < 0x04000000) || (p >= 0x80000000 && p < 0x84000000);
}

#ifndef NIGHTFIRE_DRIVING

/* -- default.xbe -- */

#include "recomp_funcs.h"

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

/* The menus play movies too, in the same state as the rest: those before the
 * title, which START passes only while they play. One ends in a picture, when
 * the decoder has no more for the clock (sub_000DCDA0). */
static void replay_movie(void)
{
    static uint32_t last;
    static int told;            /* this recording says */

    if (MEM32(MOVIE))
        last = MEM32(MOVIE);
    told |= (s_step[W_STATE] & NO_MOVIE) != 0;
    if (!told || (s_step[W_STATE] & 0xFF) != 2)
        return;
    if (!(s_step[W_STATE] & NO_MOVIE)) {
        MEM32(MOVIE) = last;    /* ended early: the title waits for it all the same */
    } else if (MEM32(MOVIE)) {
        PUSH32(g_esp, 0x6CF50u);
        sub_000DCCC0();
    }
}

/* At the start of a logic step: -1 without a replay, 1 when the recorded step
 * had no picture, else 0. */
int nf_replay_step(void)
{
    static int on = -1;
    int step;

    if (on < 0) {
        const char *e = getenv("NF_REPLAY");
        if ((on = e && *e))
            replay_open(e);
    }
    if (!on)
        return -1;
    if (!(step = replay_next(MEM32(0x1F658C), title_state())))
        return 0;
    replay_sounds();
    replay_movie();
    MEM32(MISSION_TIME) = s_step[W_TIME];
    if (step == 2)
        group_start();
    return (s_step[W_STATE] & NO_PICTURE) != 0;
}

static void take(uint32_t *w, int no_picture)
{
    uint32_t i, k, o, a, n;

    memset(w, 0, WORDS * sizeof *w);
    w[W_LEVEL] = MEM32(0x1F658C);
    w[W_STATE] = title_state() | (no_picture ? NO_PICTURE : 0) | (MEM32(MOVIE) ? 0 : NO_MOVIE);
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

#else

/* -- Driving.xbe --
 *
 * It follows the clock. A timer counts 50 or 60 tics a second (sub_0010AE10,
 * in a thread of its own); the main loop (sub_0005AA80) runs the system tasks
 * whose time has come (sub_0010AC40: the controllers every other tic, the
 * sounds), then the simulation, once for each tic gone by, then one picture
 * (sub_0005BA80). So a step here is one turn of that loop that found something
 * to do. While recording, the timer's tics are handed to the title at the
 * start of a turn only, and written; a replay hands it the same, no sooner
 * than the timer counts them. Loads and movies, before and after the loop,
 * keep the timer as it is.
 *
 * The functions replaced here are reached through a pointer in guest memory,
 * and so by recomp_lookup_manual (manual_driving.c): none is, without
 * NF_RECORD or NF_REPLAY. */

#include "recomp_funcs.h"

#define TIMER      0x10AE10u
#define CALLBACK(i) (0x242404u + 4u * (i))      /* what it calls, sub_0010ACB0: */
#define COUNTS     0x5B9F0u                     /* the simulation's clock, among them */
#define PADS       0x516D0u
#define SOUNDS     0x4EAA0u     /* virtual: all the sounds' turn, once a picture */
#define STREAM     0x122580u    /* virtual: a streamed sound's in it */
#define TURN       0x10AC41u    /* the task added here; no function of the title starts there */
#define TASK(i)    (0x2421C8u + 0x10u * (i))    /* sub_0010AA50: function, period, next time, running */
#define MAIN_LOOP  0x5AE9Du     /* sub_0010AC40's return address in it */
#define MOVIE      0x130A6Eu    /* and in a movie's, sub_001308A0 */
#define PHASE      0x234E24u    /* 0 playing, 3 paused, 2 the main loop ends */
#define CLOCK      0x1E5204u
#define TASK_CLOCK 0x24242Cu

static pthread_mutex_t s_clock = PTHREAD_MUTEX_INITIALIZER;
static int s_on, s_held, s_tics, s_silence;     /* tics counted: not handed over, since the last turn */
static int s_in_step;
static uint32_t s_sounds, s_voice;              /* turns of the sounds in this step, sounds asked about */
static uint32_t s_words[WORDS];

/* The clocks, one tic later: sub_0010AE10's two and sub_0005B9F0's. */
static void tic(void)
{
    MEM32(0x242428)++;
    MEM32(TASK_CLOCK)++;
    MEM32(0x1E5208) += ++MEM32(CLOCK) % 2 == 0;
}

/* sub_0010AE10, in its own thread. What else the tic wakes is woken as ever:
 * the thread of the rumble hangs in XPP when it runs right beside the main
 * thread's reading of the controllers. */
static void timer(void)
{
    recomp_func_t other;
    int held, i;

    pthread_mutex_lock(&s_clock);
    if (s_held && ++s_silence > 100) {  /* two seconds in one turn: it waits for the clock */
        fprintf(stderr, "[RECORD] turn of tic %u: the clock let go\n", MEM32(CLOCK));
        s_held = 0;
    }
    held = s_held;
    if (held)
        s_tics++;
    else
        sub_0010AE10();
    pthread_mutex_unlock(&s_clock);
    if (!held)
        return;
    for (i = 0; i < 8; i++)
        if (MEM32(CALLBACK(i)) && MEM32(CALLBACK(i)) != COUNTS
                && (other = recomp_lookup(MEM32(CALLBACK(i)))) != NULL) {
            PUSH32(g_esp, 0x10AE38u);
            other();
        }
    g_esp += 4 + 0x14;
}

static void take(uint32_t *w)
{
    static uint32_t race, last;
    uint32_t i, k, o, car;

    memset(w, 0, WORDS * sizeof *w);
    if (MEM32(0x234E34) < last)
        race++;
    last = MEM32(0x234E34);
    w[W_LEVEL] = 0x09000000 | race << 16 | (MEM32(0x244504) & 0xFFFF);
    w[W_STATE] = 2;
    for (i = 0; i < sizeof k_start / sizeof k_start[0]; i++)
        w[k_start[i].word] = MEM32(k_start[i].at);
    o = MEM32(0x1E520C);
    if (in_ram(o))
        w[W_CLOCK] = MEM32(o + 0x14);
    w[W_RACE] = last;
    w[W_RACE + 1] = MEM32(PHASE);
    o = MEM32(0x239220);
    if (in_ram(o)) {
        w[W_MISSION] = MEM32(o + 0x474);
        w[W_MISSION + 1] = MEM32(o + 0x49C);
        w[W_MISSION + 2] = MEM32(o + 0x4A4);
        w[W_MISSION + 3] = MEM32(o + 0x4E8);
    }
    w[W_MISSION + 4] = MEM32(0x244508);
    for (o = MEM32(0x234E40), i = 0; in_ram(o) && i < 64 && o < MEM32(0x234E44); o += 4, i++) {
        car = MEM32(o);
        if (!in_ram(car))
            continue;
        for (k = 0x19C; k <= 0x28C; k += 4)
            w[W_CARS] = (w[W_CARS] ^ MEM32(car + k)) * 16777619u;
        for (k = 0; i == 0 && k < 3; k++) {
            w[W_PLAYER + k] = MEM32(car + 0x1D0 + k * 4);
            w[W_PLAYER + 3 + k] = MEM32(car + 0x1F0 + k * 4);
        }
        if (i == 0)
            w[W_PLAYER + 6] = MEM32(car + 0x288);
    }
}

static uint32_t task(uint32_t function)
{
    uint32_t i;

    for (i = 0; i < 16; i++)
        if (MEM32(TASK(i)) == function)
            return TASK(i);
    return 0;
}

static void step_end(void)
{
    if (s_in_step && s_recording)
        put_step(s_words);
    s_in_step = 0;
}

/* The first of the system tasks, at each turn: hands the clock over. */
static void turn(void)
{
    static int next;            /* replay_next's answer, for a step not begun yet */
    uint32_t pads = task(PADS), o = MEM32(0x1E520C), w[WORDS], i;
    uint32_t caller = MEM32(g_esp + 0x18);
    int tics, enters, main_loop = caller == MAIN_LOOP;
    int runs = in_ram(o) && MEM8(o + 0x1D);     /* a scene passed with A: this turn ends it, clock or not */

    g_eax = 0;
    g_esp += 4;
    pthread_mutex_lock(&s_clock);
    s_silence = 0;
    /* A turn that waits for a file runs the tasks too (sub_0014BE60,
     * sub_0010C860). Its clock stands, so none is due: the controllers read
     * there would be in no step. */
    if (!main_loop && s_held && caller != MOVIE && MEM32(PHASE) != 2) {
        pthread_mutex_unlock(&s_clock);
        return;
    }
    step_end();
    enters = main_loop && !s_held;      /* what the clock did before is still to be simulated */
    if (!main_loop || enters) {
        for (; s_held && s_tics; s_tics--)
            tic();
        s_tics = 0;
        s_held = main_loop;
    }
    tics = s_tics;
    if (main_loop && s_file) {
        if (!next) {
            take(w);
            do
                next = replay_next(w[W_LEVEL], 2);
            while (next && (s_step[W_STATE] & MORE));
        }
        if (next == 2 || (next && enters)) {    /* the load took another time: every date moves */
            for (i = 0; i < 16; i++)
                MEM32(TASK(i) + 8) += s_step[W_TURNS] - MEM32(TASK_CLOCK);
            if (next == 2)
                group_start();
            for (i = 0; i < CLOCKS; i++)
                MEM32(k_start[i].at) = s_step[k_start[i].word];
            if (in_ram(o))
                MEM32(o + 0x14) = s_step[W_CLOCK];
            tics = s_tics = 0;
        } else if (next) {
            tics = (int)(s_step[W_TIC] - MEM32(CLOCK));
        }
        if (tics > s_tics && !runs)
            main_loop = 0;      /* not yet */
    }
    if (main_loop && (tics || enters || runs || next || (pads && MEM32(pads + 8) <= MEM32(TASK_CLOCK)))) {
        s_tics -= tics;
        while (tics-- > 0)
            tic();
        if (next && pads)
            MEM32(pads + 8) = MEM32(TASK_CLOCK) + !(s_step[W_STATE] & POLLED);
        next = 0;
        s_sounds = 0;
        take(s_words);
        s_in_step = 1;
    }
    pthread_mutex_unlock(&s_clock);
    g_eax = 0;
}

/* sub_000516D0 again, with the controllers of the replay in place of those
 * sub_00108490 has just read. */
static void pads(void)
{
    uint32_t input, handle[4], i, k;

    PUSH32(g_esp, 0x516D6u);
    sub_00051580();
    input = g_eax;
    if (MEM8(input)) {
        PUSH32(g_esp, 0x516E2u);
        sub_00108490();
        for (i = 0; i < 4; i++) {
            handle[i] = MEM32(PAD(i) + PAD_HANDLE);
            if (s_file) {       /* only asked if it is 0 */
                MEM32(PAD(i) + PAD_HANDLE) = s_in_step && !s_alone && (s_step[W_STATE] & PLUGGED(i));
                for (k = 0; k < 7; k++)
                    MEM32(PAD(i) + k * 4) = s_in_step && !s_alone ? s_step[W_PADS + i * 7 + k] : 0;
            }
            if (MEM32(PAD(i) + PAD_HANDLE))
                s_words[W_STATE] |= PLUGGED(i);
            for (k = 0; k < 7; k++)
                s_words[W_PADS + i * 7 + k] = MEM32(PAD(i) + k * 4);
        }
        s_words[W_STATE] |= POLLED;
        PUSH32(g_esp, 0x516E7u);
        sub_0010A6C0();
        MEM32(input + 0x94) = g_eax;
        g_ecx = input;
        PUSH32(g_esp, 0x516F4u);
        sub_00050EE0();
        if (!MEM8(input + 0x91)) {
            g_ecx = input;
            PUSH32(g_esp, 0x51705u);
            sub_00051650();
        }
        for (i = 0; i < 4; i++)
            MEM32(PAD(i) + PAD_HANDLE) = handle[i];
    }
    g_eax = 0;
    g_esp += 4;
}

/* What the title asks its sound library, at each turn of the sounds: for each sound that
 * plays, whether it has ended (sub_00123A30); for the music and for the speech,
 * how many pieces of the stream are left, and the number of the one it adds
 * (sub_00122580). The answers follow the clock. The end of a sentence opens the
 * menu after a mission (sub_000DF2E0), and each end frees blocks the simulation
 * then takes: at other addresses, two cars that touch are not solved in the
 * same order. The music has its bus, "Music"; the speech goes from one to the
 * other of "Speech", "NIS" and "Ambience". */
static uint32_t s_stream;       /* the words of the one that runs, or 0 */

#ifndef __APPLE__       /* its linker has no --wrap */
/* The linker puts __wrap_ in place of these of the library (CMakeLists.txt):
 * the title calls them straight, no pointer to answer for. */
void __real_sub_0013CC00(void);
void __real_sub_0013C740(void);
void __real_sub_0013C160(void);

/* A piece the recording had played is freed as soon as the title hears of it:
 * the library must be done with it here too. */
static void wait_played(uint32_t handle, uint32_t left)
{
    uint32_t report, now;
    int ms;

    for (ms = 0; ms < 5000; ms++) {
        PUSH32(g_esp, 0x1227D8u);
        sub_0013B950();                 /* the library's lock */
        g_esp -= 12;
        report = g_esp;
        PUSH32(g_esp, report);
        PUSH32(g_esp, handle);
        PUSH32(g_esp, 0x12282Eu);
        __real_sub_0013C740();
        now = MEM32(report);
        g_esp += 8 + 12;
        PUSH32(g_esp, 0x12284Bu);
        sub_0013B970();
        if (now <= left)
            return;
        usleep(1000);
    }
    fprintf(stderr, "[REPLAY] tic %u: a stream keeps %u pieces, recorded %u\n", MEM32(CLOCK), now, left);
}
#else
#define wait_played(handle, left) ((void)0)
#endif

/* A scene passed with A is run to its end in one turn, the sounds every fourth
 * tic: a record for each. */
static void sounds(void)
{
    uint32_t w[WORDS];
    size_t at = s_at;

    if (s_in_step && s_sounds++) {
        if (s_recording)
            put_step(s_words);
        take(s_words);
        s_words[W_STATE] |= MORE;
        if (s_file && !s_alone) {
            memcpy(w, s_step, sizeof w);
            if (s_left && get_step(&at, w) && (w[W_STATE] & MORE)) {
                memcpy(s_step, w, sizeof w);
                s_at = at;
                s_left--;
            } else {
                s_alone = 1;
            }
        }
    }
    s_voice = 0;
    sub_0004EAA0();
}

static void stream(void)
{
    uint32_t sound = g_ecx, bus = MEM32(sound + 0x94), at = MEM32(sound + 0xC0), speech, w;

    if (!s_in_step || !in_ram(bus) || !in_ram(at)) {
        sub_00122580();
        return;
    }
    speech = (MEM8(bus + 0x30) | 0x20) != 'm';
    s_stream = W_STREAMS + 2 * speech;
    if (s_file && !s_alone && (int32_t)MEM32(at + 0x44) >= 0)
        wait_played(MEM32(at + 0x44), s_step[s_stream]);
    g_ecx = sound;
    sub_00122580();
    s_stream = 0;
    w = W_STREAMED + 2 * speech;
    s_words[w] = MEM32(at + 0x5C);
    s_words[w + 1] = MEM16(at + 0x60);
}

#ifndef __APPLE__
void __wrap_sub_0013CC00(void)          /* (sound): 1 when it has ended */
{
    uint32_t w = W_VOICES + s_voice / 32, bit = 1u << s_voice % 32;
    int asked = MEM32(g_esp) == 0x123B48u;      /* the library asks itself too */

    __real_sub_0013CC00();
    if (!asked || !s_in_step || s_voice == 128)
        return;
    s_voice++;
    if (s_file && !s_alone)
        g_eax = (s_step[w] & bit) != 0;
    if (g_eax)
        s_words[w] |= bit;
}

void __wrap_sub_0013C740(void)          /* (stream, report): pieces left first */
{
    uint32_t report = MEM32(g_esp + 8);

    __real_sub_0013C740();
    if (!s_stream)
        return;
    if (s_file && !s_alone)
        MEM32(report) = s_step[s_stream];
    s_words[s_stream] = MEM32(report);
}

void __wrap_sub_0013C160(void)          /* plays one more: its number, or an error */
{
    __real_sub_0013C160();
    if (!s_stream)
        return;
    if (s_file && !s_alone && s_step[s_stream + 1])
        g_eax = s_step[s_stream + 1];
    s_words[s_stream + 1] = g_eax;
}
#endif

/* In place of the title's function at va, or 0. */
void (*nf_record_hook(uint32_t va))(void)
{
    if (!s_on)
        return NULL;
    return va == TIMER ? timer : va == PADS ? pads : va == TURN ? turn
            : va == SOUNDS ? sounds : va == STREAM ? stream : NULL;
}

/* Before the title's tasks and loop. */
void nf_record_start(void)
{
    const char *play = getenv("NF_REPLAY"), *record = getenv("NF_RECORD");
    uint32_t i;

    if (s_on || !((play && *play) || (record && *record)))
        return;
    if (play && *play)
        replay_open(play);
    if (record && *record)
        record_open(record);
#ifdef __APPLE__
    fprintf(stderr, "[RECORD] the end of the sounds is not recorded here\n");
#endif
    if (MEM32(TASK(0))) {       /* first of all: the others see the clock it sets */
        for (i = 1; i < 15 && MEM32(TASK(i)); i++)
            ;
        for (int k = 0; k < 4; k++)
            MEM32(TASK(i) + k * 4) = MEM32(TASK(0) + k * 4);
    }
    MEM32(TASK(0) + 4) = MEM32(TASK(0) + 8) = MEM32(TASK(0) + 12) = 0;  /* always due */
    MEM32(TASK(0)) = TURN;
    s_on = 1;
}

#endif

/* The title asks for the other program. A replay stops there: the start that
 * follows is another recording. */
void nf_record_end(void)
{
#ifdef NIGHTFIRE_DRIVING
    step_end();
#endif
    nf_record_flush();
    if (s_file) {
        fprintf(stderr, "[REPLAY] the title starts the other program: end of this replay\n");
        fflush(NULL);
        _exit(0);
    }
}

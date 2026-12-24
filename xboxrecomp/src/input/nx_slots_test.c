/* nx_slots_test.c -- nx_slots.h: the 32 combinations outside a match, what
 * happens to the places during one, checked and printed.
 *   cc -Wall -Wextra -o /tmp/nx_slots xboxrecomp/src/input/nx_slots_test.c && /tmp/nx_slots */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "nx_slots.h"

enum { H = 1, N1 = 2, N2 = 4, N3 = 8, N4 = 16 };

static unsigned g_play, g_own[NX_PADS];

/* A match starts with the players the menus left. */
static void match(const char *what, unsigned play, unsigned on)
{
    printf("%s\n", what);
    g_play = play;
    nx_players(on, g_own);
}

/* The slots `on` hold a controller now: who has what. */
static void now(unsigned on, unsigned p1, unsigned p2, unsigned p3, unsigned p4)
{
    unsigned mask[NX_PADS];

    nx_match_players(on, g_play, g_own, mask);
    printf("  on %2u: %u %u %u %u\n", on, mask[0], mask[1], mask[2], mask[3]);
    fflush(stdout);
    assert(mask[0] == p1 && mask[1] == p2 && mask[2] == p3 && mask[3] == p4);
}

static void events(void)
{
    unsigned mask[NX_PADS];

    match("two players, No1 off and on", 3, N1|N2);
    now(N2, 0, N2, 0, 0);
    now(N1|N2, N1, N2, 0, 0);
    match("three players, No1 off and on", 7, N1|N2|N3);
    now(N2|N3, 0, N2, N3, 0);
    now(N1|N2|N3, N1, N2, N3, 0);
    match("four players, No1 off and on", 15, N1|N2|N3|N4);
    now(N2|N3|N4, 0, N2, N3, N4);
    now(N1|N2|N3|N4, N1, N2, N3, N4);

    match("two off, back in the other order", 7, N1|N2|N3);
    now(N2|N3, 0, N2, N3, 0);
    now(N3, 0, 0, N3, 0);
    now(N2|N3, 0, N2, N3, 0);
    now(N1|N2|N3, N1, N2, N3, 0);

    match("handheld and No1; docked, the Joy-Cons come back as No2, then to the rails", 3, H|N1);
    now(N1, 0, N1, 0, 0);
    now(N1|N2, N2, N1, 0, 0);
    now(N1, 0, N1, 0, 0);
    now(H|N1, H, N1, 0, 0);
    match("No1 and No2; No2's Joy-Cons go to the rails, and it comes back", 3, N1|N2);
    now(N1, N1, 0, 0, 0);
    now(H|N1, N1, H, 0, 0);
    now(H|N1|N2, N1, H|N2, 0, 0);

    match("No3 joins a match of two: it takes no place, even one that empties", 3, N1|N2);
    now(N1|N2|N3, N1, N2, N3, 0);
    now(N2|N3, 0, N2, N3, 0);
    now(N1|N2|N3, N1, N2, N3, 0);
    now(N2|N3, 0, N2, N3, 0);
    now(N2, 0, N2, 0, 0);
    now(N1|N2, N1, N2, 0, 0);                   /* No3 turned off and on */
    match("a controller nobody plays with goes off: the rails still go to No1", 1, N1|N2);
    now(N1, N1, 0, 0, 0);
    now(H|N1, H|N1, 0, 0, 0);

    match("one player on No1, handheld arrives, No1 goes off", 1, N1);
    now(H|N1, H|N1, 0, 0, 0);
    now(H, H, 0, 0, 0);
    match("one player handheld, No1 on beside; docked", 1, H|N1);
    now(H|N1, H|N1, 0, 0, 0);
    now(N1, N1, 0, 0, 0);
    match("one player on No1, No2 on beside takes over, No1 comes back", 1, N1|N2);
    now(N1|N2, N1, N2, 0, 0);
    now(N2, N2, 0, 0, 0);
    now(N1|N2, N1|N2, 0, 0, 0);
    now(0, 0, 0, 0, 0);
    now(H, H, 0, 0, 0);

    match("players on ports 1 and 3; No2 off, then No3, which comes back as No2", 5, N1|N2|N3);
    now(N1|N3, N1, 0, N3, 0);
    now(N1, N1, 0, 0, 0);
    now(N1|N2, N1, 0, N2, 0);
    match("four places taken, a fifth controller waits", 15, H|N1|N3|N4);
    now(H|N1|N2|N3|N4, H, N1, N3, N4);
    now(N1|N2|N3|N4, N2, N1, N3, N4);

    match("the menus with one controller less", 3, N1|N2);
    now(N2, 0, N2, 0, 0);
    nx_players(N2, mask);
    assert(mask[0] == N2 && !mask[1]);
}

/* Any places, any controllers: nobody loses a slot, no slot has two players,
 * and one is left out only when every port has a controller. */
static void every_match(void)
{
    unsigned play, on, code, c;
    int i, p;

    for (play = 1; play < 16; play++)
        for (on = 0; on < 32; on++)
            for (code = 0; code < 3125; code++) {
                unsigned was[NX_PADS] = {0}, own[NX_PADS], mask[NX_PADS], all = 0;

                for (i = 0, c = code; i < NX_SRCS; i++, c /= 5)
                    if (c % 5)
                        was[c % 5 - 1] |= 1u << i;
                for (p = 0; p < NX_PADS; p++)
                    own[p] = was[p];
                nx_match_players(on, play, own, mask);
                for (p = 0; p < NX_PADS; p++) {
                    if (play & (1u << p))
                        assert((own[p] & was[p]) == was[p]);
                    assert(mask[p] == (own[p] & on));
                    assert(!(all & own[p]));
                    all |= own[p];
                }
                for (p = 0; p < NX_PADS; p++)
                    assert(!(on & ~all) || mask[p]);
            }
}

int main(void)
{
    /* handheld, No1 and No2 alone: the rule of the two-player version. */
    static const unsigned two[8][2] = {
        {0, 0}, {1, 0}, {2, 0}, {1, 2}, {4, 0}, {1, 4}, {2, 4}, {3, 4},
    };
    static const char *const name[NX_SRCS] = { "handheld", "No1", "No2", "No3", "No4" };
    unsigned on;
    int i, p;

    for (on = 0; on < 1u << NX_SRCS; on++) {
        unsigned mask[NX_PADS], want[NX_PADS] = {0}, all = 0;
        int n = 0;

        /* No3 and No4 are one more player each, after those, with no gap. */
        while (n < 2 && two[on & 7u][n]) {
            want[n] = two[on & 7u][n];
            n++;
        }
        for (i = 3; i < NX_SRCS; i++)
            if (on & (1u << i))
                want[n++] = 1u << i;

        nx_players(on, mask);
        printf("| %2u |", on);
        for (p = 0; p < NX_PADS; p++) {
            for (i = 0; i < NX_SRCS; i++)
                if (mask[p] & (1u << i))
                    printf(" %s", name[i]);
            printf(" |");
        }
        printf("\n");
        fflush(stdout);
        for (p = 0; p < NX_PADS; p++) {
            assert(mask[p] == want[p]);
            assert(!(all & mask[p]));                   /* one player per slot */
            assert(!mask[p] || p == 0 || mask[p - 1]);  /* no gap */
            all |= mask[p];
        }
        assert(all == on);                              /* no pad ignored */
    }
    events();
    every_match();
    return 0;
}

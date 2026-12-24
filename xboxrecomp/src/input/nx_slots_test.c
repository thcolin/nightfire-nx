/* nx_slots_test.c -- the 32 combinations of nx_slots.h, checked and printed.
 *   cc -Wall -Wextra -o /tmp/nx_slots xboxrecomp/src/input/nx_slots_test.c && /tmp/nx_slots */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "nx_slots.h"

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
    return 0;
}

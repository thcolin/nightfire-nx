/* nx_slots.h -- which of Horizon's controller slots make up each player (the
 * rule is told in xinput_nx.c). No <switch.h>, so that nx_slots_test.c runs it
 * on a PC. */
#ifndef NX_SLOTS_H
#define NX_SLOTS_H

#define NX_PADS 4   /* players */
#define NX_SRCS 5   /* slots, bit n of a mask: handheld, No1, No2, No3, No4 */

/* `on`: the slots that hold a controller. mask[p]: those of player p + 1, 0
 * when there is no such player. */
static inline void nx_players(unsigned on, unsigned mask[NX_PADS])
{
    unsigned first = on & 3u;           /* handheld and No1 */
    int n = 0, i;

    for (i = 0; i < NX_PADS; i++)
        mask[i] = 0;
    if (first == 3u && !(on & 4u)) {    /* No2 empty: two players */
        mask[n++] = 1u;
        mask[n++] = 2u;
    } else if (first) {
        mask[n++] = first;
    }
    for (i = 2; i < NX_SRCS; i++)
        if (on & (1u << i))
            mask[n++] = 1u << i;
}

#endif

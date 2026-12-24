/* nx_slots.h -- which of Horizon's controller slots make up each player (the
 * rule is told in xinput_nx.c). No <switch.h>, so that nx_slots_test.c runs it
 * on a PC. */
#ifndef NX_SLOTS_H
#define NX_SLOTS_H

#define NX_PADS 4   /* players */
#define NX_SRCS 5   /* slots, bit n of a mask: handheld, No1, No2, No3, No4 */

/* Outside a match. `on`: the slots that hold a controller. mask[p]: those of
 * player p + 1, 0 when there is no such player. */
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

/* During a match, where each player keeps his place. `play`: the ports of its
 * players. own[p]: the slots of player p + 1, kept from one call to the next
 * and first filled by nx_players. A player none of whose slots is on has
 * mask[p] = 0; his slots stay his. A slot that is nobody's goes to the first
 * player without a controller, on top of his own; or, handheld and No1, to
 * whoever has the other one; or to a port nobody plays, until it goes off.
 * From there it replaces no controller that goes off later, or the game would
 * not ask for that one -- except in a match with a single player. */
static inline void nx_match_players(unsigned on, unsigned play,
                                    unsigned own[NX_PADS], unsigned mask[NX_PADS])
{
    int alone = !(play & (play - 1u));
    unsigned taken = 0;
    int i, p;

    for (p = 0; p < NX_PADS; p++) {
        if (!(play & (1u << p)))
            own[p] &= alone ? 0 : on;
        mask[p] = own[p] & on;
        taken |= own[p];
    }
    for (i = 0; i < NX_SRCS; i++) {
        unsigned slot = 1u << i, other = i < 2 ? 3u : 0;

        if (!(on & slot) || (taken & slot))
            continue;
        for (p = 0; p < NX_PADS && (!(play & (1u << p)) || mask[p]); p++)
            ;
        if (p == NX_PADS)
            for (p = 0; p < NX_PADS && !(own[p] & other); p++)
                ;
        if (p == NX_PADS)
            for (p = 0; p < NX_PADS && ((play & (1u << p)) || own[p]); p++)
                ;
        if (p == NX_PADS)
            continue;
        own[p] |= slot;
        mask[p] |= slot;
    }
}

#endif

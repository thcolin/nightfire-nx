/* xinput_nx.h -- Switch pad reader (see xinput_nx.c). Plain C types only. */
#ifndef XINPUT_NX_H
#define XINPUT_NX_H

#include <stdint.h>

/* Indices into the Xbox analog-button array (XBOX_BUTTON_* order). */
enum { NX_XBOX_A, NX_XBOX_B, NX_XBOX_X, NX_XBOX_Y,
       NX_XBOX_BLACK, NX_XBOX_WHITE, NX_XBOX_LT, NX_XBOX_RT };

/* Fill the Xbox digital mask, the eight analog buttons and the four stick
 * axes (LX, LY, RX, RY) for `port`. Returns 0 when nothing is connected. */
int xbox_nx_pad_read(unsigned port, uint16_t *digital, uint8_t analog[8],
                     int16_t thumbs[4]);

/* Whether `port`'s player has a controller now. */
int xbox_nx_pad_connected(unsigned port);

/* The ports of the players of the match being played, bit 0 for port 0; 0
 * outside a match. Its players keep their ports (see xinput_nx.c). */
void xbox_nx_pads_hold(unsigned ports);

/* Rumble on `port`'s controller: Xbox motor speeds, 0..65535 (left is the
 * heavy low-frequency motor). RECOMP_RUMBLE=0 turns it off. */
void xbox_nx_pad_rumble(unsigned port, uint16_t left, uint16_t right);

#endif

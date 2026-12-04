/* In-picture overlay of the SDL window (fb_present_sdl.c): a frame-rate
 * counter and a small menu a title can add rows to. */
#ifndef XBOX_OVERLAY_H
#define XBOX_OVERLAY_H

#include <stddef.h>

/* Menu buttons, edges since the last call (bits). */
#define OVL_TOGGLE 0x01u    /* open or close the menu */
#define OVL_UP     0x02u
#define OVL_DOWN   0x04u
#define OVL_LEFT   0x08u
#define OVL_RIGHT  0x10u
#define OVL_OK     0x20u
#define OVL_BACK   0x40u

/* A row: its value written by get, changed by set (dir -1 or +1). */
void xbox_OverlayAddRow(const char *label, void (*get)(char *val, size_t n),
                        void (*set)(int dir));
int  xbox_OverlayMenuOpen(void);
void xbox_OverlayInput(unsigned edges);

#ifdef SDL_h_
/* Draws over the 640x480 logical picture; fps is frames shown per second. */
void xbox_OverlayDraw(SDL_Renderer *ren, double fps);
#endif

#endif

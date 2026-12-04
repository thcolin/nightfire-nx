/* In-picture overlay of the SDL window: the frame-rate counter at the top and,
 * on demand, a small menu of rows the title registers (overlay.h).
 *
 * Drawn with SDL_RenderFillRect from a 3x5 pixel font, in the window's 640x480
 * logical space, after the game's picture: nothing of the game's memory or
 * of its render path is touched. Everything here runs on the window's thread
 * except xbox_OverlayAddRow (boot) and xbox_OverlayMenuOpen (input threads),
 * which only read an int.
 *
 * RECOMP_FPS_OVERLAY=0 starts with the counter hidden; the menu's first row
 * switches it.
 */
#if !defined(_WIN32)

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "overlay.h"

#define ROWS_MAX 8

typedef struct {
    const char *label;
    void (*get)(char *val, size_t n);
    void (*set)(int dir);
} Row;

static Row s_rows[ROWS_MAX];
static int s_nrows;
static volatile int s_open;
static int s_sel;
static int s_fps_on = -1;

/* 3x5 glyphs, rows top to bottom, 3 bits each (bit 2 the left column). */
static const unsigned short *glyph(char c)
{
    static const unsigned short digit[10][5] = {
        {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},
        {7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7},
    };
    static const unsigned short alpha[26][5] = {
        {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6},{7,4,6,4,7},
        {7,4,6,4,4},{3,4,5,5,3},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,2},
        {5,5,6,5,5},{4,4,4,4,7},{5,7,7,5,5},{6,5,5,5,5},{2,5,5,5,2},
        {6,5,6,4,4},{2,5,5,6,3},{6,5,6,5,5},{3,4,2,1,6},{7,2,2,2,2},
        {5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},{5,5,2,2,2},
        {7,1,2,4,7},
    };
    static const unsigned short dot[5] = {0,0,0,0,2}, colon[5] = {0,2,0,2,0},
                                slash[5] = {1,1,2,4,4}, dash[5] = {0,0,7,0,0},
                                gt[5] = {4,2,1,2,4}, space[5] = {0,0,0,0,0};
    if (c >= '0' && c <= '9') return digit[c - '0'];
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c >= 'A' && c <= 'Z') return alpha[c - 'A'];
    switch (c) {
    case '.': return dot;
    case ':': return colon;
    case '/': return slash;
    case '-': return dash;
    case '>': return gt;
    default:  return space;
    }
}

/* Text at (x, y), px logical pixels per font pixel, with a dark backing. */
static int text_w(const char *s, int px) { return (int)strlen(s) * 4 * px - px; }

static void draw_text(SDL_Renderer *ren, int x, int y, int px, const char *s,
                      Uint8 r, Uint8 g, Uint8 b)
{
    SDL_Rect bg = { x - px, y - px, text_w(s, px) + 2 * px, 7 * px };
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 170);
    SDL_RenderFillRect(ren, &bg);
    SDL_SetRenderDrawColor(ren, r, g, b, 255);
    for (; *s; s++, x += 4 * px) {
        const unsigned short *gl = glyph(*s);
        int row, col;
        for (row = 0; row < 5; row++)
            for (col = 0; col < 3; col++)
                if (gl[row] & (4 >> col)) {
                    SDL_Rect d = { x + col * px, y + row * px, px, px };
                    SDL_RenderFillRect(ren, &d);
                }
    }
}

static void fps_get(char *val, size_t n)
{
    snprintf(val, n, "%s", s_fps_on ? "ON" : "OFF");
}

static void fps_set(int dir)
{
    (void)dir;
    s_fps_on = !s_fps_on;
}

/* The counter's own row comes first. */
static void ensure_rows(void)
{
    if (s_nrows == 0) {
        s_rows[0].label = "FRAME RATE";
        s_rows[0].get = fps_get;
        s_rows[0].set = fps_set;
        s_nrows = 1;
    }
}

void xbox_OverlayAddRow(const char *label, void (*get)(char *val, size_t n),
                        void (*set)(int dir))
{
    ensure_rows();
    if (s_nrows < ROWS_MAX) {
        s_rows[s_nrows].label = label;
        s_rows[s_nrows].get = get;
        s_rows[s_nrows].set = set;
        s_nrows++;
    }
}

int xbox_OverlayMenuOpen(void)
{
    return s_open;
}

void xbox_OverlayInput(unsigned edges)
{
    ensure_rows();
    if (edges & OVL_TOGGLE) {
        s_open = !s_open;
        return;
    }
    if (!s_open)
        return;
    if (edges & OVL_BACK)
        s_open = 0;
    if (edges & OVL_UP)
        s_sel = (s_sel + s_nrows - 1) % s_nrows;
    if (edges & OVL_DOWN)
        s_sel = (s_sel + 1) % s_nrows;
    if ((edges & (OVL_OK | OVL_RIGHT)) && s_rows[s_sel].set)
        s_rows[s_sel].set(+1);
    if ((edges & OVL_LEFT) && s_rows[s_sel].set)
        s_rows[s_sel].set(-1);
}

void xbox_OverlayDraw(SDL_Renderer *ren, double fps)
{
    if (s_fps_on < 0) {
        const char *e = getenv("RECOMP_FPS_OVERLAY");
        s_fps_on = !(e && *e == '0');
    }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    if (s_fps_on) {
        char t[24];
        snprintf(t, sizeof t, "FPS %.0f", fps);
        draw_text(ren, 320 - text_w(t, 2) / 2, 8, 2, t, 255, 255, 255);
    }
    if (s_open) {
        int i, y = 120;
        ensure_rows();
        draw_text(ren, 200, y, 2, "MENU  MINUS: CLOSE", 255, 200, 80);
        y += 24;
        for (i = 0; i < s_nrows; i++, y += 18) {
            char val[32] = "", line[64];
            if (s_rows[i].get)
                s_rows[i].get(val, sizeof val);
            snprintf(line, sizeof line, "%s%s %s", i == s_sel ? ">" : " ",
                     s_rows[i].label, val);
            draw_text(ren, 200, y, 2, line,
                      i == s_sel ? 255 : 200, i == s_sel ? 255 : 200,
                      i == s_sel ? 120 : 200);
        }
    }
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
}

#endif

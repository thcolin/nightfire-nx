/* The main game's HUD on a 16:9 picture (RECOMP_DISPLAY_ASPECT=16:9).
 *
 * For a widescreen TV the title draws its world for 16:9 and its HUD for 4:3
 * all the same, both on the 640x480 surface that is stretched to 16:9. Each
 * HUD element is squeezed across by 3/4 first, about the point of it that
 * keeps its place in its player's view: the view's centre when it is centred
 * there (the crosshair, a message, the scope), the side it is laid out from
 * (the health, the radar, the ammunition), else its own centre (a name over a
 * player's head). What reaches both sides of the view, or one from top to
 * bottom (a fade, the scope's black sides), keeps its edges.
 *
 * One draw holds quads of several elements, of several players at that, and
 * one element takes several draws. So the quads are put back into runs (a line
 * of text, a gauge), and what is drawn inside an earlier run, the radar's
 * dots, the pause menu's words, moves with it.
 *
 * No GL and no title memory: nv2a_gl_backend.c calls it, hud_wide_test.c
 * checks it. */
#ifndef HUD_WIDE_H
#define HUD_WIDE_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define HUD_SQUEEZE 0.75f       /* 4:3 over 16:9 */
#define HUD_W       640.0f      /* the surface */
#define HUD_H       480.0f
#define HUD_SAFE    50.0f       /* the title's margin at the screen's sides; none between views */
#define HUD_NEAR    28.0f       /* laid out from a side: this near its margin */
#define HUD_RUNS    128

typedef struct { float x0, y0, x1, y1; } HudBox;
typedef struct { HudBox box, view; float at; uint32_t tex; } HudRun; /* at: the x that keeps its place */
typedef struct {
    float  vw, vh;              /* one player's view: they tile the surface */
    HudRun run[2][HUD_RUNS];    /* this frame's and the last one's, by now */
    int    n[2], now;
} HudFrame;

static HudBox hud_union(HudBox a, HudBox b)
{
    HudBox u = { fminf(a.x0, b.x0), fminf(a.y0, b.y0), fmaxf(a.x1, b.x1), fmaxf(a.y1, b.y1) };
    return u;
}

/* b's height within a's, or out of it by 4 pixels. */
static int hud_within(HudBox a, HudBox b)
{
    return b.y0 >= a.y0 - 4.0f && b.y1 <= a.y1 + 4.0f;
}

/* b inside a, as much: a dot on the radar's rim. */
static int hud_holds(HudBox a, HudBox b)
{
    return b.x0 >= a.x0 - 4.0f && b.x1 <= a.x1 + 4.0f && hud_within(a, b);
}

/* a and b are of one element. On one line, at most gap pixels apart: letters,
 * an icon and its number. Or pieces of one texture that touch, 100 pixels wide
 * and high together at most: the health's. */
static int hud_joins(HudBox a, HudBox b, float gap, int one_tex)
{
    HudBox u = hud_union(a, b);
    if ((hud_within(a, b) || hud_within(b, a)) && b.x0 <= a.x1 + gap && a.x0 <= b.x1 + gap)
        return 1;
    return one_tex && u.x1 - u.x0 <= 100.0f && u.y1 - u.y0 <= 100.0f
        && b.x0 <= a.x1 && a.x0 <= b.x1 && b.y0 <= a.y1 && a.y0 <= b.y1;
}

/* The view b is in; the whole surface for what lies over several (the clock
 * between them, the pause menu). */
static HudBox hud_view(const HudFrame *f, HudBox b)
{
    float x = floorf((b.x0 + b.x1) * 0.5f / f->vw) * f->vw;
    float y = floorf((b.y0 + b.y1) * 0.5f / f->vh) * f->vh;
    HudBox v = { x, y, x + f->vw, y + f->vh }, all = { 0.0f, 0.0f, HUD_W, HUD_H };
    return hud_holds(v, b) ? v : all;
}

/* From side to side of the view, or on one side from top to bottom. */
static int hud_bar(HudBox b, HudBox v)
{
    int l = b.x0 <= v.x0 + 0.5f, r = b.x1 >= v.x1 - 0.5f;
    return (l && r) || ((l || r) && b.y0 <= v.y0 + 0.5f && b.y1 >= v.y1 - 0.5f);
}

static int hud_centred(HudBox b, HudBox v)
{
    return fabsf((b.x0 - v.x0) - (v.x1 - b.x1)) <= 8.0f;
}

/* a and b are of one element of view v, from one draw to another or over the
 * border of two views: they touch, or make a centred line together (two words
 * of a message), of about the same height and 100 pixels at most. Not the scope
 * with the health beside it, the black sides of two players' scopes, a name
 * passing by the radar. */
static int hud_continues(HudBox a, HudBox b, HudBox v, int one_tex)
{
    float h = a.y1 - a.y0, k = b.y1 - b.y0;
    return fmaxf(h, k) <= 100.0f && (one_tex || fminf(h, k) >= fmaxf(h, k) * 0.5f)
        && (hud_joins(a, b, 2.0f, one_tex)
            || (hud_joins(a, b, 16.0f, 0) && hud_centred(hud_union(a, b), v)));
}

static float hud_clamp(float x)
{
    return fminf(fmaxf(x, 0.0f), 1.0f);
}

/* The margins of view v. */
static float hud_left(HudBox v)
{
    return v.x0 + (v.x0 > 0.0f ? 0.0f : HUD_SAFE);
}

static float hud_right(HudBox v)
{
    return v.x1 - (v.x1 < HUD_W ? 0.0f : HUD_SAFE);
}

/* The x of b that keeps its place in v: a side's, at its margin, the nearer to
 * it and the further from the other, else b's own centre. Without a step from
 * one to the other, or a name crossing the view would jump. */
static float hud_anchor(HudBox b, HudBox v)
{
    float l = b.x0 - hud_left(v), r = hud_right(v) - b.x1, c = (b.x0 + b.x1) * 0.5f;
    float side = l < r ? fminf(b.x0, hud_left(v)) : fmaxf(b.x1, hud_right(v));
    float uneven = fabsf((b.x0 - v.x0) - (v.x1 - b.x1));
    if (hud_centred(b, v))
        return (v.x0 + v.x1) * 0.5f;
    return c + (side - c) * hud_clamp(2.0f - fminf(l, r) / HUD_NEAR)
                          * hud_clamp((uneven - 8.0f) / 32.0f);
}

/* What is drawn inside r is part of it: the radar, a menu's frame. Not a flare
 * of the sun over the ammunition, nor the scope, from the view's top to its
 * bottom: health and ammunition stay where they are. */
static int hud_frame(const HudRun *r)
{
    const HudBox v = r->view;
    if (fabsf(r->at - (v.x0 + v.x1) * 0.5f) < 0.01f)
        return r->box.y0 > v.y0 + 0.5f && r->box.y1 < v.y1 - 0.5f;
    return fabsf(r->at - hud_left(v)) < 0.01f || fabsf(r->at - hud_right(v)) < 0.01f;
}

/* The run b of view v joins the frame: its anchor. The title spreads an
 * element's quads over draws as it likes (the objective's frame, a text whose
 * letters are not all on one page of the font yet), each part by itself off
 * centre; the last frame's runs had the whole of it. */
static float hud_place(HudFrame *f, HudBox b, HudBox v, uint32_t tex)
{
    HudRun *cur = f->run[f->now], *prev = f->run[!f->now], *r = NULL;
    int i, n = f->n[f->now];

    for (i = n - 1; i >= 0; i--)        /* the last drawn first, over any view: a menu */
        if (hud_holds(cur[i].box, b) && hud_frame(&cur[i]))
            return cur[i].at;
    if (hud_centred(b, v)) {            /* the crosshair, whatever is beside it */
        if (n < HUD_RUNS) {
            cur[n] = (HudRun){ b, v, hud_anchor(b, v), tex };
            f->n[f->now]++;
        }
        return hud_anchor(b, v);
    }
    for (i = 0; i < n && !r; i++)
        if (!memcmp(&cur[i].view, &v, sizeof v) && hud_continues(cur[i].box, b, v, cur[i].tex == tex))
            r = &cur[i];
    if (!r) {
        if (n == HUD_RUNS)
            return hud_anchor(b, v);
        r = &cur[n];
        *r = (HudRun){ b, v, 0.0f, tex };
        f->n[f->now]++;
    }
    b = r->box = hud_union(r->box, b);
    for (i = 0; i < f->n[!f->now]; i++)
        if (!memcmp(&prev[i].view, &v, sizeof v) && hud_continues(prev[i].box, b, v, prev[i].tex == tex))
            b = hud_union(prev[i].box, b);
    return r->at = hud_anchor(b, v);
}

static HudBox hud_box(const float *v, uint32_t stride, uint32_t n)
{
    HudBox b = { v[0], v[1], v[0], v[1] };
    uint32_t i;
    for (i = 1; i < n; i++) {
        const float *p = v + i * stride;
        HudBox q = { p[0], p[1], p[0], p[1] };
        b = hud_union(b, q);
    }
    return b;
}

/* A draw's n vertices, x and y first in every stride floats, in pieces of
 * `piece` vertices (4: quads), tex its texture: squeezed in place. The runs
 * first, as a run's pieces need not follow each other: the scope comes in four
 * quarters. */
static void hud_squeeze(HudFrame *f, float *v, uint32_t stride, uint32_t n, uint32_t piece,
                        uint32_t tex)
{
    HudBox run[HUD_RUNS], view[HUD_RUNS];
    float at[HUD_RUNS];
    uint8_t of[1024], bar[HUD_RUNS];    /* a piece's run; bars */
    uint32_t pieces = n / piece, i, k;
    int runs = 0, r;

    if (pieces > sizeof of) {
        hud_squeeze(f, v + sizeof of * piece * stride, stride, n - (uint32_t)sizeof of * piece, piece,
                    tex);
        pieces = sizeof of;
    }
    for (i = 0; i < pieces; i++) {
        HudBox b = hud_box(v + i * piece * stride, stride, piece), in = hud_view(f, b);
        for (r = runs - 1; r >= 0; r--)
            if (memcmp(&view[r], &in, sizeof in) ? hud_continues(run[r], b, view[r], 1)
                                                 : hud_joins(run[r], b, 10.0f, 1))
                break;
        if (r >= 0)
            run[r] = hud_union(run[r], b);
        else if (runs < HUD_RUNS)
            run[r = runs++] = b;
        else
            run[r = HUD_RUNS - 1] = hud_union(run[HUD_RUNS - 1], b);
        view[r] = hud_view(f, run[r]);
        of[i] = (uint8_t)r;
    }
    for (r = 0; r < runs; r++) {
        bar[r] = (uint8_t)hud_bar(run[r], view[r]);
        at[r] = bar[r] ? (view[r].x0 + view[r].x1) * 0.5f : hud_place(f, run[r], view[r], tex);
    }
    for (i = 0; i < pieces; i++)
        for (r = of[i], k = 0; k < piece; k++) {
            float *x = v + (i * piece + k) * stride;
            if (!bar[r] || (*x > view[r].x0 + 0.5f && *x < view[r].x1 - 0.5f))
                *x = at[r] + (*x - at[r]) * HUD_SQUEEZE;
        }
}

static void hud_flip(HudFrame *f)
{
    f->now = !f->now;
    f->n[f->now] = 0;
}
#endif

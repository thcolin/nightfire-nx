/* hud_wide_test.c -- hud_wide.h: where the HUD's elements go, on boxes the
 * title drew (The Exchange, Chain Reaction, Skyrail with four players).
 *   cc -Wall -Wextra -o /tmp/hud_wide src/hud_wide_test.c -lm && /tmp/hud_wide */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>

#include "hud_wide.h"

static HudFrame g;

static void frame(const char *what, float vw, float vh)
{
    if (what)
        printf("%s\n", what);
    hud_flip(&g);
    g.vw = vw; g.vh = vh;
}

/* One draw of n quads, and where the first and the last of them end up. */
static void draw(const char *what, int n, const HudBox *q, float x0, float x1)
{
    float v[16 * 4 * 2];
    int i;

    for (i = 0; i < n; i++) {
        float c[8] = { q[i].x0, q[i].y0, q[i].x1, q[i].y0, q[i].x1, q[i].y1, q[i].x0, q[i].y1 };
        memcpy(v + i * 8, c, sizeof c);
    }
    hud_squeeze(&g, v, 2, (uint32_t)n * 4, 4, 1);
    printf("  %-28s %6.1f..%-6.1f -> %6.1f..%.1f\n", what, q[0].x0, q[n - 1].x1, v[0], v[n * 8 - 6]);
    fflush(stdout);
    assert(fabsf(v[0] - x0) < 0.06f && fabsf(v[n * 8 - 6] - x1) < 0.06f);
    for (i = 0; i < n; i++)
        assert(v[i * 8 + 1] == q[i].y0 && v[i * 8 + 5] == q[i].y1);
}
#define DRAW(what, x0, x1, ...) \
    draw(what, (int)(sizeof((HudBox[]){ __VA_ARGS__ }) / sizeof(HudBox)), \
         (HudBox[]){ __VA_ARGS__ }, x0, x1)

int main(void)
{
    int k;

    frame("one view", 640, 480);
    DRAW("crosshair", 315.9f, 324.1f, { 314.5f, 235, 325.5f, 246 });
    DRAW("health", 53, 118.25f, { 54, 349, 97, 436 }, { 97, 349, 141, 436 });
    DRAW("ammunition", 564.5f, 590, { 556, 399, 566, 411 }, { 568, 399, 578, 411 }, { 580, 399, 590, 411 });
    DRAW("objective, its frame", 113.8f, 526.3f, { 45, 40, 595, 96 });
    DRAW("objective, a line", 253.6f, 384.9f, { 231.5f, 67, 300, 80 }, { 304, 67, 406.5f, 80 });
    DRAW("fade", 0, 640, { -0.0f, 0, 640, 480 });

    frame("a menu over the world", 640, 480);
    DRAW("frame", 113.8f, 526.3f, { 45, 107, 595, 373 });
    DRAW("a tab", 161.4f, 206, { 108.5f, 124, 168, 137 });
    DRAW("a line's arrow", 194.8f, 206.8f, { 153, 201, 169, 217 });

    /* The health's emblem before its rim, once a frame has shown both. */
    for (k = 0; k < 2; k++) {
        frame(k ? "the health in three draws" : NULL, 640, 480);
        if (k) {
            DRAW("emblem", 86, 113.75f, { 98, 375, 135, 412 });
            DRAW("rim, above", 53, 118.25f, { 54, 349, 97, 392 }, { 97, 349, 141, 392 });
            DRAW("rim, below", 53, 118.25f, { 54, 392, 97, 436 }, { 97, 392, 141, 436 });
        } else {
            hud_place(&g, (HudBox){ 98, 375, 135, 412 }, (HudBox){ 0, 0, 640, 480 }, 1);
            hud_place(&g, (HudBox){ 54, 349, 141, 392 }, (HudBox){ 0, 0, 640, 480 }, 1);
            hud_place(&g, (HudBox){ 54, 392, 141, 436 }, (HudBox){ 0, 0, 640, 480 }, 1);
        }
    }

    frame("scope", 640, 480);
    DRAW("left side", 0, 140.8f, { -0.0f, 0, 81, 480 });
    DRAW("sight, in quarters", 140, 500, { 80, 240, 320, 480 }, { 80, 0, 320, 240 },
         { 320, 0, 560, 240 }, { 320, 240, 560, 480 });
    DRAW("right side", 499.3f, 640, { 559, 0, 640, 480 });
    DRAW("health", 53, 118.25f, { 54, 349, 97, 436 }, { 97, 349, 141, 436 });
    DRAW("ammunition", 566.8f, 590, { 559, 399, 573, 411 }, { 575, 399, 590, 411 });

    frame("four views", 320, 240);
    DRAW("crosshair 1", 156.3f, 164.5f, { 155, 115, 166, 126 });
    DRAW("crosshair 4", 476.3f, 484.5f, { 475, 355, 486, 366 });
    DRAW("radars 1 and 2", 272, 590, { 256, 40, 320, 104 }, { 526, 40, 590, 104 });
    DRAW("a dot of radar 1", 287, 290, { 276, 69, 280, 73 });
    DRAW("a dot on radar 2's rim", 584.8f, 587.8f, { 583, 61, 587, 65 });
    DRAW("kills 1, icon", 50, 62, { 50, 41, 66, 57 });
    DRAW("kills 1, number", 68, 75.5f, { 74, 42, 84, 56 });
    DRAW("health 1 and 2", 50, 416, { 50, 224, 178, 240 }, { 320, 224, 448, 240 });
    DRAW("health 2, what is left", 320, 344, { 320, 224, 352, 240 });
    DRAW("ammunition 1", 266, 320, { 248, 224, 284, 237 }, { 284, 224, 320, 237 });
    DRAW("clock", 292.25f, 349.25f, { 283, 120, 318, 135 }, { 322, 120, 359, 135 });
    DRAW("fade of view 2", 320, 640, { 320, 0, 640, 240 });
    frame("the clock's last digit in a draw of its own", 320, 240);
    DRAW("digit", 335.4f, 347.4f, { 340.5f, 120, 356.5f, 133 });

    frame("four views, scopes in 3 and 4", 320, 240);
    DRAW("right side 3, left side 4", 249.25f, 390.75f, { 279, 240, 320, 480 }, { 320, 240, 361, 480 });
    DRAW("sight 3", 70, 250, { 40, 360, 160, 480 }, { 40, 240, 160, 360 },
         { 160, 240, 280, 360 }, { 160, 360, 280, 480 });
    DRAW("health 3", 50, 146, { 50, 424, 178, 440 });

    frame("a menu over two views", 320, 480);
    DRAW("crosshair 1", 156.3f, 164.5f, { 155, 235, 166, 246 });
    DRAW("frame", 113.8f, 526.3f, { 45, 107, 595, 373 });
    DRAW("a line in view 1", 170, 200, { 120, 201, 160, 217 });

    frame("two views, one over the other", 640, 240);
    DRAW("crosshair 2", 316.3f, 324.5f, { 315, 355, 326, 366 });
    frame("two views, side by side", 320, 480);
    DRAW("crosshair 2", 476.3f, 484.5f, { 475, 235, 486, 246 });

    /* A text in two parts stays whole once a frame has shown all of it, and
     * the crosshair does not move for a name beside it. */
    frame("a text in two draws", 640, 480);
    DRAW("whole", 245, 395, { 220, 300, 420, 313 });
    for (k = 0; k < 2; k++) {
        frame(NULL, 640, 480);
        DRAW("first part", 245, 305, { 220, 300, 300, 313 });
        DRAW("second part", 306.5f, 395, { 302, 300, 420, 313 });
    }
    for (k = 0; k < 3; k++) {
        frame(k ? NULL : "two words in two draws, from the second frame on", 640, 480);
        if (k) {
            DRAW("first word", 245, 305, { 220, 300, 300, 313 });
            DRAW("second word", 315.5f, 395, { 314, 300, 420, 313 });
        } else {
            hud_place(&g, (HudBox){ 220, 300, 300, 313 }, (HudBox){ 0, 0, 640, 480 }, 1);
            hud_place(&g, (HudBox){ 314, 300, 420, 313 }, (HudBox){ 0, 0, 640, 480 }, 2);
        }
    }
    for (k = 0; k < 2; k++) {
        frame(k ? NULL : "the objective's frame in two draws", 640, 480);
        if (k) {
            DRAW("left end", 113.8f, 126.5f, { 45, 40, 62, 96 });
            DRAW("the rest", 126.5f, 526.3f, { 62, 40, 578, 96 }, { 578, 40, 595, 96 });
        } else {
            hud_place(&g, (HudBox){ 45, 40, 62, 96 }, (HudBox){ 0, 0, 640, 480 }, 1);
            hud_place(&g, (HudBox){ 62, 40, 595, 96 }, (HudBox){ 0, 0, 640, 480 }, 1);
        }
    }
    frame(NULL, 640, 480);
    frame("a name beside the radar", 640, 480);
    hud_place(&g, (HudBox){ 560, 60, 622, 73 }, (HudBox){ 0, 0, 640, 480 }, 2);
    DRAW("radar", 542, 590, { 526, 40, 590, 104 });
    hud_place(&g, (HudBox){ 500, 340, 640, 480 }, (HudBox){ 0, 0, 640, 480 }, 3);
    DRAW("ammunition under a flare", 564.5f, 590, { 556, 399, 573, 411 }, { 575, 399, 590, 411 });
    frame("the sun's flare under the objective", 640, 480);
    hud_place(&g, (HudBox){ 45, 40, 595, 96 }, (HudBox){ 0, 0, 640, 480 }, 1);
    DRAW("flare", 468, 504, { 462, 81, 486, 105 }, { 486, 81, 510, 105 });
    frame("a name beside the crosshair", 640, 480);
    DRAW("name", 341.8f, 388.3f, { 334, 234, 396, 247 });
    DRAW("crosshair", 316.3f, 324.5f, { 315, 235, 326, 246 });

    /* A name crosses a view without a jump. */
    for (k = 1; k <= 2; k++) {
        HudBox v = { 0, 0, 640.0f / (float)k, 480 };
        float x, last = 0;
        for (x = 0; x <= v.x1 - 62; x++) {
            HudBox b = { x, 100, x + 62, 113 };
            float at = hud_anchor(b, v), c = at + (x + 31 - at) * HUD_SQUEEZE;
            assert(x == 0 || (c > last && c - last < 3.0f));
            last = c;
        }
    }
    puts("ok");
    return 0;
}

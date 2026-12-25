/**
 * Manual function overrides for Driving.xbe (nightfire_driving.exe)
 *
 * Same rules as manual_main.c, with Driving.xbe's addresses: a fix says
 * "both modes" in its body, an enhancement asks nf_enhanced() first.
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "nightfire.h"
#include "recomp_types.h"
#include "recomp_funcs.h"

typedef void (*recomp_func_t)(void);

/* Direct mouse look in the gun passages (Alpine Escape's opening, Paris
 * Prelude), the way the main game's mouse turns: the view turns by the mouse
 * counts since the last frame, sensitivity * 0.022 degrees per count, with no
 * stick, ramp or smoothing in between. The pad keeps its own path untouched.
 *
 * sub_000857D0 runs the aiming camera: it eases the pitch [cam+0x1E8] and the
 * yaw [cam+0x1EC] (both in turns, 1.0 = 360 degrees; yaw grows to the right,
 * pitch downward) toward where the right stick steers them, then hands both to
 * sub_00083190 (this, limits, &pitch, &yaw), which clamps them to the
 * passage's range. The mouse is added just before that clamp, so the title's
 * limits hold for it too. Free driving uses another camera and never gets
 * here, so the mouse aims only where the stick does. The clamp runs twice a
 * frame; the second call finds no counts left. */
extern void sub_00083190_gen(void);
extern void sub_00051B40_gen(void);
int mkb_mouse_look(double *yaw_deg, double *pitch_deg);  /* xboxrecomp mkb_input.h */
int mkb_action(const char *name);                         /* xboxrecomp mkb_input.h */
int nf_enhanced(void);  /* main.c: 0 in the original mode, where every
                         * enhancement below calls the title's code only */

static unsigned s_input_frame;   /* sub_00051B40 calls, pad 1 */
static unsigned s_gun_frame;     /* s_input_frame when the gun camera last ran */
static int s_mouse_leads;        /* the mouse moved last, not the right stick */

/* Auto aim: before the clamp, sub_000857D0 also eases the gun toward a target
 * it picks itself (the camera's maxAutoaimYaw/Pitch, autoaimInterpolSpeed)
 * and zeroes the stick's turn speeds while it does. A mouse aims by itself,
 * as in the main game: while it leads, the gun starts each frame from where
 * the last one left it, plus the mouse, so nothing else turns it. The right
 * stick hands the gun back to the title. */
static uint32_t s_last_cam;
static float s_last_pitch, s_last_yaw;

/* The very first Paris Prelude, played before a profile exists, aims by
 * itself by design: the game hands it auto aim whatever a profile would say.
 * The mouse then aims no more than the stick may (it does not take the gun
 * over). Told by the launch data the main game passes (the handoff's
 * RECOMP_LAUNCH_DATA_FILE): +0x480 holds 999 there, a profile's slot
 * otherwise (measured: 999 on a first start, 2 with a profile). */
static int race_autoaim_forced(void)
{
    static int v = -1;
    if (v < 0) {
        const char *f = getenv("RECOMP_LAUNCH_DATA_FILE");
        FILE *h = f && *f ? fopen(f, "rb") : NULL;
        unsigned char b[4];
        v = 0;
        if (h) {
            if (fseek(h, 0x480, SEEK_SET) == 0 && fread(b, 1, 4, h) == 4)
                v = (b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24) == 999;
            fclose(h);
        }
    }
    return v;
}

void sub_00083190(void)
{
    uint32_t cam = g_ecx, pitch = MEM32(g_esp + 8), yaw = MEM32(g_esp + 12);
    double dyaw = 0.0, dpitch = 0.0;

    if (!nf_enhanced()) {
        sub_00083190_gen();
        return;
    }
    s_gun_frame = s_input_frame;
    if (race_autoaim_forced()) {
        mkb_mouse_look(&dyaw, &dpitch);     /* the counts are dropped */
        s_mouse_leads = 0;
        sub_00083190_gen();
        return;
    }
    if (!mkb_mouse_look(&dyaw, &dpitch))
        s_mouse_leads = 0;
    else if (dyaw != 0.0 || dpitch != 0.0)
        s_mouse_leads = 1;
    if (pitch && yaw) {
        if (s_mouse_leads && cam == s_last_cam) {
            MEMF(yaw) = s_last_yaw;
            MEMF(pitch) = s_last_pitch;
        }
        MEMF(yaw) += (float)(dyaw / 360.0);
        MEMF(pitch) -= (float)(dpitch / 360.0);
    }
    sub_00083190_gen();
    if (pitch && yaw) {
        s_last_cam = cam;
        s_last_yaw = MEMF(yaw);
        s_last_pitch = MEMF(pitch);
    }
}

/* Firing: on the gun the title fires with the right trigger, which drives
 * the gas pedal everywhere else (and the A button fires there). mkb.ini's
 * +attack (the mouse's left button) therefore presses the right trigger only
 * while the gun camera runs. sub_00051B40 copies a pad's state into the
 * device's axes at [dev+0x0C]: four sticks, then the eight analog buttons
 * (A, B, X, Y, black, white, left and right trigger) as 0..1, the right
 * trigger at +0x2C. */
static void race_menu_mouse(uint32_t pad);

static void race_fov_apply(void);

/* 60 Hz on a European disc (enhanced, NF_PAL60 from main.c): the driving
 * image has the console's PAL-60 mode of its own -- video mode 3, beside 1
 * NTSC and 2 PAL (0x2445AC, from its arguments "ntsc", "pal", "pal60";
 * sub_00059920) -- and hands it to D3D here (0x243540). PAL stays PAL-60:
 * the European movies and texts at 60 Hz. */
extern void sub_00117D80_gen(void);

void sub_00117D80(void)
{
    sub_00117D80_gen();
    nf_record_start();
    if (!nf_enhanced() || !getenv("NF_PAL60"))
        return;
    if (MEM32(0x243540) == 2)
        MEM32(0x243540) = 3;
}

void sub_00051B40(void)
{
    uint32_t dev = g_ecx, cur;

    sub_00051B40_gen();
    if (!nf_enhanced())
        return;
    race_fov_apply();
    if (!dev || MEM32(dev + 0x18) != 0)
        return;
    s_input_frame++;
    if ((cur = MEM32(dev + 0xC)) != 0 && (MEMF(cur + 8) != 0.0f || MEMF(cur + 12) != 0.0f))
        s_mouse_leads = 0;   /* the right stick, past its deadzone */
    if (s_input_frame - s_gun_frame <= 3 && mkb_action("attack") &&
            (cur = MEM32(dev + 0xC)) != 0)
        MEMF(cur + 0x2C) = 1.0f;
    /* The scope: every gun layout (povcfg0-6.def) looks through it while the
     * left trigger is held (GAMEACTION_AIMZOOMRIGHT), as the main game's
     * right mouse does on a scoped weapon. mkb.ini's +attack2 (the right
     * button, which drives X -- a gadget -- elsewhere) holds the left trigger
     * while the gun camera runs, and keeps X out of it there. */
    if (s_input_frame - s_gun_frame <= 3 && mkb_action("attack2") &&
            (cur = MEM32(dev + 0xC)) != 0) {
        MEMF(cur + 0x28) = 1.0f;
        MEMF(cur + 0x18) = 0.0f;
    }
    if ((cur = MEM32(dev + 0xC)) != 0)
        race_menu_mouse(cur);
}

/* Auto aim on the crosshair: the aim object at 0x23E1B0 (sub_000CE620) keeps
 * the enemies near the crosshair as candidates (+0x30, count +0x70) and locks
 * the first one (+0x28); the crosshair and the aim point (+0x10, on screen
 * +0x20) then drift onto it while the gun holds still. Measured in Alpine
 * Escape: locked, the crosshair sat at 343/255 with the gun at rest; with the
 * list cleared it stays at the centre, 320/240, and the aim point straight
 * ahead. While the mouse leads on the gun, the list and the lock are cleared
 * around the update, so the gun hits where it points. */
extern void sub_000CE620_gen(void);

void sub_000CE620(void)
{
    const uint32_t aim = 0x23E1B0;
    int off = nf_enhanced() && s_mouse_leads && s_input_frame - s_gun_frame <= 3;

    if (off) {
        MEM32(aim + 0x28) = 0;
        MEM32(aim + 0x70) = 0;
    }
    sub_000CE620_gen();
    if (off) {
        MEM32(aim + 0x28) = 0;
        MEM32(aim + 0x70) = 0;
    }
}

/* The in-race menus' object (pause, mission end): sub_000E0140 updates it
 * every frame, sub_000DCC10 takes its FRONTENDACTIONs (0x41 up .. 0x49
 * invert): +0x470 the tab, 0 to 3, left and right turn it round; +0x474 the
 * entry on the first tab; +0x484 a question asked. */
extern void sub_000E0140_gen(void);
static uint32_t s_race_menu;

/* The mouse on that menu. It looks as the main game's pause menu does, 12
 * higher (clicks aimed at the tabs came at y 114 against the main game's
 * 128), and the click areas sit 4 above even that, which hit better in play;
 * the places measured there, in the menu's 640x480: tabs at y 120 to 136, x 84,
 * 199, 339 and 465 to 191, 331, 457 and 555; CONTINUE, RESTART and QUIT with
 * their feet at y 214, 245 and 277 around x 273 to 369; the question's YES
 * and NO 17 higher than measured there, at about y 210 to 222 and 241 to 254
 * (a click on NO's middle came at y 247; +0x484: 1 YES, 2 NO, NO first; up
 * and down swap them); the scheme's arrows at 84,152 24x34. A click becomes the D-pad
 * presses and the A that get there, one press every other poll through the
 * pad's channels at [dev+0x0C] (D-pad up +0x30, down +0x34, left +0x38,
 * right +0x3C, A +0x10), as the pad gives them. */
int xbox_FramebufferWindowPointer(int *x, int *y);   /* xboxrecomp video_player.h */
void mkb_pointer_show(void);                         /* xboxrecomp mkb_input.h */
int mkb_pointer_click(void);

/* Both modes: the display object's widescreen byte (sub_0007CFB0, from the
 * console's setting or the main game's flag), for the GL back end. */
int nf_title_wide(void)
{
    uint32_t d = MEM32(0x1EBFF4);
    return d && MEM8(d + 0x4C) != 0;
}

static float race_squeeze(void)
{
    static float sq = -1.0f;
    if (sq < 0.0f) {
        const char *e = getenv("RECOMP_DISPLAY_ASPECT");
        float a = 0.0f, b = 0.0f;
        sq = 1.0f;
        if (e && sscanf(e, "%f:%f", &a, &b) == 2 && a > 0.0f && b > 0.0f && a / b > 4.0f / 3.0f + 0.01f)
            sq = (4.0f / 3.0f) / (a / b);
    }
    return sq;
}

void nf_backend_menu_box(int on, int x0, int y0, int x1, int y1);   /* nv2a_d3d11_backend.c */

/* Ultrawide (enhanced): the field of view. The driving image's cameras take
 * their angle times the display's field-of-view scale at [0x1EBFF4]+0x58
 * (sub_00096EB0 for the picture, sub_000CE2B0 for the aim), and widescreen
 * times 1.25 more with the picture's shape at 16/9 (0x19245C): the angle a
 * 60 degree 4:3 view has across 16:9 at the same height. main.c sets that
 * shape to the ultrawide one; alone, it took height off the picture -- the
 * world zoomed in. The scale grows the same way, 75 degrees across 16:9
 * to what the same height shows across the wider shape (1.22 for 3440x1440),
 * so the picture keeps 16:9's height and gains at the sides. The scale is
 * 1 unless a mission's tuning sets it (sub_00043670); race_fov_apply keeps
 * whatever the title set, times this. */
static float race_fov_widen(void)
{
    static float m = -1.0f;
    if (m < 0.0f) {
        const char *e = getenv("RECOMP_DISPLAY_ASPECT");
        float a = 0.0f, b = 0.0f;
        m = 1.0f;
        if (e && sscanf(e, "%f:%f", &a, &b) == 2 && a > 0.0f && b > 0.0f
                && a / b > 16.0f / 9.0f + 0.01f) {
            const float half = 37.5f * 3.14159265f / 180.0f;   /* half of 75 degrees */
            m = 2.0f * atanf(tanf(half) * (a / b) / (16.0f / 9.0f)) / (2.0f * half);
        }
    }
    return m;
}

/* Each frame: the scale the title set (what is there unless it is what was
 * written last), times race_fov_widen. */
static void race_fov_apply(void)
{
    static float base, written;
    uint32_t d = MEM32(0x1EBFF4);
    float v;

    if (race_fov_widen() == 1.0f || !d)
        return;
    v = MEMF(d + 0x58);
    if (v != written)
        base = v;
    written = base * race_fov_widen();
    MEMF(d + 0x58) = written;
}

static void race_menu_mouse(uint32_t pad)
{
    static int lx, ly, armed, on, was, vsteps, hsteps, accept, phase;
    static const int tab_l[4] = { 84, 199, 339, 465 }, tab_r[4] = { 191, 331, 457, 555 };
    static const int row_foot[3] = { 214, 245, 277 };
    uint32_t m = s_race_menu;
    int x, y, down, press, i;

    if (!m || !MEM8(m + 0x2B0) || MEM32(m + 0x478) != 1) {
        armed = on = vsteps = hsteps = accept = 0;
        nf_backend_menu_box(0, 0, 0, 0, 0);
        return;
    }
    /* Ultrawide: the menu squeezed as one picture about the centre, as
     * race_squeeze maps the pointer -- every draw while it is open (the
     * back end's hud_inputs, in the inputs' 640x480, past their edges). */
    nf_backend_menu_box(1, -200, -200, 840, 680);
    /* The left button is also the A in mkb.ini's driving layout: in this menu
     * a click means where it lands, not the chosen entry. */
    if (mkb_pointer_click())
        MEMF(pad + 0x10) = 0.0f;
    /* the queued presses: one every other poll, the A last */
    if ((phase ^= 1) != 0) {
        if (hsteps) {
            MEMF(pad + (hsteps > 0 ? 0x3C : 0x38)) = 1.0f;
            hsteps += hsteps > 0 ? -1 : 1;
        } else if (vsteps) {
            MEMF(pad + (vsteps > 0 ? 0x34 : 0x30)) = 1.0f;
            vsteps += vsteps > 0 ? -1 : 1;
        } else if (accept) {
            MEMF(pad + 0x10) = 1.0f;
            accept = 0;
        }
    }
    if (!xbox_FramebufferWindowPointer(&x, &y))
        return;
    if (race_squeeze() < 1.0f)
        x = (int)(320.0f + (x - 320) / race_squeeze());
    y += 13;                                 /* onto the main game's places */
    if (armed && (x != lx || y != ly))
        on = 1;
    lx = x;
    ly = y;
    armed = 1;
    if (!on)
        return;
    mkb_pointer_show();
    down = mkb_pointer_click();
    press = down && !was;
    was = down;
    if (!press || vsteps || hsteps || accept)
        return;
    if (y >= 112 && y <= 144) {                                  /* a tab */
        for (i = 0; i < 4; i++)
            if (x >= tab_l[i] && x <= tab_r[i])
                hsteps = i - (int)MEM32(m + 0x470);
        return;
    }
    if (MEM32(m + 0x470) == 0 && MEM32(m + 0x484)) {            /* YES / NO */
        if (x < 280 || x > 370)
            return;
        if (y >= 203 && y < 232)
            i = 1;
        else if (y >= 232 && y < 263)
            i = 2;
        else
            return;
        vsteps = i - (int)MEM32(m + 0x484);
        accept = 1;
        return;
    }
    if (MEM32(m + 0x470) == 0) {                                 /* the entries */
        if (x < 249 || x > 393)
            return;
        for (i = 0; i < 3; i++) {
            int top = i ? (row_foot[i - 1] + row_foot[i] - 16) / 2 : row_foot[0] - 20;
            int bottom = i < 2 ? (row_foot[i] + row_foot[i + 1] - 16) / 2 : row_foot[2] + 4;
            if (y >= top && y < bottom) {
                vsteps = i - (int)MEM32(m + 0x474);
                accept = 1;
            }
        }
        return;
    }
    if (x >= 64 && x <= 112 && y >= 148 && y <= 190)            /* the scheme's arrows */
        vsteps = y < 169 ? -1 : 1;
}

void sub_000E0140(void)
{
    uint32_t self = g_ecx;

    sub_000E0140_gen();
    if (!nf_enhanced())
        return;
    s_race_menu = self;
}

/* PC prompts, as in the main game (manual_main.c): while the keyboard and
 * mouse were used last, a button picture in a prompt gives way to the key
 * mkb.ini's [nightfire_driving] binds to that button, "(ENTER) Select", and
 * comes back once a controller is used. Driving.xbe draws a prompt as a
 * picture -- an object 0x50 long, its sprite from +0x30, its width and
 * height at +0x40 and +0x44 -- beside a text, not as a code inside it. */
int mkb_in_use(void);                                       /* xboxrecomp mkb_input.h */
uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment);
const char *nf_prompt_key(const char *name, int menu, const char *arrow);   /* main.c */
size_t nf_key_label(const char *k1, const char *k2, char *out, size_t cap);

#define PICTURE_SIZE 0x50
#define LABEL_SIZE   0x40

/* Guest memory for the prompts: n pictures, each with a label after it. */
static uint32_t prompt_slot(int i)
{
    static uint32_t mem;
    static int failed;

    if (!mem && !failed && !(mem = xbox_ContiguousAlloc(8 * (PICTURE_SIZE + LABEL_SIZE), 16)))
        failed = 1;
    return mem ? mem + (uint32_t)i * (PICTURE_SIZE + LABEL_SIZE) : 0;
}

/* A copy of a picture that draws nothing, `width` wide. */
static uint32_t prompt_blank(uint32_t slot, uint32_t picture, float width)
{
    uint32_t i;

    for (i = 0; i < PICTURE_SIZE; i += 4)
        MEM32(slot + i) = MEM32(picture + i);
    MEMF(slot + 0x40) = width;
    MEMF(slot + 0x44) = 0.0f;
    return slot;
}

static int prompts_keys(void)
{
    return nf_enhanced() && mkb_in_use();
}

/* The pause menu's legend: the function at 0xDEB20.. lists a picture
 * ([esp+0x58], one a slot, esi the slot) and a label ([esp+0x74]) for each
 * button the page has, the label from the string lookup sub_000E3AF0 (its
 * argument the string), called from the places below with the picture
 * already in its slot and the menu in ebp. The menu's pictures: +0x1F8 A,
 * +0x1F0 B, +0x1EC START, +0x1F4 X, +0x1E8 the D-pad up and down, +0x1FC
 * left and right. The label gets its key, the picture a blank: a slot is
 * the picture's width, 5, the label and 20 to the next, so the blank's
 * -18 keeps the labels, now longer, about as far apart. The D-pad's
 * pictures stay, as the arrow keys' shape: "(LEFT/RIGHT) Next (UP/DOWN)
 * Scroll" spelled out ran past the panel's sides. */
extern void sub_000E3AF0_gen(void);

void sub_000E3AF0(void)
{
    static const uint32_t legend[] = {
        0xDEBE6, 0xDEC16, 0xDEC42, 0xDEC6E, 0xDEC9A, 0xDECC6, 0xDECF2,
    };
    uint32_t sp = g_esp, ret = MEM32(sp), menu = g_ebp, slot_at, picture, text, out;
    const char *k1 = NULL;
    char label[48];
    size_t i, n;
    int slot;

    if (!nf_enhanced()) {
        sub_000E3AF0_gen();
        return;
    }
    sub_000E3AF0_gen();
    for (i = 0; i < sizeof legend / sizeof legend[0] && legend[i] != ret; i++)
        ;
    if (i == sizeof legend / sizeof legend[0] || !prompts_keys() || !menu || !(text = g_eax))
        return;
    slot = (int)g_esi;
    if (slot < 0 || slot >= 7)
        return;
    slot_at = sp + 8 + 0x58 + (uint32_t)slot * 4;
    picture = MEM32(slot_at);
    if (!picture)
        return;
    if (picture == MEM32(menu + 0x1F8))
        k1 = nf_prompt_key("a", 1, NULL);
    else if (picture == MEM32(menu + 0x1F0))
        k1 = nf_prompt_key("b", 1, NULL);
    else if (picture == MEM32(menu + 0x1EC))
        k1 = nf_prompt_key("start", 1, NULL);
    else if (picture == MEM32(menu + 0x1F4))
        k1 = nf_prompt_key("x", 1, NULL);
    if (!k1)
        return;
    if (!(out = prompt_slot(slot)) || (n = nf_key_label(k1, NULL, label, sizeof label)) == 0)
        return;
    label[n++] = ' ';
    for (i = 0; i < n; i++)
        MEM8(out + PICTURE_SIZE + i) = (uint8_t)label[i];
    for (; i < LABEL_SIZE - 1 && MEM8(text + i - n); i++)
        MEM8(out + PICTURE_SIZE + i) = MEM8(text + i - n);
    MEM8(out + PICTURE_SIZE + i) = 0;
    MEM32(slot_at) = prompt_blank(out, picture, -18.0f);
    g_eax = out + PICTURE_SIZE;
}

/* The tutorial lines while driving: sub_000DA1D0 (stdcall: the line, a
 * buffer for the text before the button, one for the text after; 0x40 each)
 * splits a line at its first "*A*", "*G*", "*P*" or "*D*" (the table at
 * 0x1A0048) and returns which, or -1; the caller then takes that button's
 * picture from the HUD object (ecx) and draws the two halves around it. The
 * buttons: gas (the right trigger), a gadget (X), fire and the gun's fire
 * (A). The key goes into the text, the whole line into the first half, and
 * the picture the caller reads next is a blank -- put in its place in the
 * object for that read and back at the draw that follows (sub_000D9AD0 or
 * sub_000D98D0, the callers' next calls), or at the next split. */
extern void sub_000DA1D0_gen(void);
extern void sub_000D9AD0_gen(void);
extern void sub_000D98D0_gen(void);

static uint32_t s_line_field, s_line_picture;   /* the picture to put back */

static void line_picture_back(void)
{
    if (s_line_field) {
        MEM32(s_line_field) = s_line_picture;
        s_line_field = 0;
    }
}

void sub_000DA1D0(void)
{
    static const char *const controls[4] = { "right_trigger", "x", "a", "a" };
    static const uint32_t near_pictures[4] = { 0xE0, 0x1F4, 0xD4, 0x1F8 };   /* called from 0xDDB97 */
    static const uint32_t far_pictures[4] = { 0xE0, 0xDC, 0xD4, 0xD8 };      /* from 0xDF0B6 */
    uint32_t sp = g_esp, ret = MEM32(sp), hud = g_ecx;
    uint32_t line = MEM32(sp + 4), before = MEM32(sp + 8), after = MEM32(sp + 12);
    uint32_t marker, at, field, slot;
    char text[0x40 + 40], key[40];
    size_t n = 0, k;
    uint32_t idx, i;

    if (!nf_enhanced()) {
        sub_000DA1D0_gen();
        return;
    }
    line_picture_back();
    sub_000DA1D0_gen();
    idx = g_eax;
    if (idx > 3 || !prompts_keys() || !hud || (ret != 0xDDB9C && ret != 0xDF0BB))
        return;
    if ((k = nf_key_label(nf_prompt_key(controls[idx], 0, NULL), NULL, key, sizeof key)) == 0)
        return;
    marker = 0x1A0048 + idx * 4;                 /* "*A*" ... as 4 bytes */
    for (at = line; MEM8(at); at++)
        if (MEM8(at) == MEM8(marker) && MEM8(at + 1) == MEM8(marker + 1) &&
                MEM8(at + 2) == MEM8(marker + 2))
            break;
    if (!MEM8(at) || !(slot = prompt_slot(7)))
        return;
    for (i = line; i < at && n < 0x3F; i++)
        text[n++] = (char)MEM8(i);
    for (i = 0; i < k && n < 0x3F; i++)
        text[n++] = key[i];
    for (i = at + 3; MEM8(i) && n < 0x3F; i++)
        text[n++] = (char)MEM8(i);
    for (i = 0; i < n; i++)
        MEM8(before + i) = (uint8_t)text[i];
    MEM8(before + n) = 0;
    MEM8(after) = 0;
    field = hud + (ret == 0xDDB9C ? near_pictures : far_pictures)[idx];
    if (!MEM32(field))
        return;
    s_line_field = field;
    s_line_picture = MEM32(field);
    MEM32(field) = prompt_blank(slot, s_line_picture, 0.0f);
}

void sub_000D9AD0(void)
{
    if (nf_enhanced())
        line_picture_back();
    sub_000D9AD0_gen();
}

void sub_000D98D0(void)
{
    if (nf_enhanced())
        line_picture_back();
    sub_000D98D0_gen();
}

/* EA's stream reader, sub_0014B520 (reader): the next chunk of a 'STRM' ring,
 * or 0. A reader holds the bytes ready at +8 and the next chunk at +0xC, both
 * read before the stream's lock is taken. The file thread (sub_0014AD20)
 * stores +8, then +0xC, under that lock: between the two, the first chunk of
 * a stream is read through a pointer nothing has set yet. Once +8 is seen,
 * passing through the lock waits for +0xC. An empty reader is answered here:
 * the title's code would read +8 again, without the lock. Both modes. */
extern void sub_0014B520_gen(void);

void sub_0014B520(void)
{
    uint32_t reader = MEM32(g_esp + 4);
    uint32_t stream = reader ? MEM32(reader) : 0;

    if (reader && MEM32(stream) == 0x4D525453u) {   /* 'STRM' */
        if (!MEM32(reader + 8)) {
            g_eax = 0;
            g_esp += 4;
            return;
        }
        PUSH32(g_esp, stream + 4);
        PUSH32(g_esp, 0x0014B565u);
        sub_0014A520();                             /* enter */
        PUSH32(g_esp, 0x0014B573u);
        sub_0014A530();                             /* leave */
        g_esp += 4;
    }
    sub_0014B520_gen();
}

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    return nf_record_hook(xbox_va);
}

/*
 * xinput_nx.c -- the Switch's own controllers as the Xbox gamepad.
 *
 * Read with libnx's pad API rather than SDL. The face buttons go by label
 * by default -- Switch A is Xbox A -- because that is what the title's
 * on-screen prompts name: a positional layout makes "(B) Back" the Switch's
 * A button, and a player pressing B in a modal box (NFSU2's Help, opened
 * with Y) sees the game ignore them. RECOMP_PAD_LAYOUT=position (settable in
 * nfsu2x_env.txt) swaps to the Xbox positions instead: A<->B, X<->Y. Kept in
 * its own file because <switch.h> and the Win32 vocabulary the rest of the
 * runtime uses define some of the same names.
 *
 *   Xbox            Switch (default)   Switch (position)
 *   A               A                  B
 *   B               B                  A
 *   X               X                  Y
 *   Y               Y                  X
 *   White / Black   L / R
 *   LT / RT         ZL / ZR   (digital on the Switch: 0 or 255)
 *   Start / Back    + / -
 *   sticks, clicks, D-pad as they are
 *
 * Players follow the slots Horizon filled. Without the controller applet a
 * controller that wakes up takes the lowest free slot, so a second Joy-Con
 * pair joining a console played in handheld lands in No1, not No2. Hence:
 * player 1 = handheld + No1, player 2 = No2 -- but when nothing is in No2,
 * handheld and No1 are two players (handheld player 1, No1 player 2). No3 and
 * No4 are one more player each, and the players always follow each other: with
 * nothing in handheld and No1, No2 is player 1 (nx_slots.h, nx_slots_test.c).
 *
 * During a match, which the title declares with xbox_nx_pads_hold, a player
 * whose controller goes off keeps his place instead: his port is unplugged,
 * the others stay, and the title asks for the controller. It comes back to the
 * same slot; or one that joins in a slot nobody had takes the place.
 *
 * The log names each change (`[NX] pads:`). Each player is one USB pad,
 * plugged in while that player has a controller (usb/ohci.c), and gets its own
 * port's rumble (xbox_nx_pad_rumble): the Xbox's left, heavy motor as the low
 * band, its right, light motor as the high band, on both sides of the pad.
 *
 * RECOMP_NX_JOYCON=single puts No1 to No4 in single Joy-Con mode, so
 * detached Joy-Cons are one player each, held sideways:
 *
 *   Xbox            sideways Joy-Con (either side)
 *   A / B / X / Y   right / bottom / top / left face button (Nintendo's
 *                   A B X Y positions, so the labels still match)
 *   LT / RT         SL / SR
 *   Start           - (left Joy-Con) or + (right)
 *   left stick      the stick, turned with the Joy-Con
 *
 * RECOMP_NX_JOYCON_ROTATE=0 leaves the stick unturned, in case the system
 * already turns it.
 */
#ifdef __SWITCH__
#include <switch.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nx_slots.h"
#include "xinput_nx.h"

static const HidNpadIdType s_src_id[NX_SRCS] = {
    HidNpadIdType_Handheld, HidNpadIdType_No1, HidNpadIdType_No2,
    HidNpadIdType_No3, HidNpadIdType_No4,
};
static const char *const s_src_name[NX_SRCS] = {
    "handheld", "No1", "No2", "No3", "No4",
};

static PadState s_src[NX_SRCS];
static int      s_ready;
static unsigned s_held;     /* xbox_nx_pads_hold's ports */
static Mutex    s_lock;
static int      s_positional;
static int      s_rotate = 1;

static void nx_pad_init(void)
{
    const char *layout = getenv("RECOMP_PAD_LAYOUT");
    const char *joycon = getenv("RECOMP_NX_JOYCON");
    const char *rotate = getenv("RECOMP_NX_JOYCON_ROTATE");
    int i;

    s_positional = layout && strcmp(layout, "position") == 0;
    s_rotate = !(rotate && strcmp(rotate, "0") == 0);
    padConfigureInput(NX_PADS, HidNpadStyleSet_NpadStandard);
    if (joycon && strcmp(joycon, "single") == 0) {
        hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
        for (i = 1; i < NX_SRCS; i++)       /* No1 to No4 */
            hidSetNpadJoyAssignmentModeSingleByDefault(s_src_id[i]);
    }
    for (i = 0; i < NX_SRCS; i++)
        padInitialize(&s_src[i], s_src_id[i]);
    s_ready = 1;
}

/* The overlay menu (video/overlay.c): opened by a tap of Minus (pressed and
 * released with no other button), driven by the d-pad, A and B, and while it
 * is open the game reads idle pads. Its own pad states, so the game's edges
 * are not consumed here. Called by the window loop. */
extern int xbox_OverlayMenuOpen(void) __attribute__((weak));

static PadState s_menu[2];
static int      s_menu_ready, s_minus_down, s_minus_spoilt;

unsigned xbox_nx_menu_edges(void)
{
    u64 held = 0, down = 0;
    unsigned k = 0;
    int i;

    mutexLock(&s_lock);
    if (!s_ready)
        nx_pad_init();
    if (!s_menu_ready) {
        padInitialize(&s_menu[0], HidNpadIdType_Handheld);
        padInitialize(&s_menu[1], HidNpadIdType_No1);
        s_menu_ready = 1;
    }
    for (i = 0; i < 2; i++) {
        padUpdate(&s_menu[i]);
        held |= padGetButtons(&s_menu[i]);
        down |= padGetButtonsDown(&s_menu[i]);
    }
    mutexUnlock(&s_lock);

    if (down & HidNpadButton_Minus) {
        s_minus_down = 1;
        s_minus_spoilt = (held & ~(u64)HidNpadButton_Minus & 0xFFFF) != 0;
    } else if (s_minus_down) {
        if (held & ~(u64)HidNpadButton_Minus & 0xFFFF)
            s_minus_spoilt = 1;
        if (!(held & HidNpadButton_Minus)) {
            if (!s_minus_spoilt)
                k |= 0x01;                      /* OVL_TOGGLE */
            s_minus_down = 0;
        }
    }
    if (xbox_OverlayMenuOpen && xbox_OverlayMenuOpen()) {
        if (down & HidNpadButton_AnyUp)    k |= 0x02;
        if (down & HidNpadButton_AnyDown)  k |= 0x04;
        if (down & HidNpadButton_AnyLeft)  k |= 0x08;
        if (down & HidNpadButton_AnyRight) k |= 0x10;
        if (down & HidNpadButton_A)        k |= 0x20;
        if (down & HidNpadButton_B)        k |= 0x40;
    }
    return k;
}

static void nx_rumble_send(unsigned slots, uint16_t left, uint16_t right);

/* Bit mask of the slots that make up each player, from what is connected
 * now (see the top of the file). Called with s_lock held. */
static void nx_assign(unsigned mask[NX_PADS])
{
    static unsigned shown[NX_PADS] = { ~0u };
    static unsigned own[NX_PADS];
    static u64 since[NX_SRCS];
    u64 now = armGetSystemTick();
    unsigned on = 0, fresh = 0;
    int i, p;

    for (i = 0; i < NX_SRCS; i++) {
        if (!hidGetNpadStyleSet(s_src_id[i])) {
            since[i] = 0;
            continue;
        }
        on |= 1u << i;
        if (!since[i])
            since[i] = now;
        if (armTicksToNs(now - since[i]) < 100000000u)
            fresh |= 1u << i;
    }
    if (s_held) {
        /* Joy-Cons that move to the console's rails change slots: the new one
         * waits 0.1 s, so that the old one is off when it is given. */
        for (p = 0; p < NX_PADS; p++)
            fresh &= ~own[p];
        nx_match_players(on & ~fresh, s_held, own, mask);
    } else {
        nx_players(on, mask);
        memcpy(own, mask, sizeof own);
    }
    if (memcmp(mask, shown, sizeof shown) != 0) {
        char line[128];
        int n = snprintf(line, sizeof line, "  [NX] pads:");
        for (p = 0; p < NX_PADS; p++) {
            n += snprintf(line + n, sizeof line - n, " player %d =", p + 1);
            if (!mask[p])
                n += snprintf(line + n, sizeof line - n, " none");
            for (i = 0; i < NX_SRCS; i++)
                if (mask[p] & (1u << i))
                    n += snprintf(line + n, sizeof line - n, " %s",
                                  s_src_name[i]);
            if (p + 1 < NX_PADS)
                n += snprintf(line + n, sizeof line - n, ";");
        }
        fprintf(stderr, "%s\n", line);
        memcpy(shown, mask, sizeof shown);
        /* A vibration lasts until the next value: a slot that changes player
         * would keep the one its former player was given. */
        nx_rumble_send(on, 0, 0);
    }
}

int xbox_nx_pad_connected(unsigned port)
{
    unsigned mask[NX_PADS];

    mutexLock(&s_lock);
    if (!s_ready)
        nx_pad_init();
    nx_assign(mask);
    mutexUnlock(&s_lock);
    return port < NX_PADS && mask[port] != 0;
}

void xbox_nx_pads_hold(unsigned ports)
{
    mutexLock(&s_lock);
    if (ports != s_held)
        fprintf(stderr, "  [NX] pads: %s (ports %X)\n",
                ports ? "places kept for the match" : "match over", ports);
    s_held = ports;
    mutexUnlock(&s_lock);
}

/* One Joy-Con held sideways, rail up: the face buttons as Nintendo places
 * them (right = A, bottom = B, top = X, left = Y) and the stick turned a
 * quarter with the controller. */
static void nx_sideways(u32 style, u64 *b, HidAnalogStickState *stick,
                        HidAnalogStickState l, HidAnalogStickState r)
{
    u64 in = *b, out = 0;
    s32 x, y;

    if (style & HidNpadStyleTag_NpadJoyLeft) {
        /* turned anticlockwise: Down is on the right, Left at the bottom */
        if (in & HidNpadButton_Down)   out |= HidNpadButton_A;
        if (in & HidNpadButton_Left)   out |= HidNpadButton_B;
        if (in & HidNpadButton_Right)  out |= HidNpadButton_X;
        if (in & HidNpadButton_Up)     out |= HidNpadButton_Y;
        if (in & HidNpadButton_LeftSL) out |= HidNpadButton_ZL;
        if (in & HidNpadButton_LeftSR) out |= HidNpadButton_ZR;
        if (in & HidNpadButton_Minus)  out |= HidNpadButton_Plus;
        if (in & HidNpadButton_StickL) out |= HidNpadButton_StickL;
        x = s_rotate ? -l.y : l.x;
        y = s_rotate ?  l.x : l.y;
    } else {
        /* turned clockwise: X is on the right, A at the bottom */
        if (in & HidNpadButton_X)       out |= HidNpadButton_A;
        if (in & HidNpadButton_A)       out |= HidNpadButton_B;
        if (in & HidNpadButton_Y)       out |= HidNpadButton_X;
        if (in & HidNpadButton_B)       out |= HidNpadButton_Y;
        if (in & HidNpadButton_RightSL) out |= HidNpadButton_ZL;
        if (in & HidNpadButton_RightSR) out |= HidNpadButton_ZR;
        if (in & HidNpadButton_Plus)    out |= HidNpadButton_Plus;
        if (in & HidNpadButton_StickR)  out |= HidNpadButton_StickL;
        x = s_rotate ?  r.y : r.x;
        y = s_rotate ? -r.x : r.y;
    }
    if (x < -32767) x = -32767;
    if (y < -32767) y = -32767;
    stick->x = x;
    stick->y = y;
    *b = out;
}

static int stick_mag(HidAnalogStickState s)
{
    return (s.x < 0 ? -s.x : s.x) + (s.y < 0 ? -s.y : s.y);
}

int xbox_nx_pad_read(unsigned port, uint16_t *digital, uint8_t analog[8],
                     int16_t thumbs[4])
{
    u64 b = 0;
    HidAnalogStickState l = {0}, r = {0};
    unsigned mask[NX_PADS];
    int i;

    if (port >= NX_PADS)
        return 0;
    mutexLock(&s_lock);
    if (!s_ready)
        nx_pad_init();
    nx_assign(mask);
    for (i = 0; i < NX_SRCS; i++) {
        PadState *pad = &s_src[i];
        u64 sb;
        u32 style;
        HidAnalogStickState sl, sr;

        if (!(mask[port] & (1u << i)))
            continue;
        padUpdate(pad);
        sb = padGetButtons(pad);
        sl = padGetStickPos(pad, 0);
        sr = padGetStickPos(pad, 1);
        style = padGetStyleSet(pad);
        /* A single Joy-Con (single mode): sideways, one stick. */
        if (!(style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld
                       | HidNpadStyleTag_NpadJoyDual))
                && (style & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight))) {
            nx_sideways(style, &sb, &sl, sl, sr);
            sr.x = sr.y = 0;
        }
        /* Two slots on one player: buttons of both, the stick moved more. */
        b |= sb;
        if (stick_mag(sl) > stick_mag(l)) l = sl;
        if (stick_mag(sr) > stick_mag(r)) r = sr;
    }
    mutexUnlock(&s_lock);

    if (!mask[port])
        return 0;
    if (xbox_OverlayMenuOpen && xbox_OverlayMenuOpen()) {
        b = 0;
        l.x = l.y = r.x = r.y = 0;
    }

    *digital = 0;
    if (b & HidNpadButton_Up)     *digital |= 0x0001;
    if (b & HidNpadButton_Down)   *digital |= 0x0002;
    if (b & HidNpadButton_Left)   *digital |= 0x0004;
    if (b & HidNpadButton_Right)  *digital |= 0x0008;
    if (b & HidNpadButton_Plus)   *digital |= 0x0010;   /* Start */
    if (b & HidNpadButton_Minus)  *digital |= 0x0020;   /* Back */
    if (b & HidNpadButton_StickL) *digital |= 0x0040;
    if (b & HidNpadButton_StickR) *digital |= 0x0080;

    memset(analog, 0, 8);
    if (s_positional) {
        analog[NX_XBOX_A] = (b & HidNpadButton_B)  ? 255 : 0;
        analog[NX_XBOX_B] = (b & HidNpadButton_A)  ? 255 : 0;
        analog[NX_XBOX_X] = (b & HidNpadButton_Y)  ? 255 : 0;
        analog[NX_XBOX_Y] = (b & HidNpadButton_X)  ? 255 : 0;
    } else {
        analog[NX_XBOX_A] = (b & HidNpadButton_A)  ? 255 : 0;
        analog[NX_XBOX_B] = (b & HidNpadButton_B)  ? 255 : 0;
        analog[NX_XBOX_X] = (b & HidNpadButton_X)  ? 255 : 0;
        analog[NX_XBOX_Y] = (b & HidNpadButton_Y)  ? 255 : 0;
    }
    analog[NX_XBOX_BLACK] = (b & HidNpadButton_R)  ? 255 : 0;
    analog[NX_XBOX_WHITE] = (b & HidNpadButton_L)  ? 255 : 0;
    analog[NX_XBOX_LT]    = (b & HidNpadButton_ZL) ? 255 : 0;
    analog[NX_XBOX_RT]    = (b & HidNpadButton_ZR) ? 255 : 0;

    /* libnx sticks are +-32767 with +y up, the Xbox's convention too. */
    thumbs[0] = (int16_t)l.x;
    thumbs[1] = (int16_t)l.y;
    thumbs[2] = (int16_t)r.x;
    thumbs[3] = (int16_t)r.y;
    return 1;
}

/* Vibration handles for one input source, re-fetched when its style changes
 * (Joy-Con pair swapped for a Pro Controller, say). */
typedef struct {
    HidNpadIdType            id;
    u32                      style;     /* HidNpadStyleTag, 0 = none */
    s32                      count;
    HidVibrationDeviceHandle handles[2];
} NxRumbleTarget;

static int nx_rumble_refresh(NxRumbleTarget *t, int active)
{
    u32 styles = active ? hidGetNpadStyleSet(t->id) : 0;
    u32 style = 0;
    s32 count = 2;

    if (t->id == HidNpadIdType_Handheld) {
        if (styles & HidNpadStyleTag_NpadHandheld) style = HidNpadStyleTag_NpadHandheld;
    } else if (styles & HidNpadStyleTag_NpadFullKey) {
        style = HidNpadStyleTag_NpadFullKey;
    } else if (styles & HidNpadStyleTag_NpadJoyDual) {
        style = HidNpadStyleTag_NpadJoyDual;
    } else if (styles & HidNpadStyleTag_NpadJoyLeft) {
        style = HidNpadStyleTag_NpadJoyLeft;  count = 1;
    } else if (styles & HidNpadStyleTag_NpadJoyRight) {
        style = HidNpadStyleTag_NpadJoyRight; count = 1;
    }
    if (style != t->style) {
        t->style = style;
        t->count = 0;
        if (style && R_SUCCEEDED(hidInitializeVibrationDevices(t->handles,
                                        count, t->id, (HidNpadStyleTag)style)))
            t->count = count;
    }
    return t->count;
}

/* The same vibration on every slot of `slots`. Called with s_lock held. */
static void nx_rumble_send(unsigned slots, uint16_t left, uint16_t right)
{
    static NxRumbleTarget targets[NX_SRCS];
    HidVibrationDeviceHandle handles[2 * NX_SRCS];
    HidVibrationValue values[2 * NX_SRCS];
    HidVibrationValue v;
    s32 n = 0;
    int i, k;

    /* Standard HD rumble resonances: 160 Hz low band, 320 Hz high band. */
    v.amp_low   = (float)left  / 65535.0f;
    v.freq_low  = 160.0f;
    v.amp_high  = (float)right / 65535.0f;
    v.freq_high = 320.0f;
    for (i = 0; i < NX_SRCS; i++) {
        int c;
        if (!(slots & (1u << i)))
            continue;
        targets[i].id = s_src_id[i];
        c = nx_rumble_refresh(&targets[i], 1);
        for (k = 0; k < c; k++) {
            handles[n] = targets[i].handles[k];
            values[n] = v;
            n++;
        }
    }
    if (n)
        hidSendVibrationValues(handles, values, n);
}

void xbox_nx_pad_rumble(unsigned port, uint16_t left, uint16_t right)
{
    static int disabled = -1;
    unsigned mask[NX_PADS];

    if (port >= NX_PADS)
        return;
    if (disabled < 0) {
        const char *e = getenv("RECOMP_RUMBLE");
        disabled = e && strcmp(e, "0") == 0;
    }
    if (disabled)
        return;

    mutexLock(&s_lock);
    if (!s_ready) {                       /* no pad read yet: nothing to shake */
        mutexUnlock(&s_lock);
        return;
    }
    nx_assign(mask);
    nx_rumble_send(mask[port], left, right);
    mutexUnlock(&s_lock);
}
#endif

//=============================================================================
//
// PSP controls for AGS: a virtual mouse plus a few keys.
//   analog stick  cursor, with acceleration
//   d-pad         fine cursor moves (1 px per tap, slow glide while held)
//   Cross         left mouse button        Circle  right mouse button
//   Square        Space                    Triangle Enter
//   Start         Esc (the game's menu)    Select   Tab (inventory in many games)
//   L / R         jump the cursor to the previous / next interactive thing in the room
//   L + R + Start held 1 s: quit to the launcher (or the XMB)
// A game's controls.cfg (PSPURP format, docs/CONTROLS.md in pspurp-launcher) remaps the buttons:
//   click:left/right/middle, key:<name>, cursor:up/down/left/right/prev/next, none; stick = mouse/dpad/off.
//   Without the file everything above is unchanged. Reserved: Select+L, Select+Square/Triangle, L+R+Start, HOME.
//   The HOME menu's Controls page rewrites controls.cfg and signals (PSPURP_CTL event flag): the mapping is rebuilt
//   live, held buttons released first; buttons still held across the swap stay silent until let go.
// Events are pushed into SDL's queue in window coordinates (480x272), the same way AGS
// emulates a mouse for touch screens, so the engine sees an ordinary mouse.
//
//=============================================================================
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP

#include <pspkernel.h>
#include <pspctrl.h>
#include <math.h>
#include <SDL.h>
#include "ac/sys_events.h"
#include "platform/psp/psp_system.h"
#include "platform/psp/lastrun.h"
#include "platform/psp/pspurp_remote.h"
#include "platform/psp/pspurp_controls.h"
#include "platform/psp/psp_textscale.h"

using namespace AGS::Common;

// implemented in ac/psp_hotspots.cpp: fills window-space points of the interactive things on screen
int psp_collect_targets(int *xy, int max);

static bool inited;
static float cur_x = 240.f, cur_y = 136.f;
static int last_sent_x = -1, last_sent_y = -1;
static unsigned prev_buttons;
static SceUInt64 last_t, combo_t0, dpad_t0;
static int win_w = 480, win_h = 272;

static void push_motion(int x, int y)
{
    SDL_Event evt = {};
    evt.type = SDL_MOUSEMOTION;
    evt.motion.which = 0;
    evt.motion.x = x;
    evt.motion.y = y;
    evt.motion.xrel = last_sent_x < 0 ? 0 : x - last_sent_x;
    evt.motion.yrel = last_sent_y < 0 ? 0 : y - last_sent_y;
    SDL_PushEvent(&evt);
    last_sent_x = x;
    last_sent_y = y;
}

static void push_button(bool down, int button)
{
    SDL_Event evt = {};
    evt.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    evt.button.which = 0;
    evt.button.state = down ? SDL_PRESSED : SDL_RELEASED;
    evt.button.button = button;
    evt.button.clicks = 1;
    evt.button.x = (int)cur_x;
    evt.button.y = (int)cur_y;
    SDL_PushEvent(&evt);
}

static void push_key(bool down, eAGSKeyCode key)
{
    if (down) ags_simulate_keydown(key);
    else ags_simulate_keyup(key);
    // printable/Enter/Esc/Tab also need a text event for "new" key handling? AGS maps
    // these keys from SDL_KEYDOWN itself; nothing more needed.
}

// L / R: when the cursor sits on a target, go to the previous / next one (wrapping);
// otherwise to the target nearest the cursor
static void jump_target(int dir)
{
    int xy[2 * 64];
    int n = psp_collect_targets(xy, 64);
    if (n <= 0) return;
    int on = -1, nearest = 0;
    long best = -1;
    for (int i = 0; i < n; i++) {
        long dx = xy[2 * i] - (long)cur_x, dy = xy[2 * i + 1] - (long)cur_y;
        long d = dx * dx + dy * dy;
        if (d <= 16 && on < 0) on = i;
        if (best < 0 || d < best) { best = d; nearest = i; }
    }
    int t = on >= 0 ? (on + dir + n) % n : nearest;
    cur_x = (float)xy[2 * t];
    cur_y = (float)xy[2 * t + 1];
}


// ---- per-game controls.cfg: per-input action lists, built once at the first poll
enum { ACT_CLICK, ACT_KEY, ACT_NUDGE, ACT_JUMP };
enum { STICK_MOUSE, STICK_DPAD, STICK_OFF };
struct InAct { unsigned char type; int arg; };
static bool ctl_on;
static int ctl_stick = STICK_MOUSE;
static InAct ctl_act[PCTL_N][2 * PCTL_MAX_ACTS];
static int ctl_n[PCTL_N];
static SceUInt64 ctl_t0[PCTL_N];
static unsigned ctl_mute;   // buttons held across a live reload: ignored until released
static bool select_chord, chord_sq, chord_tri;   // Select chords (both modes)
static eAGSKeyCode square_key = eAGSKeyCodeSpace, triangle_key = eAGSKeyCodeReturn;   // built-in mode keys held

static int ags_key_by_name(const char *n)
{
    static const struct { const char *name; int code; } named[] = {
        {"space", eAGSKeyCodeSpace}, {"return", eAGSKeyCodeReturn}, {"enter", eAGSKeyCodeReturn},
        {"escape", eAGSKeyCodeEscape}, {"esc", eAGSKeyCodeEscape}, {"tab", eAGSKeyCodeTab},
        {"backspace", eAGSKeyCodeBackspace}, {"up", eAGSKeyCodeUpArrow}, {"down", eAGSKeyCodeDownArrow},
        {"left", eAGSKeyCodeLeftArrow}, {"right", eAGSKeyCodeRightArrow}, {"home", eAGSKeyCodeHome},
        {"end", eAGSKeyCodeEnd}, {"pageup", eAGSKeyCodePageUp}, {"pagedown", eAGSKeyCodePageDown},
        {"insert", eAGSKeyCodeInsert}, {"delete", eAGSKeyCodeDelete},
        {"f1", eAGSKeyCodeF1}, {"f2", eAGSKeyCodeF2}, {"f3", eAGSKeyCodeF3}, {"f4", eAGSKeyCodeF4},
        {"f5", eAGSKeyCodeF5}, {"f6", eAGSKeyCodeF6}, {"f7", eAGSKeyCodeF7}, {"f8", eAGSKeyCodeF8},
        {"f9", eAGSKeyCodeF9}, {"f10", eAGSKeyCodeF10}, {"f11", eAGSKeyCodeF11}, {"f12", eAGSKeyCodeF12},
    };
    for (const auto &k : named) if (pctl_strieq(n, k.name)) return k.code;
    if (n[0] && !n[1]) {
        char ch = n[0];
        if (ch >= 'a' && ch <= 'z') return eAGSKeyCodeA + (ch - 'a');
        if (ch >= 'A' && ch <= 'Z') return eAGSKeyCodeA + (ch - 'A');
        if (ch >= '0' && ch <= '9') return eAGSKeyCode0 + (ch - '0');
    }
    return -1;
}

static void ctl_add(int i, const char *value)
{
    const char *p = value;
    pspurp_action a;
    while (pspurp_action_next(&p, &a) && ctl_n[i] < 2 * PCTL_MAX_ACTS) {
        InAct x = { 0, 0 };
        bool ok = false;
        if (pctl_strieq(a.kind, "click")) {
            static const char *const names[] = { "left", "middle", "right" };
            static const int btn[] = { SDL_BUTTON_LEFT, SDL_BUTTON_MIDDLE, SDL_BUTTON_RIGHT };
            for (int k = 0; k < 3; k++) if (pctl_strieq(a.arg, names[k])) { x.type = ACT_CLICK; x.arg = btn[k]; ok = true; }
        } else if (pctl_strieq(a.kind, "key")) {
            x.type = ACT_KEY; x.arg = ags_key_by_name(a.arg); ok = x.arg >= 0;
        } else if (pctl_strieq(a.kind, "cursor")) {
            static const char *const dirs[] = { "up", "down", "left", "right" };
            for (int d = 0; d < 4; d++) if (pctl_strieq(a.arg, dirs[d])) { x.type = ACT_NUDGE; x.arg = d; ok = true; }
            if (pctl_strieq(a.arg, "prev")) { x.type = ACT_JUMP; x.arg = -1; ok = true; }
            if (pctl_strieq(a.arg, "next")) { x.type = ACT_JUMP; x.arg = 1; ok = true; }
        } else continue;   // "none" and other engines' actions
        if (!ok) { lr_printf("note", "controls: unknown %s:%s", a.kind, a.arg); continue; }
        ctl_act[i][ctl_n[i]++] = x;
    }
}

// (re)builds the mapping from the game's controls.cfg; returns the preset id for the log
static const char *ctl_load(void)
{
    static pspurp_controls c;
    ctl_on = false;
    ctl_stick = STICK_MOUSE;
    for (int i = 0; i < PCTL_N; i++) ctl_n[i] = 0;
    if (!pspurp_controls_load(&c, psp_game_dir(), "ags")) return "built-in";   // no controls.cfg: built-in behaviour
    pspurp_controls_fill(&c, pspurp_controls_default_preset("ags"), 0);  // inputs still unset: today's defaults
    for (int i = 0; i < PCTL_N; i++) {
        ctl_add(i, c.act[i]);
        if (c.mouse_act[i][0]) ctl_add(i, c.mouse_act[i]);   // the AGS virtual mouse is always on
    }
    if (pctl_strieq(c.stick, "dpad")) ctl_stick = STICK_DPAD;
    else if (pctl_strieq(c.stick, "off")) ctl_stick = STICK_OFF;
    ctl_on = true;
    lr_printf("note", "controls: %s (preset %s, stick %s) CROSS=%s CIRCLE=%s", c.name[0] ? c.name : "game",
              c.preset[0] ? c.preset : "-", c.stick[0] ? c.stick : "mouse", c.act[PCTL_CROSS], c.act[PCTL_CIRCLE]);
    return c.preset[0] ? c.preset : "-";
}

static void ctl_fire(int i, bool down)
{
    static const float nx[4] = { 0, 0, -1, 1 }, ny[4] = { -1, 1, 0, 0 };
    for (int k = 0; k < ctl_n[i]; k++) {
        const InAct &x = ctl_act[i][k];
#ifdef PCTL_RELOAD_SELFTEST
        if (down) lr_printf("note", "ctl: %s -> %s %d", pspurp_ctl_names[i],
                            x.type == ACT_CLICK ? "click" : x.type == ACT_KEY ? "key" : x.type == ACT_NUDGE ? "nudge" : "jump", x.arg);
#endif
        switch (x.type) {
        case ACT_CLICK: push_button(down, x.arg); break;
        case ACT_KEY: push_key(down, (eAGSKeyCode)x.arg); break;
        case ACT_NUDGE: if (down) { cur_x += nx[x.arg]; cur_y += ny[x.arg]; } break;
        case ACT_JUMP: if (down) jump_target(x.arg); break;
        }
    }
}

// held cursor:<dir> inputs glide at 60 px/s after 250 ms, like the d-pad
static void ctl_glide(unsigned b, SceUInt64 now, float dt)
{
    static const float nx[4] = { 0, 0, -1, 1 }, ny[4] = { -1, 1, 0, 0 };
    for (int i = 0; i < PCTL_N; i++) {
        if (!(b & pspurp_ctl_masks[i]) || now - ctl_t0[i] <= 250000ULL) continue;
        for (int k = 0; k < ctl_n[i]; k++)
            if (ctl_act[i][k].type == ACT_NUDGE) {
                cur_x += nx[ctl_act[i][k].arg] * 60.f * dt;
                cur_y += ny[ctl_act[i][k].arg] * 60.f * dt;
            }
    }
}

// live reload: let go of everything the old mapping holds down, so no click / key sticks across the swap
static void release_held(unsigned held)
{
    held &= ~ctl_mute;
    if (ctl_on) {
        for (int i = 0; i < PCTL_N; i++) {
            if (i == PCTL_SELECT || !(held & pspurp_ctl_masks[i])) continue;   // Select fires on release only
            if ((i == PCTL_SQUARE && chord_sq) || (i == PCTL_TRIANGLE && chord_tri))
                push_key(false, i == PCTL_SQUARE ? eAGSKeyCodeF5 : eAGSKeyCodeF7);
            else ctl_fire(i, false);
        }
    } else {
        if (held & PSP_CTRL_CROSS) push_button(false, SDL_BUTTON_LEFT);
        if (held & PSP_CTRL_CIRCLE) push_button(false, SDL_BUTTON_RIGHT);
        if (held & PSP_CTRL_START) push_key(false, eAGSKeyCodeEscape);
        if (held & PSP_CTRL_SQUARE) push_key(false, square_key);
        if (held & PSP_CTRL_TRIANGLE) push_key(false, triangle_key);
    }
    chord_sq = chord_tri = false;
    select_chord = true;   // a Select held across the swap sends nothing on release
}

extern "C" volatile unsigned psp_resume_gen;

extern "C" void psp_input_poll(void)
{
    if (psp_quit_requested()) psp_leave("home");
    static unsigned seen_resume;
    if (psp_resume_gen != seen_resume) {
        seen_resume = psp_resume_gen;
        lr_printf("note", "resumed from sleep (%u)", seen_resume);
    }
    SceUInt64 now = sceKernelGetSystemTimeWide();
    if (!inited) {
        sceCtrlSetSamplingCycle(0);
        sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
        inited = true;
        last_t = now;
        ctl_load();
        pspurp_controls_watch(psp_game_dir());
    }
    float dt = (float)(now - last_t) / 1000000.f;
    if (dt > 0.1f) dt = 0.1f;
    last_t = now;

    SceCtrlData pad;
    if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) return;
    pspurp_remote_apply(&pad);   // PSPURP developer mode: buttons / stick sent from the PC (press.sh, stick.sh)
    unsigned b = pad.Buttons;
    if (ctl_on && ctl_stick == STICK_DPAD) {   // the stick drives the UP/DOWN/LEFT/RIGHT inputs
        int sx = (int)pad.Lx - 128, sy = (int)pad.Ly - 128;
        if (sx < -64) b |= PSP_CTRL_LEFT;
        if (sx > 64) b |= PSP_CTRL_RIGHT;
        if (sy < -64) b |= PSP_CTRL_UP;
        if (sy > 64) b |= PSP_CTRL_DOWN;
    }
    if (pspurp_controls_changed()) {   // the HOME menu rewrote controls.cfg
        release_held(prev_buttons);
        const char *preset = ctl_load();
        lr_printf("note", "controls: reloaded (preset %s)", preset);
        psp_text::load();   // the HOME menu's text size is signalled the same way (display.cfg)
        ctl_mute = prev_buttons = b;
    }
    ctl_mute &= b;
    const unsigned pressed = b & ~prev_buttons, released = prev_buttons & ~b & ~ctl_mute;
    const unsigned live = b & ~ctl_mute;   // held, and pressed since the last reload

    // quit combo: L + R + Start held 1 s
    const unsigned combo = PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER | PSP_CTRL_START;
    if ((b & combo) == combo) {
        if (!combo_t0) combo_t0 = now;
        else if (now - combo_t0 > 1000000ULL) {
            lr_line("note", "L+R+Start held: quit");
            psp_leave("quit");
        }
    } else combo_t0 = 0;
    const bool in_combo = (b & (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER)) == (PSP_CTRL_LTRIGGER | PSP_CTRL_RTRIGGER);

    // the game may have moved the mouse itself (Mouse.SetPosition)
    if (last_sent_x >= 0 && (sys_mouse_x != last_sent_x || sys_mouse_y != last_sent_y)) {
        cur_x = (float)sys_mouse_x;
        cur_y = (float)sys_mouse_y;
        last_sent_x = sys_mouse_x;
        last_sent_y = sys_mouse_y;
    }

    // analog stick: dead zone, then a quadratic curve up to ~360 px/s
    float ax = ((int)pad.Lx - 128) / 127.f, ay = ((int)pad.Ly - 128) / 127.f;
    float mag = sqrtf(ax * ax + ay * ay);
    const float dz = 0.28f;
    if (mag > dz && (!ctl_on || ctl_stick == STICK_MOUSE)) {
        float m = (mag - dz) / (1.f - dz);
        if (m > 1.f) m = 1.f;
        float speed = 40.f + 320.f * m * m;
        cur_x += ax / mag * m * speed * dt;
        cur_y += ay / mag * m * speed * dt;
    }
    if (ctl_on) {
        // Select chords stay reserved: Select+L screen mode, Select+Square F5, Select+Triangle F7;
        // L / R / Start actions are held back while L+R are down (quit combo); Select's action fires on release.
        if (pressed & PSP_CTRL_SELECT) select_chord = false;
        const bool select_held = (b & PSP_CTRL_SELECT) != 0;
        if (select_held && (pressed & PSP_CTRL_LTRIGGER)) {
            select_chord = true;
            psp_screen_cycle();
        }
        for (int i = 0; i < PCTL_N; i++) {
            const unsigned m = pspurp_ctl_masks[i];
            if (!((pressed | released) & m)) continue;
            const bool down = (pressed & m) != 0;
            if (down) ctl_t0[i] = now;
            if (i == PCTL_SELECT) {
                if (!down && !select_chord) { ctl_fire(i, true); ctl_fire(i, false); }
                continue;
            }
            if (i == PCTL_SQUARE || i == PCTL_TRIANGLE) {
                bool &chord = i == PCTL_SQUARE ? chord_sq : chord_tri;
                const eAGSKeyCode fk = i == PCTL_SQUARE ? eAGSKeyCodeF5 : eAGSKeyCodeF7;
                if (down) chord = select_held;
                if (chord) {
                    select_chord = true;
                    push_key(down, fk);
                    continue;
                }
            }
            if (down && (i == PCTL_L || i == PCTL_R) && (in_combo || select_held)) continue;
            if (down && i == PCTL_START && in_combo) continue;
            ctl_fire(i, down);
        }
        ctl_glide(live, now, dt);
        if (cur_x < 0) cur_x = 0;
        if (cur_y < 0) cur_y = 0;
        if (cur_x > win_w - 1) cur_x = (float)(win_w - 1);
        if (cur_y > win_h - 1) cur_y = (float)(win_h - 1);
        if ((int)cur_x != last_sent_x || (int)cur_y != last_sent_y)
            push_motion((int)cur_x, (int)cur_y);
        prev_buttons = b;
        return;
    }
    // d-pad: 1 px per tap; held > 250 ms glides at 60 px/s
    const unsigned dp = PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_UP | PSP_CTRL_DOWN;
    if (pressed & dp) {
        dpad_t0 = now;
        if (pressed & PSP_CTRL_LEFT) cur_x -= 1.f;
        if (pressed & PSP_CTRL_RIGHT) cur_x += 1.f;
        if (pressed & PSP_CTRL_UP) cur_y -= 1.f;
        if (pressed & PSP_CTRL_DOWN) cur_y += 1.f;
    } else if ((live & dp) && now - dpad_t0 > 250000ULL) {
        float s = 60.f * dt;
        if (live & PSP_CTRL_LEFT) cur_x -= s;
        if (live & PSP_CTRL_RIGHT) cur_x += s;
        if (live & PSP_CTRL_UP) cur_y -= s;
        if (live & PSP_CTRL_DOWN) cur_y += s;
    }
    // Select+L: next screen mode. Select alone still sends Tab, on release, unless L was used meanwhile.
    if (pressed & PSP_CTRL_SELECT) select_chord = false;
    const bool select_held = (b & PSP_CTRL_SELECT) != 0;
    if (select_held && (pressed & PSP_CTRL_LTRIGGER)) {
        select_chord = true;
        psp_screen_cycle();
    }
    if (!in_combo && !select_held) {
        if (pressed & PSP_CTRL_LTRIGGER) jump_target(-1);
        if (pressed & PSP_CTRL_RTRIGGER) jump_target(1);
    }
    if (cur_x < 0) cur_x = 0;
    if (cur_y < 0) cur_y = 0;
    if (cur_x > win_w - 1) cur_x = (float)(win_w - 1);
    if (cur_y > win_h - 1) cur_y = (float)(win_h - 1);
    if ((int)cur_x != last_sent_x || (int)cur_y != last_sent_y)
        push_motion((int)cur_x, (int)cur_y);

    if (pressed & PSP_CTRL_CROSS) push_button(true, SDL_BUTTON_LEFT);
    if (released & PSP_CTRL_CROSS) push_button(false, SDL_BUTTON_LEFT);
    if (pressed & PSP_CTRL_CIRCLE) push_button(true, SDL_BUTTON_RIGHT);
    if (released & PSP_CTRL_CIRCLE) push_button(false, SDL_BUTTON_RIGHT);
    if (!in_combo) {
        if (pressed & PSP_CTRL_START) push_key(true, eAGSKeyCodeEscape);
        if (released & PSP_CTRL_START) push_key(false, eAGSKeyCodeEscape);
    }
    if ((released & PSP_CTRL_SELECT) && !select_chord) {
        push_key(true, eAGSKeyCodeTab);
        push_key(false, eAGSKeyCodeTab);
    }
    // Select+Square = F5 (save), Select+Triangle = F7 (restore): the usual AGS keys, for games that use them
    if (pressed & PSP_CTRL_SQUARE) {
        square_key = select_held ? eAGSKeyCodeF5 : eAGSKeyCodeSpace;
        if (select_held) select_chord = true;
        push_key(true, square_key);
    }
    if (released & PSP_CTRL_SQUARE) push_key(false, square_key);
    if (pressed & PSP_CTRL_TRIANGLE) {
        triangle_key = select_held ? eAGSKeyCodeF7 : eAGSKeyCodeReturn;
        if (select_held) select_chord = true;
        push_key(true, triangle_key);
    }
    if (released & PSP_CTRL_TRIANGLE) push_key(false, triangle_key);
    prev_buttons = b;
}

#endif // AGS_PLATFORM_OS_PSP

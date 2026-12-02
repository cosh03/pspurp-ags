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
    }
    float dt = (float)(now - last_t) / 1000000.f;
    if (dt > 0.1f) dt = 0.1f;
    last_t = now;

    SceCtrlData pad;
    if (sceCtrlPeekBufferPositive(&pad, 1) <= 0) return;
    pspurp_remote_apply(&pad);   // PSPURP developer mode: buttons / stick sent from the PC (press.sh, stick.sh)
    const unsigned b = pad.Buttons;
    const unsigned pressed = b & ~prev_buttons, released = prev_buttons & ~b;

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
    if (mag > dz) {
        float m = (mag - dz) / (1.f - dz);
        if (m > 1.f) m = 1.f;
        float speed = 40.f + 320.f * m * m;
        cur_x += ax / mag * m * speed * dt;
        cur_y += ay / mag * m * speed * dt;
    }
    // d-pad: 1 px per tap; held > 250 ms glides at 60 px/s
    const unsigned dp = PSP_CTRL_LEFT | PSP_CTRL_RIGHT | PSP_CTRL_UP | PSP_CTRL_DOWN;
    if (pressed & dp) {
        dpad_t0 = now;
        if (pressed & PSP_CTRL_LEFT) cur_x -= 1.f;
        if (pressed & PSP_CTRL_RIGHT) cur_x += 1.f;
        if (pressed & PSP_CTRL_UP) cur_y -= 1.f;
        if (pressed & PSP_CTRL_DOWN) cur_y += 1.f;
    } else if ((b & dp) && now - dpad_t0 > 250000ULL) {
        float s = 60.f * dt;
        if (b & PSP_CTRL_LEFT) cur_x -= s;
        if (b & PSP_CTRL_RIGHT) cur_x += s;
        if (b & PSP_CTRL_UP) cur_y -= s;
        if (b & PSP_CTRL_DOWN) cur_y += s;
    }
    // Select+L: next screen mode. Select alone still sends Tab, on release, unless L was used meanwhile.
    static bool select_chord;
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
    static eAGSKeyCode square_key = eAGSKeyCodeSpace, triangle_key = eAGSKeyCodeReturn;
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

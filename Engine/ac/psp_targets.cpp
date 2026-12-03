//=============================================================================
//
// PSP: interactive things on screen for the L / R cursor jumps (psp_input.cpp).
// Returns window-space points (480x272) of clickable GUI controls, characters,
// objects and enabled hotspots, sorted left to right.
//
//=============================================================================
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP

#include <algorithm>
#include <vector>
#include "ac/characterinfo.h"
#include "ac/characterextras.h"
#include "ac/game.h"
#include "ac/gamesetupstruct.h"
#include "ac/gamestate.h"
#include "ac/gui.h"
#include "ac/roomobject.h"
#include "ac/roomstatus.h"
#include "game/roomstruct.h"
#include "gfx/bitmap.h"
#include "gui/guimain.h"
#include "main/graphics_mode.h"

using namespace AGS::Common;
using namespace AGS::Engine;

extern GameSetupStruct game;
extern RoomStruct thisroom;
extern RoomStatus *croom;

// hotspot points, computed once per room load (a mask pixel of the hotspot nearest its centroid)
static int hs_room = -1;
static const void *hs_mask = nullptr;
static int hs_x[MAX_ROOM_HOTSPOTS], hs_y[MAX_ROOM_HOTSPOTS];
static bool hs_has[MAX_ROOM_HOTSPOTS];

static void compute_hotspots()
{
    Bitmap *mask = thisroom.HotspotMask.get();
    if (hs_room == displayed_room && hs_mask == mask)
        return;
    hs_room = displayed_room;
    hs_mask = mask;
    std::fill(hs_has, hs_has + MAX_ROOM_HOTSPOTS, false);
    if (!mask || mask->GetColorDepth() != 8)
        return;
    const int w = mask->GetWidth(), h = mask->GetHeight();
    static long sx[MAX_ROOM_HOTSPOTS], sy[MAX_ROOM_HOTSPOTS], n[MAX_ROOM_HOTSPOTS];
    std::fill(sx, sx + MAX_ROOM_HOTSPOTS, 0);
    std::fill(sy, sy + MAX_ROOM_HOTSPOTS, 0);
    std::fill(n, n + MAX_ROOM_HOTSPOTS, 0);
    for (int y = 0; y < h; ++y)
    {
        const uint8_t *row = mask->GetScanLine(y);
        for (int x = 0; x < w; ++x)
        {
            const int id = row[x];
            if (id > 0 && id < MAX_ROOM_HOTSPOTS) { sx[id] += x; sy[id] += y; n[id]++; }
        }
    }
    static long best[MAX_ROOM_HOTSPOTS];
    for (int id = 1; id < MAX_ROOM_HOTSPOTS; ++id)
    {
        if (!n[id]) continue;
        sx[id] /= n[id]; sy[id] /= n[id];
        best[id] = -1;
    }
    for (int y = 0; y < h; ++y)
    {
        const uint8_t *row = mask->GetScanLine(y);
        for (int x = 0; x < w; ++x)
        {
            const int id = row[x];
            if (id <= 0 || id >= MAX_ROOM_HOTSPOTS || !n[id]) continue;
            const long d = (x - sx[id]) * (x - sx[id]) + (y - sy[id]) * (y - sy[id]);
            if (best[id] < 0 || d < best[id]) { best[id] = d; hs_x[id] = x; hs_y[id] = y; }
        }
    }
    const int res = std::max(1, (int)thisroom.MaskResolution);
    for (int id = 1; id < MAX_ROOM_HOTSPOTS; ++id)
    {
        if (!n[id]) continue;
        hs_has[id] = true;
        hs_x[id] = hs_x[id] * res + res / 2;
        hs_y[id] = hs_y[id] * res + res / 2;
    }
}

struct Pt { int x, y; };

static bool to_window_from_screen(int sx, int sy, const Rect &vp, Pt &out)
{
    out.x = GameScaling.X.ScalePt(sx + vp.Left);
    out.y = GameScaling.Y.ScalePt(sy + vp.Top);
    return out.x >= 0 && out.y >= 0 && out.x < 480 && out.y < 272;
}

static void add_room_point(std::vector<Pt> &pts, int rx, int ry)
{
    const Point sp = play.RoomToScreen(rx, ry);
    const Rect vp = play.GetMainViewport();
    if (sp.X < 0 || sp.Y < 0 || sp.X >= vp.GetWidth() || sp.Y >= vp.GetHeight())
        return;
    Pt p;
    if (to_window_from_screen(sp.X, sp.Y, vp, p))
        pts.push_back(p);
}

int psp_collect_targets(int *xy, int max)
{
    std::vector<Pt> pts;
    const Rect uivp = play.GetUIViewport();
    // GUI controls (buttons, inventory windows, sliders, lists ...) on visible clickable GUIs
    for (auto &gui : guis)
    {
        if (!gui.IsDisplayed() || !gui.IsClickable() || gui.GetPopupStyle() == kGUIPopupMouseY)
            continue;
        for (int i = 0; i < gui.GetControlCount(); ++i)
        {
            GUIObject *c = gui.GetControl(i);
            if (!c || !c->IsVisible() || !c->IsEnabled() || !c->IsClickable())
                continue;
            Pt p;
            if (to_window_from_screen(gui.GetX() + c->GetX() + c->GetWidth() / 2,
                    gui.GetY() + c->GetY() + c->GetHeight() / 2, uivp, p))
                pts.push_back(p);
        }
    }
    if (displayed_room >= 0 && croom)
    {
        // characters in this room
        for (size_t i = 0; i < game.chars.size(); ++i)
        {
            const CharacterInfo &ch = game.chars[i];
            if (ch.room != displayed_room || !ch.on || (ch.flags & CHF_NOINTERACT))
                continue;
            const int h = i < charextra.size() ? charextra[i].height : 20;
            add_room_point(pts, ch.x, ch.y - h / 2);
        }
        // objects
        for (uint32_t i = 0; i < croom->numobj && i < croom->obj.size(); ++i)
        {
            const RoomObject &o = croom->obj[i];
            if (!o.on || (o.flags & OBJF_NOINTERACT))
                continue;
            add_room_point(pts, o.x + o.last_width / 2, o.y - o.last_height / 2);
        }
        // hotspots
        compute_hotspots();
        for (int id = 1; id < MAX_ROOM_HOTSPOTS && id < (int)thisroom.HotspotCount; ++id)
        {
            if (!hs_has[id] || !croom->hotspot[id].Enabled)
                continue;
            add_room_point(pts, hs_x[id], hs_y[id]);
        }
    }
    // reading order: top to bottom, left to right
    std::sort(pts.begin(), pts.end(), [](const Pt &a, const Pt &b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
    // drop near-duplicates
    int n = 0;
    for (size_t i = 0; i < pts.size() && n < max; ++i)
    {
        bool dup = false;
        for (int j = 0; j < n; ++j)
            if (std::abs(xy[2 * j] - pts[i].x) < 3 && std::abs(xy[2 * j + 1] - pts[i].y) < 3) { dup = true; break; }
        if (dup) continue;
        xy[2 * n] = pts[i].x;
        xy[2 * n + 1] = pts[i].y;
        n++;
    }
    return n;
}

// --- sprite prefetch requests ------------------------------------------------
#include "ac/spritecache.h"
#include "ac/view.h"
#include "platform/psp/psp_prefetch.h"
extern SpriteCache spriteset;
extern std::vector<ViewStruct> views;
bool psp_texture_cached(int sprite_id); // ac/draw.cpp

static void request_frames(int view, int loop, int frame, int ahead)
{
    if (view < 0 || (size_t)view >= views.size()) return;
    const ViewStruct &v = views[view];
    if (loop < 0 || loop >= (int)v.loops.size()) return;
    const ViewLoopNew &l = v.loops[loop];
    if (l.frames.empty()) return;
    for (int k = 1; k <= ahead; ++k)
    {
        const int f = (frame + k) % (int)l.frames.size();
        const int pic = l.frames[f].pic;
        // already in memory as a sprite or as a texture: no load will come, a request would only hold memory
        if (pic <= 0 || spriteset.IsSpriteLoaded(pic) || psp_texture_cached(pic) || !spriteset.IsAssetSprite(pic))
            continue;
        soff_t off;
        size_t len;
        if (spriteset.GetSpriteFileRange(pic, off, len))
            psp_prefetch_request(pic, off, (unsigned)len);
    }
}

extern "C" void psp_prefetch_tick(void)
{
    if (displayed_room < 0 || !croom)
        return;
    for (size_t i = 0; i < game.chars.size(); ++i)
    {
        const CharacterInfo &ch = game.chars[i];
        if (ch.room != displayed_room || !ch.on)
            continue;
        if (ch.is_animating() || ch.walking)
            request_frames(ch.view, ch.loop, ch.frame, 3);
    }
    for (uint32_t i = 0; i < croom->numobj && i < croom->obj.size(); ++i)
    {
        const RoomObject &o = croom->obj[i];
        if (o.on && o.cycling)
            request_frames(o.view, o.loop, o.frame, 3);
    }
}

#endif // AGS_PLATFORM_OS_PSP

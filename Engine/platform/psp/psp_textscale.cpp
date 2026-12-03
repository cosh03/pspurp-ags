// PSPURP text size for floating text, see psp_textscale.h. The drawing side: gfx/ali3dpsp.cpp
// (psp_set_text_scale: drawn after the scaled blit, at screen resolution) and ac/draw.cpp (what is floating text).
#include "platform/psp/psp_textscale.h"
#include <cmath>
#include <cstdlib>
#include <vector>
#include "ac/gamesetupstruct.h"
#include "debug/out.h"
#include "font/fonts.h"
#include "gfx/ali3dpsp.h"
#include "platform/psp/lastrun.h"
#include "platform/psp/psp_system.h"
#include "util/ini_util.h"

using namespace AGS::Common;
extern GameSetupStruct game;

// Auto: a font shorter than this on the screen (font height x vertical screen scale, PSP pixels) is enlarged.
// Calibrated on the PSP screen: The Cabin's 640x400 labels came out about 6 px and were unreadable.
static const float PSP_TEXT_MIN_PX = 8.f;
static const float PSP_TEXT_MAX = 2.f;

namespace psp_text
{
static int mode_pct = 0; // 0 = auto, else the factor in percent (100 = off)
static std::vector<float> logged; // per font: screen scale the decision was logged for

static int parse(const String &v)
{
    if (v.IsEmpty()) return -1;
    if (v.CompareNoCase("auto") == 0) return 0;
    if (v.CompareNoCase("off") == 0 || v.CompareNoCase("none") == 0) return 100;
    String s = v;
    s.TrimRight('x');
    const float f = (float)atof(s.GetCStr());
    if (f >= 1.f && f <= 4.f) return (int)std::lround(f * 100);
    return -1;
}

void load()
{
    ConfigTree cfg;
    int m = -1;
    const char *from = "default";
    if (IniUtil::Read(String::FromFormat("%s/display.cfg", psp_game_dir()), cfg))
    {
        m = parse(cfg["display"]["text_scale"]);
        if (m >= 0) from = "display.cfg";
    }
    if (m < 0)
    {
        ConfigTree pc;
        if (IniUtil::Read(String::FromFormat("%s/psp.cfg", psp_game_dir()), pc))
        {
            m = parse(pc["graphics"]["text_scale"]);
            if (m >= 0) from = "psp.cfg";
        }
    }
    mode_pct = m < 0 ? 0 : m;
    logged.clear();
    if (mode_pct == 0)
        lr_printf("note", "textscale: auto (min %.0f px, max %.1fx) from %s", PSP_TEXT_MIN_PX, PSP_TEXT_MAX, from);
    else
        lr_printf("note", "textscale: %.2fx from %s", mode_pct / 100.f, from);
    Debug::Printf(kDbgMsg_Info, "PSP textscale: mode %d%% (%s)", mode_pct, from);
}

float factor(int font)
{
    static bool loaded;
    if (!loaded) { loaded = true; load(); }
    if (mode_pct == 100) return 1.f;
    const float ky = AGS::Engine::PSPGE::psp_screen_scale_y();
    if (ky <= 0.f || font < 0) return 1.f;
    static float summary_ky;
    if (summary_ky != ky)
    {
        // every font of the game once per screen scale: data for tuning the auto threshold
        summary_ky = ky;
        String line = String::FromFormat("textscale: screen %.3f fonts", ky);
        for (int i = 0; i < game.numfonts && i < 24; ++i)
            line.AppendFmt(" %d:%dpx", i, get_font_height(i));
        lr_line("note", line.GetCStr());
    }
    const int h = get_font_height(font);
    float f;
    if (mode_pct > 0)
        f = mode_pct / 100.f;
    else
    {
        const float on_screen = h * ky;
        f = (h > 0 && on_screen < PSP_TEXT_MIN_PX) ? PSP_TEXT_MIN_PX / on_screen : 1.f;
        // prefer whole screen pixels per font pixel (1:1, 2:1 = crisp) when that is at most 25% bigger
        if (f > 1.f)
        {
            const float t = f * ky, t_whole = std::ceil(t - 0.01f);
            if (t_whole <= t * 1.25f) f = t_whole / ky;
        }
        f = std::min(PSP_TEXT_MAX, f);
        if (f < 1.05f) f = 1.f;
    }
    if ((int)logged.size() <= font) logged.resize(font + 1, -1.f);
    if (logged[font] != ky)
    {
        logged[font] = ky;
        lr_printf("note", "textscale: font %d height %d px x screen %.3f = %.1f px -> %.2fx (%s)", font, h, ky,
            h * ky, f, mode_pct ? "manual" : "auto");
        Debug::Printf(kDbgMsg_Info, "PSP textscale: font %d height %d screen %.3f -> %.2fx", font, h, ky, f);
    }
    return f;
}
}

//=============================================================================
//
// AGS platform driver for the PSP (PSPURP player "ags").
//
//=============================================================================
#include "platform/platform.h"

#if AGS_PLATFORM_OS_PSP

#include <pspkernel.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "platform/base/agsplatformdriver.h"
#include "platform/psp/psp_system.h"
#include "platform/psp/lastrun.h"
#include "util/ini_util.h"
#include "util/path.h"

namespace AGS { namespace Engine { namespace PSPGE { extern int psp_ge_vram_cache; extern int psp_ge_swizzle; } } }
extern "C" int psp_vorbis_use_stb; // SDL_sound_vorbis_tremor.c
using namespace AGS::Common;
using namespace AGS::Engine;

extern "C" void psp_fatal(const char *msg);

struct AGSPSP : AGSPlatformDriver
{
    int  CDPlayerCommand(int, int) override { return 0; }
    int  InitializeCDPlayer() override { return 1; }
    void ShutdownCDPlayer() override {}
    eScriptSystemOSID GetSystemOSID() override { return eOS_PSP; }
    uint64_t GetDiskFreeSpaceMB(const String &) override { return 100; }
    bool FullscreenSupported() override { return true; }
    void ReadConfiguration(ConfigTree &cfg) override;
    void DisplayAlert(const char *text, ...) override;
    void WriteStdOut(const char *fmt, ...) override;
    void WriteStdErr(const char *fmt, ...) override;
    void DisplayMessageBox(const char *text) override { psp_log(text); }
    FSLocation GetAllUsersDataDirectory() override { return FSLocation(psp_game_dir()); }
    FSLocation GetUserSavedgamesDirectory() override { return FSLocation(psp_game_dir()); }
    FSLocation GetUserConfigDirectory() override { return FSLocation(psp_game_dir()); }
    FSLocation GetUserGlobalConfigDirectory() override { return FSLocation(psp_game_dir()); }
    FSLocation GetAppOutputDirectory() override { return FSLocation(psp_game_dir()); }
};

// Forced settings: the PSP has 64 MB (about 49 MB of heap) and a 480x272 screen.
// A file psp.cfg in the game folder (same ini format as acsetup.cfg) is applied last,
// for testing other values.
void AGSPSP::ReadConfiguration(ConfigTree &cfg)
{
    CfgWriteString(cfg, "graphics", "driver", "PSPGE");
    CfgWriteInt(cfg, "graphics", "windowed", 0);
    CfgWriteString(cfg, "graphics", "fullscreen", "desktop");
    CfgWriteString(cfg, "graphics", "game_scale_fs", "proportional");
    CfgWriteInt(cfg, "graphics", "vsync", 0);
    CfgWriteInt(cfg, "graphics", "sprite_cache_size", 4 * 1024);   // KB
    CfgWriteInt(cfg, "graphics", "texture_cache_size", 10 * 1024); // KB (16-bit textures in RAM)
    CfgWriteString(cfg, "graphics", "filter", "StdScale");
    CfgWriteInt(cfg, "graphics", "render_at_screenres", 0);
    CfgWriteInt(cfg, "sound", "cache_size", 2 * 1024);             // KB
    CfgWriteInt(cfg, "sound", "stream_threshold", 256);            // KB
    CfgWriteInt(cfg, "misc", "clear_cache_on_room_change", 1);
    CfgWriteString(cfg, "misc", "user_data_dir", String::FromFormat("%s/saves", psp_game_dir()));
    CfgWriteString(cfg, "misc", "shared_data_dir", String::FromFormat("%s/saves", psp_game_dir()));
    ConfigTree over;
    if (IniUtil::Read(String::FromFormat("%s/psp.cfg", psp_game_dir()), over))
        for (const auto &sec : over)
            for (const auto &item : sec.second)
                CfgWriteString(cfg, sec.first, item.first, item.second);
    AGS::Engine::PSPGE::psp_ge_vram_cache = CfgReadInt(cfg, "graphics", "psp_vram_cache", 1);
    AGS::Engine::PSPGE::psp_ge_swizzle = CfgReadInt(cfg, "graphics", "psp_swizzle", 1);
    // test builds: [misc] psp_test_room=N starts a new game in room N (memory tests of rooms hard to reach)
    extern int override_start_room;
    if (CfgReadInt(cfg, "misc", "psp_test_room", 0) > 0)
        override_start_room = CfgReadInt(cfg, "misc", "psp_test_room", 0);
    // test builds: [misc] psp_test_rooms=2,1,4 changes room every 8 s, in that order, over and over
    extern String psp_test_rooms;
    psp_test_rooms = CfgReadString(cfg, "misc", "psp_test_rooms");
    // test builds: [misc] psp_test_crash=1 writes to address 0 here (proves the crash logger on hardware:
    // lastrun.log must show crash=address_store ... badvaddr=00000000)
    if (CfgReadInt(cfg, "misc", "psp_test_crash", 0) == 1)
    {
        lr_printf("note", "psp_test_crash: null write now");
        static volatile int *volatile bad = nullptr;
        *bad = 0x1234;
    }
    // Ogg Vorbis decoder: SDL_sound's stb_vorbis (default, correct on hardware) or Tremor with [sound] vorbis=tremor
    // (played wrongly on the real PSP with d6232f1; fine in PPSSPP)
    psp_vorbis_use_stb = CfgReadString(cfg, "sound", "vorbis").CompareNoCase("tremor") != 0;
    if (psp_debug_logging()) lr_printf("audio", "vorbis=%s", psp_vorbis_use_stb ? "stb_vorbis" : "tremor");
}

void AGSPSP::DisplayAlert(const char *text, ...)
{
    static char buf[2048];
    va_list ap;
    va_start(ap, text);
    vsnprintf(buf, sizeof(buf), text, ap);
    va_end(ap);
    psp_log(buf);
    psp_fatal(buf);
}

void AGSPSP::WriteStdOut(const char *fmt, ...)
{
    if (!psp_log_enabled()) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    psp_log(buf);
}

void AGSPSP::WriteStdErr(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    psp_log(buf);
}

AGSPlatformDriver *AGSPlatformDriver::CreateDriver()
{
    return new AGSPSP();
}

#endif // AGS_PLATFORM_OS_PSP

//=============================================================================
//
// PSP frame profiler: cheap per-bucket microsecond accumulators, written to lastrun.log as one stats line
// every 30 s by psp_frame_tick (fps, worst frame, ms per frame per stage, audio CPU %, sprite loads,
// sprite cache, free heap). Callable from C and C++, from any thread (races only blur the numbers).
//
//=============================================================================
#ifndef __AGS_EE_PLATFORM__PSP_PROF_H
#define __AGS_EE_PLATFORM__PSP_PROF_H
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP
#include <psptypes.h>
#include <psprtc.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {
    PSP_PROF_FRAME,   // whole UpdateGameOnce
    PSP_PROF_RENDER,  // render_graphics (contains upload, ge, gesync, vsync)
    PSP_PROF_UPLOAD,  // bitmap -> texture conversion (GE driver)
    PSP_PROF_GE,      // GE list building + submit (GE driver)
    PSP_PROF_GESYNC,  // CPU waiting for the GE to finish the list
    PSP_PROF_VSYNC,   // vblank waits
    PSP_PROF_WAIT,    // frame limiter sleep (WaitForNextFrame)
    PSP_PROF_AUDIO,   // audio thread decoding + SDL audio callback mixing (any thread)
    PSP_PROF_SPRLOAD, // sprite loads from the game file (read + decompress + convert)
    PSP_PROF_SCRIPT,  // game update: rep-exec scripts and queued script events
    PSP_PROF_STATE,   // game update: characters / objects / animations / drawable states
    PSP_PROF_ASYNC,   // game update: syncing the audio system with the game loop
    PSP_PROF_MIX,     // SDL audio callback (mojoAL mixing), part of PSP_PROF_AUDIO
    PSP_PROF_MIXN,    // number of SDL audio callbacks (a count, not microseconds)
    PSP_PROF_ROOM,    // room loading (load_new_room: room file, backgrounds, room scripts); inside SCRIPT
    PSP_PROF_SNDOPEN, // opening a sound clip's decoder (on the calling thread, usually the main one)
    PSP_PROF_N
};
extern volatile unsigned psp_prof_us[PSP_PROF_N];
extern volatile unsigned psp_prof_spr_loads, psp_prof_spr_bytes, psp_prof_spr_lookups, psp_prof_spr_hits;
unsigned psp_prof_now(void);  // microseconds (wraps; use differences)
static inline void psp_prof_add(int bucket, unsigned t0) { psp_prof_us[bucket] += psp_prof_now() - t0; }
#ifdef __cplusplus
}
#endif
#endif
#endif

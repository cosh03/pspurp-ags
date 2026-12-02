//=============================================================================
//
// PSP system layer for the AGS engine (PSPURP player "ags").
//
// Start modes (PSPURP launch protocol, pspurp-launcher/DESIGN.md section 2):
//   - standalone: no arguments, the game files sit next to the EBOOT; quitting goes to the XMB
//   - argv[1] = game folder, argv[2] = EBOOT to start on quit ("none"/missing = XMB)
// Quit = the game's own quit, HOME -> Yes (straight to the XMB), or L + R + Start held 1 s.
//
//=============================================================================
#ifndef __AGS_EE_PLATFORM__PSP_SYSTEM_H
#define __AGS_EE_PLATFORM__PSP_SYSTEM_H

#ifdef __cplusplus
extern "C" {
#endif

// Called first thing in main(): clock, FPU, callbacks, arguments, lastrun.log.
// Rewrites argc/argv into what the AGS command line expects.
void psp_system_init(int *argc, char ***argv);
// The one way out: ends lastrun.log, then chain-loads the return EBOOT or goes to the XMB.
// reason: quit | error | home | oom
void psp_leave(const char *reason) __attribute__((noreturn));
// Game folder (absolute, no trailing slash)
const char *psp_game_dir(void);
// 1 once HOME -> Yes or the L+R+Start combo asked to quit
int psp_quit_requested(void);
// Engine log line (only when the game folder holds a file named "debuglog"); appended per line.
void psp_log(const char *text);
int psp_log_enabled(void);
// 1 when the PSPURP debug flag is set (developer mode dev.txt or ms0:/PSP/PSPURP/debug.txt): detailed lastrun.log
int psp_debug_logging(void);
// Reads the pad and feeds AGS with virtual mouse / key events (called from the SDL event pump).
void psp_input_poll(void);
// Per-frame hook from the render loop (fps / heap stats into lastrun.log)
void psp_frame_tick(void);
// Disables FPU exceptions for the calling thread (call at the start of every engine/audio thread)
void psp_thread_init(void);
// heap in use (KB) and the measured heap size (KB)
unsigned psp_heap_used_kb(void);
unsigned psp_heap_total_kb(void);
// sprite cache size callback for the stats line
void psp_prof_set_sprcache_info(void (*fn)(unsigned *used_kb, unsigned *max_kb));
// managed script objects (alive, pool slots) for the stats line
void psp_prof_set_objects_info(void (*fn)(unsigned *alive, unsigned *slots));
// called (main thread only) when operator new fails: drop caches, then new retries once
void psp_set_memory_release(void (*fn)(void));
// screen modes (main/graphics_mode.cpp): Select+L cycles them; the saved one is applied after the gfx mode is set
void psp_screen_cycle(void);
// lastrun.log milestone with the heap in use (milestone=<name> t=<s> heap_used_kb=<n>)
void psp_milestone(const char *name);
// script API cost: "name:ms/calls" of the 3 costliest engine functions called by scripts since the last call
void psp_api_prof_report(char *out, int size);
void psp_screen_load(void);
// heap top chunk + heap not yet taken by sbrk (KB): a block this big is surely available
unsigned psp_heap_largest_kb(void);

#ifdef __cplusplus
}
#endif

#endif // __AGS_EE_PLATFORM__PSP_SYSTEM_H

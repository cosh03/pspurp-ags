//=============================================================================
//
// PSP system layer for the AGS engine, see psp_system.h.
//
//=============================================================================
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP

#include <pspkernel.h>
#include <pspctrl.h>
#include <psppower.h>
#include <pspsdk.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspgu.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <malloc.h>
#include <SDL.h>
#include <exception>
#include <algorithm>
#include "platform/psp/psp_system.h"
#include "platform/psp/lastrun.h"
#include "platform/psp/psp_prefetch.h"
#include "platform/psp/psp_prof.h"
#include "platform/psp/psp_bigalloc.h"
extern "C" {
#include "platform/psp/psp_exec.h"
}
#include <pwd.h>

extern int displayed_room; // engine global (C++ linkage), for the stats / event lines
void psp_mem_breakdown(char *out, int size); // ac/draw.cpp
void psp_log_room_objects(); // ac/draw.cpp

PSP_MODULE_INFO("PSPURP AGS", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);
// all user memory but 3 MB (thread stacks: SDL audio, AGS audio, prefetch, callbacks; the HOME menu overlay)
PSP_HEAP_SIZE_KB(-3072);
PSP_HEAP_THRESHOLD_SIZE_KB(3072);   // this PSPSDK ignores a negative heap size: the heap is the largest free block minus
                                    // this threshold (default 512 KB). 3 MB stay outside it: thread stacks, audio and the
                                    // PSPURP HOME menu's 272 KB overlay (without it HOME fell through to the XMB dialog)

#if __has_include("platform/psp/psp_version.h")
#include "platform/psp/psp_version.h"
#include "platform/psp/pspurp_remote.h"
#endif
#ifndef AGS_PSP_VERSION
#define AGS_PSP_VERSION "dev"
#endif

static char own_dir[256] = "ms0:/PSP/GAME/AGS";
static char game_dir[256];
static char return_path[256];
static char log_path[320];
static int log_on;
static volatile int home_requested, quit_requested, leaving;
static SceUID home_sema = -1;

extern "C" {

// allegro's unix file helpers look up home directories; there are none
struct passwd *getpwent(void) { return NULL; }
void setpwent(void) {}
void endpwent(void) {}

const char *psp_game_dir(void) { return game_dir; }
int psp_quit_requested(void) { return quit_requested; }
int psp_log_enabled(void) { return log_on; }

void psp_thread_init(void) { pspSdkDisableFPUExceptions(); }

// agsdebug.log (opt-in): one writer at a time and capped, like lastrun.log (psp_lastrun.c: two threads appending to
// one file corrupt the FAT on hardware). The out-of-memory path and AGS debug output can run on any thread; a line
// that can't get the semaphore within 1 s is dropped, never written unlocked.
#define PSP_LOG_MAX (1024 * 1024)
static SceUID log_sema = -1;
static unsigned log_size;
void psp_log(const char *text)
{
    if (!log_on || !text || log_sema < 0) return;
    // card-write safety: nothing while asleep (lr_suspend holds log_sema) or below the free-memory floor
    if (!lr_card_ok()) return;
    SceUInt to = 1000000;
    if (sceKernelWaitSema(log_sema, 1, &to) < 0) return;
    char t[24];
    unsigned ts = lr_tenths();
    int n = snprintf(t, sizeof t, "[%u.%u] ", ts / 10, ts % 10);
    size_t l = strlen(text);
    const int nl = l == 0 || text[l - 1] != '\n';
    if (log_size + n + l + nl <= PSP_LOG_MAX) {
        SceUID fd = sceIoOpen(log_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
        if (fd >= 0) {
            sceIoLseek32(fd, 0, PSP_SEEK_END);
            sceIoWrite(fd, t, n);
            sceIoWrite(fd, text, l);
            if (nl) sceIoWrite(fd, "\n", 1);
            sceIoClose(fd);
            log_size += n + l + nl;
        }
    }
    sceKernelSignalSema(log_sema, 1);
}

static unsigned reserved_kb; // test builds (psp_reserve_kb), not counted as used

// Detailed logging (stats, hitches, events, memory per room, thread stacks, startup trace, clips, switches) only
// with the shared PSPURP debug flag: developer mode (ms0:/PSP/GAME/PSPURP/dev.txt) or ms0:/PSP/PSPURP/debug.txt.
// Read once at startup. Without it lastrun.log keeps start, milestones, notes, exit / error / crash and OOM memory.
static int debug_logging = 0;
extern "C" int psp_debug_logging(void) { return debug_logging; }
static void psp_read_debug_flag(void)
{
    static const char *const files[] = { "ms0:/PSP/GAME/PSPURP/dev.txt", "ms0:/PSP/PSPURP/debug.txt" };
    SceIoStat st;
    for (const char *f : files)
        if (sceIoGetstat(f, &st) >= 0) { debug_logging = 1; return; }
}

// Switches for hardware A/B tests, read from psp.cfg ("key=value" anywhere in it) before anything starts:
//   psp_min_stack_kb   (0)    every other thread created gets at least this much stack (0 = as asked)
//   psp_audio_stack_kb (256)  stack of SDL's audio thread and of pthreads (the audio core thread)
//   psp_resampler      (1)    our fixed-point resampling of clips that are not 44.1 kHz (0 = SDL's)
//   psp_audio_late     (1)    start the audio system after the game data is loaded
//   psp_audio_off      (0)    no audio at all
//   psp_log_sync       (0)    1: every lastrun.log line written at once; 0: buffered, written every <= 500 ms
//   psp_prefetch       (1)    background sprite reads (0: off)
//   psp_test_resume    (0)    test builds: after N s act as if the PSP had just woken up (file reopen path)
static int sw_min_stack_kb = 0, sw_audio_stack_kb = 256;
extern "C" { int psp_sw_resampler = 1, psp_sw_audio_late = 1, psp_sw_audio_off = 0, psp_sw_prefetch = 1; }
static int sw_log_sync = 0, sw_test_resume = 0;
static void psp_read_switches(void)
{
    char p[320];
    snprintf(p, sizeof p, "%s/psp.cfg", game_dir);
    SceUID fd = sceIoOpen(p, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    static char buf[4096];
    const int n = sceIoRead(fd, buf, sizeof buf - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    buf[n] = 0;
    auto get = [](const char *key, int def) {
        const char *k = strstr(buf, key);
        if (!k) return def;
        k += strlen(key);
        while (*k == ' ' || *k == '=') k++;
        return atoi(k);
    };
    sw_min_stack_kb = get("psp_min_stack_kb", sw_min_stack_kb);
    sw_audio_stack_kb = get("psp_audio_stack_kb", sw_audio_stack_kb);
    psp_sw_resampler = get("psp_resampler", psp_sw_resampler);
    psp_sw_audio_late = get("psp_audio_late", psp_sw_audio_late);
    psp_sw_audio_off = get("psp_audio_off", psp_sw_audio_off);
    psp_sw_prefetch = get("psp_prefetch", psp_sw_prefetch);
    sw_log_sync = get("psp_log_sync", sw_log_sync);
    sw_test_resume = get("psp_test_resume", sw_test_resume);
}
unsigned psp_heap_used_kb(void)
{
    // newlib's count holds the whole big-block region; count only what is used in it
    struct mallinfo mi = mallinfo();
    unsigned big_used, big_size, big_largest, big_fb;
    psp_bigalloc_stats(&big_used, &big_size, &big_largest, &big_fb);
    // the room arena is one block of the general region: count what is used inside it instead
    unsigned room_used, room_size, room_largest;
    psp_bigalloc_room_stats(&room_used, &room_size, &room_largest);
    return (unsigned)(mi.uordblks / 1024) - big_size + big_used - room_size + room_used - reserved_kb;
}
unsigned psp_heap_total_kb(void) { return lr_heap_kb_value(); }
// every thread of ours: name:free/size KB of stack (lowest free seen so far); logged with startup milestones,
// so a thread that runs out of stack (a silent power-off on hardware) shows up before it happens
static void psp_log_thread_stacks(void)
{
    if (!debug_logging) return;
    static SceUID ids[48];
    int count = 0;
    if (sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_Thread, ids, 48, &count) < 0) return;
    char out[600];
    int n = 0;
    for (int i = 0; i < count && i < 48 && n < (int)sizeof out - 48; ++i)
    {
        SceKernelThreadInfo ti;
        memset(&ti, 0, sizeof ti);
        ti.size = sizeof ti;
        if (sceKernelReferThreadStatus(ids[i], &ti) < 0) continue;
        const int fr = sceKernelGetThreadStackFreeSize(ids[i]);
        n += snprintf(out + n, sizeof out - n, " %.20s:%d/%d", ti.name, fr / 1024, ti.stackSize / 1024);
    }
    out[n] = 0;
    static char last[600];
    if (!strcmp(out, last)) return; // only when something changed
    memcpy(last, out, n + 1);
    lr_printf("stacks_kb", "free/size%s", out);
}

// startup trace: every change of the engine's code position (set_our_eip) until the first frame, at most 150
// lines, so a hardware death between milestones still shows where the main thread was
extern void (*psp_eip_hook)(int eip);
static void psp_eip_trace(int eip)
{
    static int lines = 0;
    if (++lines > 150) { psp_eip_hook = nullptr; return; }
    const unsigned t = lr_tenths();
    lr_printf("eip", "%d t=%u.%u heap_used_kb=%u", eip, t / 10, t % 10, psp_heap_used_kb());
}

void psp_milestone(const char *name)
{
    if (!strcmp(name, "start") && debug_logging) psp_eip_hook = psp_eip_trace;
    if (!strcmp(name, "first_frame")) psp_eip_hook = nullptr;
    const unsigned t = lr_tenths();
    lr_printf("milestone", "%s t=%u.%u heap_used_kb=%u", name, t / 10, t % 10, psp_heap_used_kb());
    static bool first_frame_seen = false;
    if (!first_frame_seen)
        psp_log_thread_stacks();
    if (!strcmp(name, "first_room")) first_frame_seen = true;
}

void psp_leave(const char *reason)
{
    int intr = sceKernelCpuSuspendIntr();
    int already = leaving;
    leaving = 1;
    sceKernelCpuResumeIntr(intr);
    if (already) for (;;) sceKernelSleepThread();
    // HOME -> "Quit game? Yes" goes to the XMB like every PSP game, never to the launcher
    if (home_requested || !strcmp(reason, "home")) lr_home_exit_game();
    lr_exit(reason);
    SDL_PauseAudio(1);
    if (return_path[0]) {
        static char err[256], tag[48];
        snprintf(tag, sizeof tag, "pspurp-return=%s", reason);
        const char *av[2] = { return_path, tag };
        lr_leave(return_path);
        psp_exec_eboot(return_path, 2, av, own_dir, err, sizeof err);
        lr_printf("note", "chain-load failed: %s", err);
    }
    lr_leave(NULL);
    sceKernelExitGame();
    for (;;) sceKernelSleepThread();
}

// --- fatal error screen (debug font, no heap) ------------------------------
static void fatal_screen(const char *msg) __attribute__((noreturn));
static void fatal_screen(const char *msg)
{
    static int in_fatal;
    if (in_fatal++) psp_leave("error");
    if (!msg || !*msg) msg = "Error (details in lastrun.log)";
    lr_line("error", msg);
    psp_log(msg);
    sceGuSync(0, 0);
    pspDebugScreenInitEx((void *)0x44000000, PSP_DISPLAY_PIXEL_FORMAT_8888, 1);
    pspDebugScreenSetBackColor(0xFF1E1212);   /* PSPURP theme bg #12121E (pspurp-theme/theme.json) */
    pspDebugScreenSetTextColor(0xFFF2ECEC);
    pspDebugScreenClear();
    pspDebugScreenSetXY(0, 1);
    pspDebugScreenPrintf(" AGS player error:\n\n");
    // wrap long text at 66 columns
    char line[68];
    const char *p = msg;
    while (*p) {
        int n = 0;
        while (p[n] && p[n] != '\n' && n < 66) n++;
        memcpy(line, p, n); line[n] = 0;
        pspDebugScreenPrintf(" %s\n", line);
        p += n;
        if (*p == '\n') p++;
    }
    pspDebugScreenPrintf("\n Details in lastrun.log.   Press any button to %s.", return_path[0] ? "go back" : "quit");
    sceCtrlSetSamplingCycle(0);
    SceCtrlData pad;
    int released = 0;
    for (int i = 0; i < 3600 && !home_requested; i++) {
        sceDisplayWaitVblankStart();
        sceCtrlPeekBufferPositive(&pad, 1);
        pspurp_remote_apply(&pad);
        if (!(pad.Buttons & 0xF3F9)) released = 1;
        else if (released && i > 30) break;
    }
    psp_leave(home_requested ? "home" : "error");
}

void psp_fatal(const char *msg) { fatal_screen(msg); }

// libc exit()/abort()/assert must not go straight to the XMB (linked with --wrap)
void __wrap_exit(int code)
{
    lr_printf("note", "exit(%d)", code);
    psp_leave(home_requested ? "home" : (code == 0 || code == 91 ? "quit" : "error"));
}
void __wrap__exit(int code) { __wrap_exit(code); }
void __wrap_abort(void) { fatal_screen("abort() called (an assertion or a fatal library error)"); }
void __wrap___assert_func(const char *file, int line, const char *func, const char *expr)
{
    static char b[400];
    snprintf(b, sizeof b, "assertion failed: %s\n%s:%d (%s)", expr ? expr : "?", file ? file : "?", line, func ? func : "?");
    fatal_screen(b);
}

// --- callbacks -------------------------------------------------------------
static int exit_callback(int, int, void *)
{
    home_requested = 1;
    quit_requested = 1;
    if (home_sema >= 0) sceKernelSignalSema(home_sema, 1);
    return 0;
}
// CPU exceptions (bad address, unaligned access, ...): exception.prx (kernel module next to the EBOOT, from
// PSP/exception) registers a default exception handler that saves the registers and returns into
// psp_crash_handler in the faulting thread. It writes the cause, EPC, BadVAddr, ra, sp and the code addresses
// found on the stack (a rough backtrace; resolve with psp-addr2line on ags-syms.elf) into lastrun.log, then
// leaves. Without the module (PPSSPP, missing file) nothing changes.
extern "C" { extern int _ftext; extern int _etext; }
static PspDebugRegBlock crash_regs;
// the handler runs on its own stack: after a stack overflow the faulting thread's sp is unusable, and a
// second fault inside the handler takes the whole PSP down
extern "C" { char psp_crash_stack[32 * 1024] __attribute__((aligned(16))); void psp_crash_tramp(PspDebugRegBlock *);
             void psp_crash_c(PspDebugRegBlock *r); }
asm(".text\n.set push\n.set reorder\n.globl psp_crash_tramp\n.ent psp_crash_tramp\npsp_crash_tramp:\n"
    "  la $sp, psp_crash_stack + 32752\n  j psp_crash_c\n.end psp_crash_tramp\n.set pop\n");
extern "C" void psp_crash_c(PspDebugRegBlock *r)
{
    static const char *const names[] = { "interrupt", "tlb_mod", "tlb_load", "tlb_store", "address_load",
        "address_store", "bus_error_instr", "bus_error_data", "syscall", "break", "reserved_instr",
        "cop_unusable", "overflow" };
    const unsigned code = (r->cause >> 2) & 31;
    const unsigned text0 = (unsigned)&_ftext, text1 = (unsigned)&_etext;
    auto rel = [&](unsigned a) { return (a >= text0 && a < text1) ? a - text0 : 0xFFFFFFFFu; };
    lr_printf("crash", "%s epc=%08x (text+%x) badvaddr=%08x ra=%08x (text+%x) sp=%08x cause=%08x thread=%x",
        code < sizeof names / sizeof names[0] ? names[code] : "other", (unsigned)r->epc, rel(r->epc),
        (unsigned)r->badvaddr, (unsigned)r->r[31], rel(r->r[31]), (unsigned)r->r[29], (unsigned)r->cause,
        (unsigned)sceKernelGetThreadId());
    lr_printf("crash_regs", "a0=%08x a1=%08x a2=%08x a3=%08x v0=%08x v1=%08x s0=%08x s1=%08x s2=%08x s3=%08x",
        (unsigned)r->r[4], (unsigned)r->r[5], (unsigned)r->r[6], (unsigned)r->r[7], (unsigned)r->r[2],
        (unsigned)r->r[3], (unsigned)r->r[16], (unsigned)r->r[17], (unsigned)r->r[18], (unsigned)r->r[19]);
    // code addresses on the stack (return addresses of the callers, plus some stale ones)
    char bt[600];
    int n = 0, found = 0;
    const unsigned sp = (unsigned)r->r[29];
    if ((sp & 3) == 0 && sp >= 0x08800000u && sp < 0x0A000000u)
    {
        const unsigned *stk = (const unsigned *)sp;
        for (int i = 0; i < 1024 && found < 40 && (sp + i * 4) < 0x0A000000u && n < (int)sizeof bt - 12; ++i)
        {
            const unsigned a = stk[i];
            if (a >= text0 + 8 && a < text1 && (a & 3) == 0)
            {
                n += snprintf(bt + n, sizeof bt - n, " %x", a - text0);
                found++;
            }
        }
    }
    bt[n] = 0;
    lr_printf("crash_stack", "text+:%s", bt);
    lr_flush();
    psp_leave("crash");
}

static void psp_install_crash_handler(void)
{
    char path[320];
    snprintf(path, sizeof path, "%s/exception.prx", own_dir);
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return;
    SceKernelLMOption opt;
    memset(&opt, 0, sizeof opt);
    opt.size = sizeof opt;
    opt.mpidtext = PSP_MEMORY_PARTITION_KERNEL;
    opt.mpiddata = PSP_MEMORY_PARTITION_KERNEL;
    opt.access = 1;
    SceUID mod = sceKernelLoadModule(path, 0, &opt);
    int res = -1, status = 0;
    if (mod >= 0)
    {
        int args[2] = { (int)psp_crash_tramp, (int)&crash_regs };
        res = sceKernelStartModule(mod, sizeof args, args, &status, NULL);
    }
    lr_printf("crash_handler", "%s (load=%08x start=%08x status=%08x)", mod >= 0 && res >= 0 && status >= 0 ? "on" : "off",
        (unsigned)mod, (unsigned)res, (unsigned)status);
}

// Threads created by SDL (audio device thread) and pthreads / std::thread (AGS audio core thread) get 32 KB
// of stack; sound decoders (MP3, MOD, MIDI, Vorbis) run on them and need more. Linked with
// --wrap=sceKernelCreateThread: those threads get 256 KB.
extern "C" SceUID __real_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int prio, int stack,
    SceUInt attr, SceKernelThreadOptParam *opt);
extern "C" SceUID __wrap_sceKernelCreateThread(const char *name, SceKernelThreadEntry entry, int prio, int stack,
    SceUInt attr, SceKernelThreadOptParam *opt)
{
    if (name && (!strncmp(name, "SDLAudio", 8) || !strncmp(name, "pthread", 7)))
    {
        if (stack < sw_audio_stack_kb * 1024) stack = sw_audio_stack_kb * 1024;
    }
    else if (stack < sw_min_stack_kb * 1024) // other threads (callbacks, input, timer, prefetch): psp.cfg switch
        stack = sw_min_stack_kb * 1024;
    return __real_sceKernelCreateThread(name, entry, prio, stack, attr, opt);
}

static int home_watchdog(SceSize, void *)
{
    sceKernelWaitSema(home_sema, 1, NULL);
    sceKernelDelayThread(3000000);
    lr_line("note", "HOME: the main loop did not leave within 3 s");
    psp_leave("home");
}
// Sleep/resume: flags only (logged by the main loop). The prefetch thread reopens its file if a read fails.
// Card-write safety (HW 2026-12-04: a card write across a sleep corrupted the FAT): lr_suspend(1) takes the card
// locks (lastrun.log, agsdebug.log, saves and other user files via lr_card_begin) and keeps them while the PSP
// sleeps; lr_suspend(0) gives them back once the wake is complete.
extern "C" { volatile unsigned psp_resume_gen; }
static volatile unsigned suspends;
static int power_callback(int, int flags, void *)
{
    if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) { suspends++; lr_suspend(1); }
    else if (flags & PSP_POWER_CB_RESUME_COMPLETE) { lr_suspend(0); psp_resume_gen++; }
    return 0;
}
static int callback_thread(SceSize, void *)
{
    int cbid = sceKernelCreateCallback("ags exit", exit_callback, NULL);
    sceKernelRegisterExitCallback(cbid);
    int pcb = sceKernelCreateCallback("ags power", power_callback, NULL);
    int slot = scePowerRegisterCallback(-1, pcb);
    for (int s = 0; slot < 0 && s < 16; s++)
        if (scePowerRegisterCallback(s, pcb) >= 0) slot = s;
    sceKernelSleepThreadCB();
    return 0;
}

static void dir_of(char *out, size_t n, const char *path)
{
    snprintf(out, n, "%s", path);
    char *s = strrchr(out, '/');
    if (s) *s = 0;
}

} // extern "C"
// operator new failure: log the size, the heap state and the caller (symbolize with psp-addr2line)
#include <new>
static void (*oom_breakdown)(const char *); // set once the engine is up (memory by category)
static void *psp_new_fail(size_t n, void *caller)
{
    static char b[200];
    struct mallinfo mi = mallinfo();
    snprintf(b, sizeof b, "out of memory: new(%u) failed, heap used %u KB of %u KB, caller %p",
        (unsigned)n, (unsigned)(mi.uordblks / 1024), lr_heap_kb_value(), caller);
    lr_line("error", b);
    psp_log(b);
    if (oom_breakdown)
        oom_breakdown("oom");
    throw std::bad_alloc();
}
static void (*memory_release)(void);
static SceUID main_thread_id = -1;
extern "C" void psp_set_memory_release(void (*fn)(void)) { memory_release = fn; }
// malloc failed: on the main thread drop the engine caches (sprite / texture / sound) and try again once
static void *psp_new_retry(size_t n)
{
    static int busy;
    if (!memory_release || busy || sceKernelGetThreadId() != main_thread_id) return nullptr;
    busy = 1;
    const unsigned before = psp_heap_used_kb();
    memory_release();
    void *p = malloc(n ? n : 1);
    char b[160];
    snprintf(b, sizeof b, "low memory: new(%u) failed, caches dropped (%u -> %u KB used), retry %s",
        (unsigned)n, before, psp_heap_used_kb(), p ? "ok" : "failed");
    lr_line("note", b);
    psp_log(b);
    busy = 0;
    return p;
}
void *operator new(size_t n)
{
    psp_alloc_caller = __builtin_return_address(0);
    void *p = malloc(n ? n : 1);
    psp_alloc_caller = nullptr;
    if (!p && !(p = psp_new_retry(n))) return psp_new_fail(n, __builtin_return_address(0));
    return p;
}
void *operator new[](size_t n)
{
    psp_alloc_caller = __builtin_return_address(0);
    void *p = malloc(n ? n : 1);
    psp_alloc_caller = nullptr;
    if (!p && !(p = psp_new_retry(n))) return psp_new_fail(n, __builtin_return_address(0));
    return p;
}
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }
extern "C" {

// uncaught C++ exception: name it before the error screen
static void terminate_handler()
{
    static char b[300];
    try { throw; }
    catch (const std::exception &e) { snprintf(b, sizeof b, "uncaught exception: %s", e.what()); }
    catch (...) { snprintf(b, sizeof b, "uncaught exception (not std::exception)"); }
    fatal_screen(b);
}

// saves/ in the game folder is AGS's save dir ([misc] user_data_dir). AGS only creates folders below an existing
// base, so a missing saves/ made it fall back to the game folder itself (saves outside saves/, which the app does
// not back up). Create it, and move save files an older run left in the game folder into it.
static void psp_prepare_saves_dir(void)
{
    char sd[300];
    snprintf(sd, sizeof sd, "%s/saves", game_dir);
    sceIoMkdir(sd, 0777);
    // names first: files are not moved while the folder is open for listing
    static char names[32][64];
    int count = 0;
    SceUID d = sceIoDopen(game_dir);
    if (d < 0) return;
    SceIoDirent e;
    memset(&e, 0, sizeof e);
    while (count < 32 && sceIoDread(d, &e) > 0) {
        const char *n = e.d_name;
        if (!FIO_S_ISDIR(e.d_stat.st_mode) && strlen(n) < 64 &&
            ((!strncasecmp(n, "agssave.", 8) && strlen(n) > 8) || !strcasecmp(n, "playersettings.dat")))
            snprintf(names[count++], 64, "%s", n);
        memset(&e, 0, sizeof e);
    }
    sceIoDclose(d);
    int moved = 0;
    for (int i = 0; i < count; i++) {
        char from[300], to[300];
        snprintf(from, sizeof from, "%s/%s", game_dir, names[i]);
        snprintf(to, sizeof to, "%s/%s", sd, names[i]);
        SceIoStat st;
        if (sceIoGetstat(to, &st) >= 0) continue; // saves/ has its own copy: leave both alone
        if (sceIoRename(from, to) >= 0) { moved++; continue; }
        // the memory stick may refuse a rename across folders: copy, then remove the original
        SceUID fi = sceIoOpen(from, PSP_O_RDONLY, 0), fo = -1;
        int ok = fi >= 0 && (fo = sceIoOpen(to, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777)) >= 0;
        static char cbuf[16384];
        int r;
        while (ok && (r = sceIoRead(fi, cbuf, sizeof cbuf)) > 0)
            ok = sceIoWrite(fo, cbuf, r) == r;
        if (fi >= 0) sceIoClose(fi);
        if (fo >= 0) sceIoClose(fo);
        if (ok) { sceIoRemove(from); moved++; }
        else if (fo >= 0) sceIoRemove(to);
    }
    if (moved) lr_printf("note", "moved %d save file(s) from the game folder into saves/", moved);
}

static char *ags_argv[8];
static char arg_game[300];

void psp_system_init(int *argc, char ***argv)
{
    scePowerSetClockFrequency(333, 333, 166);
    pspSdkDisableFPUExceptions();
    lr_measure_heap_kb();
    main_thread_id = sceKernelGetThreadId();
    std::set_terminate(terminate_handler);
    int ac = *argc;
    char **av = *argv;
    if (ac > 0 && av[0] && av[0][0]) dir_of(own_dir, sizeof own_dir, av[0]);
    if (ac > 1 && av[1] && av[1][0] && strncmp(av[1], "pspurp-return=", 14)) {
        if (strchr(av[1], ':') || av[1][0] == '/') snprintf(game_dir, sizeof game_dir, "%s", av[1]);
        else snprintf(game_dir, sizeof game_dir, "%s/%s", own_dir, av[1]);
        if (ac > 2 && av[2] && av[2][0] && strcmp(av[2], "none")) snprintf(return_path, sizeof return_path, "%s", av[2]);
    } else {
        snprintf(game_dir, sizeof game_dir, "%s", own_dir);
    }
    size_t gl = strlen(game_dir);
    while (gl > 1 && game_dir[gl - 1] == '/' && game_dir[gl - 2] != ':') game_dir[--gl] = 0;
    chdir(game_dir);
    // test builds: a file psp_reserve_kb in the game folder holds that much heap back, to give PPSSPP the
    // hardware's smaller heap (PSP Street with PRO CFW: ~5 MB less than PPSSPP's PSP-2000 model)
    {
        char rp[320];
        snprintf(rp, sizeof rp, "%s/psp_reserve_kb", game_dir);
        SceUID fd = sceIoOpen(rp, PSP_O_RDONLY, 0);
        if (fd >= 0) {
            char nb[16] = {0};
            sceIoRead(fd, nb, sizeof nb - 1);
            sceIoClose(fd);
            const unsigned kb = (unsigned)atoi(nb);
            const unsigned before = (unsigned)(mallinfo().uordblks / 1024);
            if (kb > 0 && kb < lr_heap_kb_value() && malloc((size_t)kb * 1024u)) {
                lr_set_heap_kb(lr_heap_kb_value() - kb);
                reserved_kb = (unsigned)(mallinfo().uordblks / 1024) - before;
            }
        }
    }
    // big blocks (sprites, textures, big vectors) get their own region: 60% of the heap, at most 26 MB
    const unsigned big_kb = psp_bigalloc_init(std::min(lr_heap_kb_value() * 3u / 5u, 26u * 1024u));

    char lp[320];
    snprintf(lp, sizeof lp, "%s/lastrun.log", game_dir);
    const char *gname = strrchr(game_dir, '/');
    lr_start(lp, "ags", AGS_PSP_VERSION, gname ? gname + 1 : game_dir, game_dir, return_path);
    lr_printf("mem", "heap_kb=%u big_region_kb=%u", lr_heap_kb_value(), big_kb);
    psp_install_crash_handler();
    psp_read_switches();
    psp_read_debug_flag();
    if (debug_logging)
    {
    lr_line("debug", "on");
    lr_printf("switches", "min_stack_kb=%d audio_stack_kb=%d resampler=%d audio_late=%d audio_off=%d log_sync=%d "
        "prefetch=%d", sw_min_stack_kb, sw_audio_stack_kb, psp_sw_resampler, psp_sw_audio_late, psp_sw_audio_off,
        sw_log_sync, psp_sw_prefetch);
    lr_printf("power", "battery_pct=%d battery_mv=%d charging=%d external=%d cpu_mhz=%d temp=%d",
        scePowerGetBatteryLifePercent(), scePowerGetBatteryVolt(), scePowerIsBatteryCharging(),
        scePowerIsPowerOnline(), scePowerGetCpuClockFrequencyInt(), scePowerGetBatteryTemp());
    }
    lr_set_sync(sw_log_sync);
    {
        extern void (*psp_common_milestone)(const char *name);
        psp_common_milestone = psp_milestone;
    }
    psp_prepare_saves_dir();

    snprintf(lp, sizeof lp, "%s/debuglog", game_dir);
    SceIoStat st;
    if (sceIoGetstat(lp, &st) >= 0) {
        snprintf(log_path, sizeof log_path, "%s/agsdebug.log", game_dir);
        SceUID fd = sceIoOpen(log_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd >= 0) { sceIoClose(fd); log_sema = sceKernelCreateSema("agsdebug", 0, 1, 1, NULL); log_on = 1; lr_set_io_sema(log_sema); }
    }

    // cheapest resampler for clips whose rate differs from the 44.1 kHz mix
    SDL_SetHint("SDL_AUDIO_RESAMPLING_MODE", "fast");

    home_sema = sceKernelCreateSema("ags home", 0, 0, 1, NULL);
    SceUID th = sceKernelCreateThread("ags callbacks", callback_thread, 0x11, 0x1000, 0, NULL);
    if (th >= 0) sceKernelStartThread(th, 0, NULL);
    SceUID wd = sceKernelCreateThread("ags home watchdog", home_watchdog, 0x12, 0x1000, 0, NULL);
    if (wd >= 0) sceKernelStartThread(wd, 0, NULL);

    // AGS command line: ags <game folder>/
    snprintf(arg_game, sizeof arg_game, "%s/", game_dir);
    int n = 0;
    ags_argv[n++] = av && ac > 0 ? av[0] : (char *)"ags";
    ags_argv[n++] = arg_game;
    ags_argv[n] = NULL;
    *argc = n;
    *argv = ags_argv;
    lr_milestone("init");
}

// --- frame stats -------------------------------------------------------------
static_assert(PSP_PROF_AUDIO == 7 && PSP_PROF_SPRLOAD == 8 && PSP_PROF_MIX == 12 && PSP_PROF_MIXN == 13, "mojoal.c / spritecache.cpp use these indexes");
volatile unsigned psp_prof_us[PSP_PROF_N];
volatile unsigned psp_prof_spr_loads, psp_prof_spr_bytes, psp_prof_spr_lookups, psp_prof_spr_hits;
unsigned psp_prof_now(void) { return sceKernelGetSystemTimeLow(); }

static void (*sprcache_info)(unsigned *, unsigned *);
void psp_prof_set_sprcache_info(void (*fn)(unsigned *used_kb, unsigned *max_kb)) { sprcache_info = fn; }
static void (*objects_info)(unsigned *, unsigned *);
void psp_prof_set_objects_info(void (*fn)(unsigned *alive, unsigned *slots)) { objects_info = fn; }

unsigned psp_heap_largest_kb(void)
{
    // no allocation here (probing with malloc disturbed newlib's heap): the top chunk plus the heap not yet
    // taken by sbrk is the largest block that is sure to be available
    struct mallinfo mi = mallinfo();
    const unsigned total = lr_heap_kb_value() * 1024u;
    const unsigned unsbrk = total > (unsigned)mi.arena ? total - (unsigned)mi.arena : 0;
    return (unsbrk + (unsigned)mi.keepcost) / 1024u;
}

static unsigned frames, worst_us, last_tick;
static SceUInt64 stat_t0;
static inline unsigned per_frame_tenths_ms(unsigned us, unsigned n) { return n ? (unsigned)((us + n * 50u) / (n * 100u)) : 0; }
// hitch causes: for each frame over 33 ms, the biggest of these shares of the frame (else "other")
enum { HC_SPR, HC_AUDIO, HC_SNDOPEN, HC_SCRIPT, HC_ROOM, HC_STATE, HC_SCENE, HC_UPLOAD, HC_GE, HC_VSYNC, HC_OTHER, HC_N };
static const int hc_bucket[] = { PSP_PROF_SPRLOAD, PSP_PROF_AUDIO, PSP_PROF_SNDOPEN, PSP_PROF_SCRIPT, PSP_PROF_ROOM, PSP_PROF_STATE,
    PSP_PROF_RENDER, PSP_PROF_UPLOAD, PSP_PROF_GE, PSP_PROF_VSYNC };
static unsigned hc_prev[HC_N - 1], hc_count[HC_N], hc_total;
static void hitch_sample(unsigned dt)
{
    unsigned d[HC_N - 1];
    for (int i = 0; i < HC_N - 1; i++) {
        const unsigned v = psp_prof_us[hc_bucket[i]];
        d[i] = v >= hc_prev[i] ? v - hc_prev[i] : v;
        hc_prev[i] = v;
    }
    if (dt <= 33000u) return;
    // exclusive parts: room loads run inside script events; sprite loads, upload, GE and vsync inside rendering
    d[HC_SCRIPT] = d[HC_SCRIPT] > d[HC_ROOM] ? d[HC_SCRIPT] - d[HC_ROOM] : 0;
    // clip opens happen inside script or state updates (frame-linked sounds)
    d[HC_STATE] = d[HC_STATE] > d[HC_SNDOPEN] ? d[HC_STATE] - d[HC_SNDOPEN] : 0;
    d[HC_SCRIPT] = d[HC_SCRIPT] > d[HC_SNDOPEN] ? d[HC_SCRIPT] - d[HC_SNDOPEN] : 0;
    const unsigned in_render = d[HC_UPLOAD] + d[HC_GE] + d[HC_VSYNC] + d[HC_SPR];
    d[HC_SCENE] = d[HC_SCENE] > in_render ? d[HC_SCENE] - in_render : 0;
    int best = HC_OTHER;
    unsigned bv = dt / 4; // a cause must take at least a quarter of the frame
    for (int i = 0; i < HC_N - 1; i++) if (d[i] > bv) { bv = d[i]; best = i; }
    hc_count[best]++;
    hc_total++;
    // debug mode: each hitch (frame over 33 ms) with its cause and the biggest shares (finds periodic hitches)
    if (debug_logging && dt > 33000u)
    {
        static const char *nm[] = { "spr", "audio", "sndopen", "script", "roomload", "state", "scene", "upload", "ge",
            "vsync", "other" };
        static unsigned n = 0;
        if (n++ < 400)
            lr_printf("hitch", "t=%u.%u ms=%u cause=%s spr=%u audio=%u script=%u state=%u scene=%u upload=%u ge=%u vsync=%u",
                lr_tenths() / 10, lr_tenths() % 10, dt / 1000, nm[best], d[HC_SPR] / 1000, d[HC_AUDIO] / 1000,
                d[HC_SCRIPT] / 1000, d[HC_STATE] / 1000, d[HC_SCENE] / 1000, d[HC_UPLOAD] / 1000, d[HC_GE] / 1000,
                d[HC_VSYNC] / 1000);
    }
}

static void log_mem_breakdown(const char *when)
{
    static char b[400];
    psp_mem_breakdown(b, sizeof b);
    unsigned big_used, big_size, big_largest, big_fb;
    psp_bigalloc_stats(&big_used, &big_size, &big_largest, &big_fb);
    unsigned ra_used, ra_size, ra_largest;
    psp_bigalloc_room_stats(&ra_used, &ra_size, &ra_largest);
    lr_printf("mem", "%s room=%d heap_used_kb=%u big=%u/%u maxblk=%u room_arena=%u/%u maxblk=%u %s", when, displayed_room,
        psp_heap_used_kb(), big_used, big_size, big_largest, ra_used, ra_size, ra_largest, b);
    static char top[200];
    psp_bigalloc_top(top, sizeof top);
    lr_printf("mem", "%s big_by_caller_kb %s", when, top);
}

extern "C" void psp_card_retry(void); // Common/util/psp_cardwrite.cpp: deferred save / user file writes
void psp_frame_tick(void)
{
    lr_mem_low();      // card-write safety: free-memory floor, polled at most every 250 ms
    lr_flush_due();
    psp_card_retry();
    if (sw_test_resume > 0 && lr_tenths() >= (unsigned)sw_test_resume * 10)
    {
        sw_test_resume = 0;
        psp_resume_gen++;
        lr_printf("note", "psp_test_resume: simulated wake-up");
    }
    frames++;
    {
        static int last_room = -1000;
        static unsigned room_t0;
        if (displayed_room != last_room) { last_room = displayed_room; if (debug_logging) log_mem_breakdown("room"); room_t0 = sceKernelGetSystemTimeLow(); }
        else if (room_t0 && sceKernelGetSystemTimeLow() - room_t0 > 2000000u) { room_t0 = 0; psp_log_room_objects(); if (debug_logging) log_mem_breakdown("room+5s"); }
    }
    const unsigned now32 = sceKernelGetSystemTimeLow();
    if (last_tick && now32 - last_tick > worst_us) worst_us = now32 - last_tick;
    if (last_tick) hitch_sample(now32 - last_tick);
    last_tick = now32;
    SceUInt64 now = sceKernelGetSystemTimeWide();
    if (!stat_t0) {
        oom_breakdown = log_mem_breakdown;
        stat_t0 = now; lr_milestone("first_frame"); psp_eip_hook = nullptr;
        lr_printf("mem", "after_init free_kb=%u max_kb=%u (the HOME menu overlay needs a 272 KB block)", (unsigned)sceKernelTotalFreeMemSize() / 1024, (unsigned)sceKernelMaxFreeMemSize() / 1024);
        for (int i = 0; i < PSP_PROF_N; i++) psp_prof_us[i] = 0;
        return;
    }
    if (now - stat_t0 >= 30000000ULL) {
        const unsigned wall = (unsigned)(now - stat_t0);
        unsigned us[PSP_PROF_N];
        for (int i = 0; i < PSP_PROF_N; i++) { us[i] = psp_prof_us[i]; psp_prof_us[i] = 0; }
        for (int i = 0; i < HC_N - 1; i++) hc_prev[i] = 0;
        char hitch[160];
        snprintf(hitch, sizeof hitch, "hitches=%u:spr%u/audio%u/sndopen%u/script%u/roomload%u/state%u/scene%u/upload%u/ge%u/vsync%u/other%u",
            hc_total, hc_count[HC_SPR], hc_count[HC_AUDIO], hc_count[HC_SNDOPEN], hc_count[HC_SCRIPT], hc_count[HC_ROOM], hc_count[HC_STATE],
            hc_count[HC_SCENE], hc_count[HC_UPLOAD], hc_count[HC_GE], hc_count[HC_VSYNC], hc_count[HC_OTHER]);
        hc_total = 0;
        for (int i = 0; i < HC_N; i++) hc_count[i] = 0;
        const unsigned loads = psp_prof_spr_loads, bytes = psp_prof_spr_bytes;
        const unsigned look = psp_prof_spr_lookups, hits = psp_prof_spr_hits;
        psp_prof_spr_loads = psp_prof_spr_bytes = psp_prof_spr_lookups = psp_prof_spr_hits = 0;
        const unsigned n = frames;
        const unsigned tenths_fps = (unsigned)((SceUInt64)n * 10000000ULL / wall);
        // exclusive stage times: render minus its driver parts, update = frame minus render and limiter wait
        const unsigned drv = us[PSP_PROF_UPLOAD] + us[PSP_PROF_GE] + us[PSP_PROF_GESYNC] + us[PSP_PROF_VSYNC];
        const unsigned scene = us[PSP_PROF_RENDER] > drv ? us[PSP_PROF_RENDER] - drv : 0;
        const unsigned rw = us[PSP_PROF_RENDER] + us[PSP_PROF_WAIT];
        const unsigned upd_parts = us[PSP_PROF_SCRIPT] + us[PSP_PROF_STATE] + us[PSP_PROF_ASYNC];
        const unsigned update = us[PSP_PROF_FRAME] > rw + upd_parts ? us[PSP_PROF_FRAME] - rw - upd_parts : 0;
        unsigned sc_used = 0, sc_max = 0;
        if (sprcache_info) sprcache_info(&sc_used, &sc_max);
        const unsigned used = psp_heap_used_kb(), total = lr_heap_kb_value();
        unsigned obj_alive = 0, obj_slots = 0;
        if (objects_info) objects_info(&obj_alive, &obj_slots);
        const unsigned largest = psp_heap_largest_kb();
        unsigned big_used, big_size, big_largest, big_fb;
        psp_bigalloc_stats(&big_used, &big_size, &big_largest, &big_fb);
        char pf[200];
        psp_prefetch_stats(pf, sizeof pf);
        char b[1100];
#define MS(x) per_frame_tenths_ms(x, n) / 10, per_frame_tenths_ms(x, n) % 10
        snprintf(b, sizeof b,
            "fps=%u.%u worst_ms=%u %s room=%d ms_sndopen=%u.%u ms_roomload=%u.%u ms_script=%u.%u ms_state=%u.%u ms_audiosync=%u.%u ms_update_other=%u.%u ms_scene=%u.%u ms_upload=%u.%u ms_ge=%u.%u ms_gesync=%u.%u "
            "ms_vsync=%u.%u ms_wait=%u.%u ms_sprload=%u.%u audio_pct=%u mix_pct=%u mix_calls=%u spr_loads=%u spr_kb=%u spr_ms=%u "
            "spr_cache_kb=%u/%u spr_hit_pct=%u heap_free_kb=%u heap_top_kb=%u big_kb=%u/%u big_maxblk_kb=%u big_fallbacks=%u objs=%u/%u %s",
            tenths_fps / 10, tenths_fps % 10, worst_us / 1000, hitch, displayed_room, MS(us[PSP_PROF_SNDOPEN]), MS(us[PSP_PROF_ROOM]),
            MS(us[PSP_PROF_SCRIPT] > us[PSP_PROF_ROOM] ? us[PSP_PROF_SCRIPT] - us[PSP_PROF_ROOM] : 0), MS(us[PSP_PROF_STATE]),
            MS(us[PSP_PROF_ASYNC]), MS(update), MS(scene), MS(us[PSP_PROF_UPLOAD]),
            MS(us[PSP_PROF_GE]), MS(us[PSP_PROF_GESYNC]), MS(us[PSP_PROF_VSYNC]), MS(us[PSP_PROF_WAIT]),
            MS(us[PSP_PROF_SPRLOAD]), (unsigned)((SceUInt64)us[PSP_PROF_AUDIO] * 100 / wall),
            (unsigned)((SceUInt64)us[PSP_PROF_MIX] * 100 / wall), us[PSP_PROF_MIXN], loads, bytes / 1024,
            us[PSP_PROF_SPRLOAD] / 1000, sc_used, sc_max, look ? (unsigned)((SceUInt64)hits * 100 / look) : 100,
            total > used ? total - used : 0, largest, big_used, big_size, big_largest, big_fb, obj_alive, obj_slots, pf);
#undef MS
        if (debug_logging) lr_stats(b);
        // script-heavy window: name the engine functions the scripts spent their time in
        {
            char top[200];
            psp_api_prof_report(top, sizeof top);
            const unsigned script_us = us[PSP_PROF_SCRIPT] > us[PSP_PROF_ROOM] ? us[PSP_PROF_SCRIPT] - us[PSP_PROF_ROOM] : 0;
            if (debug_logging && n && script_us / n >= 15000u)
                lr_printf("event", "t=%u.%u script_ms=%u room=%d top=%s", lr_tenths() / 10, lr_tenths() % 10,
                    script_us / n / 1000, displayed_room, top);
        }
        // a short event line for a bad window, to tie drops to game moments
        if (debug_logging && (worst_us > 500000u || tenths_fps < 300u))
            lr_printf("event", "t=%u.%u slow fps=%u.%u worst_ms=%u room=%d", lr_tenths() / 10, lr_tenths() % 10,
                tenths_fps / 10, tenths_fps % 10, worst_us / 1000, displayed_room);
        if (log_on) psp_log(b);
        frames = 0;
        worst_us = 0;
        stat_t0 = now;
    }
}

} // extern "C"

#endif // AGS_PLATFORM_OS_PSP

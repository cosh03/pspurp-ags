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
#include <unistd.h>
#include <malloc.h>
#include <SDL.h>
#include <exception>
#include "platform/psp/psp_system.h"
#include "platform/psp/lastrun.h"
#include "platform/psp/psp_prefetch.h"
extern "C" {
#include "platform/psp/psp_exec.h"
}
#include <pwd.h>

PSP_MODULE_INFO("PSPURP AGS", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);
// all user memory but 3 MB (thread stacks: SDL audio, AGS audio, prefetch, callbacks)
PSP_HEAP_SIZE_KB(-3072);

#if __has_include("platform/psp/psp_version.h")
#include "platform/psp/psp_version.h"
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

void psp_log(const char *text)
{
    if (!log_on || !text) return;
    SceUID fd = sceIoOpen(log_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
    if (fd < 0) return;
    sceIoLseek32(fd, 0, PSP_SEEK_END);
    char t[24];
    unsigned ts = lr_tenths();
    int n = snprintf(t, sizeof t, "[%u.%u] ", ts / 10, ts % 10);
    sceIoWrite(fd, t, n);
    sceIoWrite(fd, text, strlen(text));
    size_t l = strlen(text);
    if (l == 0 || text[l - 1] != '\n') sceIoWrite(fd, "\n", 1);
    sceIoClose(fd);
}

unsigned psp_heap_used_kb(void)
{
    struct mallinfo mi = mallinfo();
    return (unsigned)(mi.uordblks / 1024);
}
unsigned psp_heap_total_kb(void) { return lr_heap_kb_value(); }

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
    pspDebugScreenSetBackColor(0xFF000066);
    pspDebugScreenSetTextColor(0xFFFFFFFF);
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
static int home_watchdog(SceSize, void *)
{
    sceKernelWaitSema(home_sema, 1, NULL);
    sceKernelDelayThread(3000000);
    lr_line("note", "HOME: the main loop did not leave within 3 s");
    psp_leave("home");
}
// Sleep/resume: flags only (logged by the main loop). The prefetch thread reopens its file if a read fails.
extern "C" { volatile unsigned psp_resume_gen; }
static volatile unsigned suspends;
static int power_callback(int, int flags, void *)
{
    if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) suspends++;
    else if (flags & PSP_POWER_CB_RESUME_COMPLETE) psp_resume_gen++;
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
static void *psp_new_fail(size_t n, void *caller)
{
    static char b[200];
    struct mallinfo mi = mallinfo();
    snprintf(b, sizeof b, "out of memory: new(%u) failed, heap used %u KB of %u KB, caller %p",
        (unsigned)n, (unsigned)(mi.uordblks / 1024), lr_heap_kb_value(), caller);
    lr_line("error", b);
    psp_log(b);
    throw std::bad_alloc();
}
void *operator new(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) return psp_new_fail(n, __builtin_return_address(0));
    return p;
}
void *operator new[](size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) return psp_new_fail(n, __builtin_return_address(0));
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

static char *ags_argv[8];
static char arg_game[300];

void psp_system_init(int *argc, char ***argv)
{
    scePowerSetClockFrequency(333, 333, 166);
    pspSdkDisableFPUExceptions();
    lr_measure_heap_kb();
    std::set_terminate(terminate_handler);
    int ac = *argc;
    char **av = *argv;
    if (ac > 0 && av[0] && av[0][0]) dir_of(own_dir, sizeof own_dir, av[0]);
    if (ac > 1 && av[1] && av[1][0] && strncmp(av[1], "pspurp-return=", 14) && strncmp(av[1], "tuprp-return=", 13)) {
        if (strchr(av[1], ':') || av[1][0] == '/') snprintf(game_dir, sizeof game_dir, "%s", av[1]);
        else snprintf(game_dir, sizeof game_dir, "%s/%s", own_dir, av[1]);
        if (ac > 2 && av[2] && av[2][0] && strcmp(av[2], "none")) snprintf(return_path, sizeof return_path, "%s", av[2]);
    } else {
        snprintf(game_dir, sizeof game_dir, "%s", own_dir);
    }
    size_t gl = strlen(game_dir);
    while (gl > 1 && game_dir[gl - 1] == '/' && game_dir[gl - 2] != ':') game_dir[--gl] = 0;
    chdir(game_dir);

    char lp[320];
    snprintf(lp, sizeof lp, "%s/lastrun.log", game_dir);
    const char *gname = strrchr(game_dir, '/');
    lr_start(lp, "ags", AGS_PSP_VERSION, gname ? gname + 1 : game_dir, game_dir, return_path);
    lr_printf("mem", "heap_kb=%u", lr_heap_kb_value());

    snprintf(lp, sizeof lp, "%s/debuglog", game_dir);
    SceIoStat st;
    if (sceIoGetstat(lp, &st) >= 0) {
        snprintf(log_path, sizeof log_path, "%s/agsdebug.log", game_dir);
        SceUID fd = sceIoOpen(log_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
        if (fd >= 0) { sceIoClose(fd); log_on = 1; }
    }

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
static unsigned frames;
static SceUInt64 stat_t0;
void psp_frame_tick(void)
{
    frames++;
    SceUInt64 now = sceKernelGetSystemTimeWide();
    if (!stat_t0) { stat_t0 = now; lr_milestone("first_frame"); return; }
    if (now - stat_t0 >= 10000000ULL) {
        unsigned tenths_fps = (unsigned)((SceUInt64)frames * 10000000ULL / (now - stat_t0));
        char b[300];
        char pf[120];
        psp_prefetch_stats(pf, sizeof pf);
        snprintf(b, sizeof b, "fps=%u.%u heap_used_kb=%u %s", tenths_fps / 10, tenths_fps % 10, psp_heap_used_kb(), pf);
        lr_stats(b);
        if (log_on) psp_log(b);
        frames = 0;
        stat_t0 = now;
    }
}

} // extern "C"

#endif // AGS_PLATFORM_OS_PSP

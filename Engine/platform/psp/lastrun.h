/* lastrun.log: the standard per-run log of every PSPURP player (format v1, pspurp-launcher/docs/lastrun.md).
 * One small file in the game's own folder, truncated at start; every line is appended with sceIoOpen/Write/Close
 * (no heap, no handle kept open) so it survives a hard power-off and an out-of-memory heap. No float printf
 * (newlib's dtoa allocates): pass tenths/ints. Same file in lovewrap-psp, fake08-psp, bitsy-psp, tic80-psp and
 * EasyRPG Player. */
#ifndef LASTRUN_H
#define LASTRUN_H
#ifdef __cplusplus
extern "C" {
#endif
/* path = folder + "/lastrun.log". Writes lastrun=1, player, version, build, game, game_dir, return, start, mem. */
void lr_start(const char *path, const char *player, const char *version, const char *game, const char *game_dir,
              const char *ret);
/* one key=value record; value may hold newlines (written as 2-space continuation lines). Text capped at 2 KB. */
void lr_line(const char *key, const char *value);
/* printf-style record (no %f) */
void lr_printf(const char *key, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void lr_flush(void);                                 /* pending lines to the card now (lr_set_sync(0)) */
void lr_flush_due(void);                             /* the same when the last flush is 500 ms old */
void lr_set_sync(int on);                            /* 0: lines buffered in RAM, written at most every 500 ms */
void lr_milestone(const char *name);                 /* milestone=<name> t=<s> */
void lr_stats(const char *pairs);                    /* stats=t=<s> <pairs>; skipped once the file passes 6 KB */
void lr_exit(const char *reason);                    /* exit=<reason> t=<s>; only the first call writes */
void lr_leave(const char *target);                   /* leave=launcher <path> | leave=xmb (target NULL) */
/* HOME exit callback: writes exit=home + leave=xmb, then sceKernelExitGame (to the XMB). Callable from any thread. */
void lr_home_exit_game(void) __attribute__((noreturn));
int lr_exited(void);                                 /* 1 once lr_exit was written */
int lr_has_error(void);                              /* 1 once an error= record was written */
/* libc heap size in KB (measured once, before other threads start), and the stored value */
unsigned lr_measure_heap_kb(void);
unsigned lr_heap_kb_value(void);
void lr_set_heap_kb(unsigned kb);                  /* test builds: pretend a smaller heap */
/* seconds since lr_start, in tenths */
unsigned lr_tenths(void);
/* Card-write safety (HW 2026-12-04, see psp_lastrun.c): power callback -> lr_suspend(1) on SUSPENDING/STANDBY,
 * lr_suspend(0) on RESUME_COMPLETE (the card locks are kept while asleep); below LR_MEM_FLOOR_KB free user memory no
 * card write at all (log lines stay in the RAM buffer, else stdout; lr_card_begin refuses, the caller keeps its
 * save / config pending and retries). */
#define LR_MEM_FLOOR_KB 1024
void lr_suspend(int on);
int lr_suspended(void);
int lr_mem_low(void);                 /* 1 below the floor; polls sceKernelTotalFreeMemSize at most every 250 ms */
int lr_card_ok(void);                 /* not suspended, not below the floor, extra gate ok */
void lr_set_gate(int (*ok)(void));    /* optional extra condition for card writes (0 = stdout only) */
void lr_set_io_sema(int sema);        /* a second log's semaphore (agsdebug.log), held with lastrun's */
/* save / config write: 1 = both card locks held (call lr_card_end after the close/rename), 0 = not now: keep the data
 * pending and retry later. Never call lr_line / lr_printf / psp_log while holding it. */
int lr_card_begin(const char *who, unsigned timeout_us);
void lr_card_end(void);
void lr_tty_line(const char *a, const char *b);   /* one line to stdout, never the card */
#ifdef __cplusplus
}
#endif
#endif

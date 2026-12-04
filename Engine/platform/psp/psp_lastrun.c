/* lastrun.log writer, see lastrun.h. Same file in lovewrap-psp, fake08-psp, bitsy-psp, tic80-psp and EasyRPG Player
 * (lastrun.cpp). Every line is appended with its own sceIoOpen/Write/Close: no FILE (no heap), no handle kept open.
 * A handle held open across other handles' appends must never be closed: closing it wrote its stale size back
 * to the directory entry on hardware and cut the file (Disposable's log kept only the last 2 lines). */
#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>
#include <malloc.h>
#include "platform/psp/lastrun.h"

static char lr_path[300];
static long lr_size;
static int lr_on, lr_done, lr_err;
static unsigned long long lr_t0;
static char lr_buf[2600];
/* Rolling log: header, milestones, notes and errors are kept in RAM too (lr_keep). Stats / event lines are only
 * appended; after LR_ROTATE of them the file is renamed to lastrun.1.log and a new lastrun.log starts with the kept
 * lines, so the two files always hold the header, the milestones and the last 60-120 stats lines, logging never
 * stops, and every line is on the card as soon as it is written (one rotation every ~30 min at one line / 30 s). */
#define LR_ROTATE 60
static char lr_keep[8192];
static int lr_keep_len, lr_stat_lines, lr_rotations;
static void lr_rotate(void);
/* One writer at a time: the PSP's FAT driver is not safe for two handles on one file. HW test 2026-12-04
 * (fattest): 3 threads doing open(APPEND)/write/close on one file lost 23% of the lines and leaked clusters even
 * with clean closes; with a rename/truncate in between (= lr_rotate) it leaked 200+ clusters per run, left ghost
 * directory entries, cross-linked the directory and freed a cluster of another file. The main thread, the audio
 * and prefetch threads, the HOME callback / watchdog, the out-of-memory path and the crash handler all log here,
 * so every record is formatted, buffered, flushed and rotated under this semaphore (a line that can't get it
 * within 1 s is dropped, never written unlocked). A write allocates its whole extent up front, so each file is
 * also capped (LR_MAX; stats rotation keeps the normal case far below it). */
#define LR_MAX (256 * 1024)
static SceUID lr_sema = -1;
static int lr_lock(void) {
	if (lr_sema < 0) return 1;
	SceUInt to = 1000000;
	return sceKernelWaitSema(lr_sema, 1, &to) >= 0;
}
static void lr_unlock(void) { if (lr_sema >= 0) sceKernelSignalSema(lr_sema, 1); }

unsigned lr_tenths(void) {
	if (!lr_on) return 0;
	return (unsigned)((sceKernelGetSystemTimeWide() - lr_t0) / 100000ULL);
}

static void lr_append_file(const char *s, int n) {   /* caller holds the lock */
	SceUID fd = sceIoOpen(lr_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
	if (fd >= 0) {
		sceIoLseek32(fd, 0, PSP_SEEK_END);
		sceIoWrite(fd, s, n);
		sceIoClose(fd);
	}
}

/* lr_set_sync(0): lines collect in RAM and go to the card in one append at most every 500 ms (lr_flush, also at
 * exit / leave / crash), instead of one open/write/close per line. A hard power-off loses the last <= 500 ms. */
static int lr_sync = 1;
static char lr_pend[8192];
static int lr_pend_len;
static unsigned long long lr_last_flush;
static void lr_flush_locked(void) {
	if (lr_pend_len > 0) {
		lr_append_file(lr_pend, lr_pend_len);
		lr_pend_len = 0;
	}
	lr_last_flush = sceKernelGetSystemTimeWide();
}
static void lr_flush_due_locked(void) {
	if (lr_pend_len > 0 && sceKernelGetSystemTimeWide() - lr_last_flush >= 500000ULL) lr_flush_locked();
}
void lr_flush(void) {
	if (!lr_lock()) return;
	lr_flush_locked();
	lr_unlock();
}
void lr_flush_due(void) {
	if (lr_pend_len <= 0 || sceKernelGetSystemTimeWide() - lr_last_flush < 500000ULL) return;
	if (!lr_lock()) return;
	lr_flush_due_locked();
	lr_unlock();
}
void lr_set_sync(int on) {
	if (!lr_lock()) return;
	lr_sync = on;
	if (on) lr_flush_locked();
	lr_unlock();
}

static void lr_write(const char *s, int n) {   /* caller holds the lock */
	if (!lr_on || n <= 0 || lr_size + n > LR_MAX) return;
	if (lr_sync) lr_append_file(s, n);
	else {
		if (lr_pend_len + n > (int)sizeof lr_pend) lr_flush_locked();
		if (n > (int)sizeof lr_pend) lr_append_file(s, n);
		else { memcpy(lr_pend + lr_pend_len, s, n); lr_pend_len += n; }
		lr_flush_due_locked();
	}
	lr_size += n;
}

static void lr_line_locked(const char *key, const char *value) {
	if (!lr_on) return;
	if (!strcmp(key, "error")) lr_err = 1;
	int n = snprintf(lr_buf, sizeof lr_buf, "%s=", key);
	const char *v = value ? value : "";
	int budget = 2048;
	for (; *v && n < (int)sizeof lr_buf - 8 && budget > 0; v++, budget--) {
		if (*v == '\r') continue;
		if (*v == '\n') {
			if (!v[1]) break;
			lr_buf[n++] = '\n'; lr_buf[n++] = ' '; lr_buf[n++] = ' ';
		} else lr_buf[n++] = *v;
	}
	if (*v && budget <= 0) { memcpy(lr_buf + n, " ...", 4); n += 4; }
	lr_buf[n++] = '\n';
	const int is_stat = !strcmp(key, "stats") || !strcmp(key, "event");
	if (is_stat && lr_stat_lines >= LR_ROTATE) lr_rotate();
	lr_write(lr_buf, n);
	if (is_stat) lr_stat_lines++;
	else if (lr_keep_len + n <= (int)sizeof lr_keep) { memcpy(lr_keep + lr_keep_len, lr_buf, n); lr_keep_len += n; }
}

void lr_line(const char *key, const char *value) {
	if (!lr_on || !lr_lock()) return;
	lr_line_locked(key, value);
	lr_unlock();
}

static void lr_rotate(void) {   /* caller holds the lock */
	lr_flush_locked();
	/* new file first (lastrun.new), then lastrun.log -> lastrun.1.log, then lastrun.new -> lastrun.log */
	char p_new[310], p_old[310];
	snprintf(p_new, sizeof p_new, "%.290s.new", lr_path);
	snprintf(p_old, sizeof p_old, "%s", lr_path);
	char *dot = strrchr(p_old, '.');
	if (!dot) return;
	snprintf(dot, sizeof p_old - (dot - p_old), ".1.log");
	SceUID fd = sceIoOpen(p_new, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0) { lr_stat_lines = 0; return; }
	sceIoWrite(fd, lr_keep, lr_keep_len);
	char b[96];
	int n = snprintf(b, sizeof b, "log=rotation %d t=%u.%u (older stats in lastrun.1.log)\n", ++lr_rotations,
		lr_tenths() / 10, lr_tenths() % 10);
	sceIoWrite(fd, b, n);
	sceIoClose(fd);
	sceIoRemove(p_old);
	sceIoRename(lr_path, p_old);
	sceIoRename(p_new, lr_path);
	lr_size = lr_keep_len + n;
	lr_stat_lines = 0;
}

void lr_printf(const char *key, const char *fmt, ...) {
	static char tmp[1024];
	if (!lr_on || !lr_lock()) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	lr_line_locked(key, tmp);
	lr_unlock();
}

void lr_start(const char *path, const char *player, const char *version, const char *game, const char *game_dir,
              const char *ret) {
	/* sceIo needs a full path (libc keeps its own cwd): a relative path is made absolute here */
	if (!strchr(path, ':')) {
		char cwd[240];
		if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
		size_t c = strlen(cwd);
		snprintf(lr_path, sizeof lr_path, "%s%s%s", cwd, c && cwd[c - 1] != '/' ? "/" : "", path);
	} else snprintf(lr_path, sizeof lr_path, "%s", path);
	lr_t0 = sceKernelGetSystemTimeWide();
	SceUID fd = sceIoOpen(lr_path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0) return;
	sceIoClose(fd);
	if (lr_sema < 0) lr_sema = sceKernelCreateSema("lastrun", 0, 1, 1, NULL);
	lr_on = 1; lr_size = 0; lr_done = 0;
	lr_keep_len = 0; lr_stat_lines = 0; lr_rotations = 0;
	{
		char p1[310];
		snprintf(p1, sizeof p1, "%s", lr_path);
		char *dot = strrchr(p1, '.');
		if (dot) { snprintf(dot, sizeof p1 - (dot - p1), ".1.log"); sceIoRemove(p1); }
	}
	lr_line("lastrun", "1");
	lr_line("player", player);
	lr_line("version", version);
	lr_line("build", __DATE__ " " __TIME__);
	lr_line("game", game);
	lr_line("game_dir", game_dir);
	lr_line("return", ret && *ret ? ret : "none");
	time_t t = time(NULL);
	struct tm tm;
	gmtime_r(&t, &tm);
	lr_printf("start", "%04d-%02d-%02d %02d:%02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
	          tm.tm_min, tm.tm_sec);
}

void lr_milestone(const char *name) {
	unsigned t = lr_tenths();
	lr_printf("milestone", "%s t=%u.%u", name, t / 10, t % 10);
}

void lr_stats(const char *pairs) {
	unsigned t = lr_tenths();
	lr_printf("stats", "t=%u.%u %s", t / 10, t % 10, pairs);
}

int lr_exited(void) { return lr_done; }
int lr_has_error(void) { return lr_err; }

void lr_exit(const char *reason) {
	if (!lr_on || lr_done) return;
	lr_done = 1;
	unsigned t = lr_tenths();
	lr_printf("exit", "%s t=%u.%u", reason, t / 10, t % 10);
	lr_flush();
}

/* HOME -> "Quit game? Yes", from the exit callback (its own thread): exit=home + leave=xmb in one write from a
 * stack buffer, then sceKernelExitGame like every PSP game. Never chain-loads the launcher (the system stays in
 * its exiting state after a HOME quit; a chain-loaded launcher would hang on "Please wait" at the next HOME). */
void lr_home_exit_game(void) {
	if (lr_on && !lr_done) {
		lr_done = 1;
		char b[64];
		unsigned t = lr_tenths();
		int n = snprintf(b, sizeof b, "exit=home t=%u.%u\nleave=xmb\n", t / 10, t % 10);
		if (lr_lock()) { lr_write(b, n); lr_flush_locked(); lr_unlock(); }
	} else lr_flush();
	sceKernelExitGame();
	for (;;) sceKernelSleepThread();
}

void lr_leave(const char *target) {
	if (target && *target) lr_printf("leave", "launcher %s", target);
	else lr_line("leave", "xmb");
	lr_flush();
}

/* The libc heap is one partition block (PSP_HEAP_SIZE_KB(-n): all but n KB of the user memory at the first malloc;
 * about 23 MB on a PSP-1000, about 51 MB on a 2000/3000/Street with MEMSIZE=1). Its unused room is measured by
 * moving the break up and straight back (no memory is touched); call before any other thread runs. */
static unsigned lr_heap_kb;
unsigned lr_measure_heap_kb(void) {
	free(malloc(16));                         /* make sure the heap block exists */
	unsigned lo = 0, hi = 128u << 20;
	while (hi - lo > 4096) {
		unsigned mid = ((lo + hi) / 2) & ~15u;
		void *r = sbrk((ptrdiff_t)mid);
		if (r == (void *)-1) hi = mid;
		else { sbrk(-(ptrdiff_t)mid); lo = mid; }
	}
	struct mallinfo mi = mallinfo();
	lr_heap_kb = (unsigned)((lo + (unsigned)mi.arena) / 1024);
	return lr_heap_kb;
}
unsigned lr_heap_kb_value(void) { return lr_heap_kb; }
void lr_set_heap_kb(unsigned kb) { lr_heap_kb = kb; }

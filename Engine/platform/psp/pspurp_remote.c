/* PSPURP remote input for the developer "PC control" mode. MIT.
 * Canonical copy: pspurp-launcher/src/pspurp_remote.{c,h}. Copies: pspurp-menu/src, ags-psp
 * Engine/platform/psp, lovewrap-psp native/src. Keep them identical.
 *
 * Only when the stick has PSP/GAME/PSPURP/dev.txt (developer mode) AND PSPLink's usbhostfs is loaded
 * (host0:): a small thread reads host0:/pspurp-input at most every 50 ms (every 1 s while host0: is
 * missing) and the code that reads the pad ORs in what it says. Callers never block on USB. The laptop
 * tools (psplink-host press.sh, stick.sh, launch.sh) write the file, one command per line:
 *     <seq> press <buttons hex> <lx|-1> <ly|-1> <ms>
 *     <seq> launch <game id>
 * A seq not seen before starts the command; a press lasts <ms> from when the PSP first read it.
 * No libc: the menu plugin is a kernel module. */
#include "pspurp_remote.h"
#include <pspkernel.h>
#include <pspiofilemgr.h>

static volatile int started, active, paused;
static volatile unsigned r_mask;
static volatile int r_lx = -1, r_ly = -1;
static volatile unsigned long long r_until;
static unsigned last_seq[2] = {0xFFFFFFFF, 0xFFFFFFFF};   /* press, launch */
static char launch_id[48];
static volatile int launch_pending;

static unsigned long long now_us(void) { return sceKernelGetSystemTimeWide(); }

static const char *skip_sp(const char *p) { while (*p == ' ' || *p == '\t') p++; return p; }
static const char *word(const char *p, char *out, int len) {
	int n = 0;
	p = skip_sp(p);
	while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') { if (n < len - 1) out[n++] = *p; p++; }
	out[n] = 0;
	return p;
}
static long num(const char *s, int base) {
	long v = 0;
	int neg = 0;
	if (*s == '-') { neg = 1; s++; }
	if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
	for (; *s; s++) {
		int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10
		      : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	return neg ? -v : v;
}
static int streq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

static void parse_line(const char *p) {
	char w[48];
	p = word(p, w, sizeof w);
	if (!w[0]) return;
	unsigned seq = (unsigned)num(w, 10);
	p = word(p, w, sizeof w);
	if (streq(w, "press")) {
		if (seq == last_seq[0]) return;
		last_seq[0] = seq;
		char a[16], b[16], c[16], d[16];
		p = word(p, a, sizeof a);
		p = word(p, b, sizeof b);
		p = word(p, c, sizeof c);
		p = word(p, d, sizeof d);
		long ms = d[0] ? num(d, 10) : 120;
		if (ms < 1) ms = 1;
		if (ms > 60000) ms = 60000;
		r_mask = (unsigned)num(a, 16);
		r_lx = b[0] ? (int)num(b, 10) : -1;
		r_ly = c[0] ? (int)num(c, 10) : -1;
		r_until = now_us() + (unsigned long long)ms * 1000;
	} else if (streq(w, "launch")) {
		if (seq == last_seq[1]) return;
		last_seq[1] = seq;
		word(p, launch_id, sizeof launch_id);
		if (launch_id[0]) launch_pending = 1;
	}
}

static int poller(SceSize args, void *argp) {
	static char buf[512];
	for (;;) {
		if (paused) { sceKernelDelayThread(200000); continue; }
		SceUID fd = sceIoOpen("host0:/pspurp-input", PSP_O_RDONLY, 0);
		if (fd < 0) {
			/* 0x80020321: no host0: device (PSPLink not loaded yet) */
			sceKernelDelayThread(fd == (int)0x80020321 ? 1000000 : 50000);
			continue;
		}
		int n = sceIoRead(fd, buf, sizeof buf - 1);
		sceIoClose(fd);
		if (n > 0) {
			buf[n] = 0;
			char *line = buf;
			for (char *q = buf;; q++) {
				if (*q == '\n' || *q == 0) {
					int end = *q == 0;
					*q = 0;
					parse_line(line);
					if (end) break;
					line = q + 1;
				}
			}
		}
		sceKernelDelayThread(50000);
	}
	return 0;
}

int pspurp_remote_start(int kernel) {
	if (active) return 1;   /* not started yet, or started without dev.txt: (re)check */
	started = 1;
	static const char *FLAGS[] = {"ms0:/PSP/GAME/PSPURP/dev.txt", "ef0:/PSP/GAME/PSPURP/dev.txt"};
	SceIoStat st;
	int dev = 0;
	for (int i = 0; i < 2 && !dev; i++) dev = sceIoGetstat(FLAGS[i], &st) >= 0;
	if (!dev) return 0;
	SceUID th = sceKernelCreateThread("pspurp remote", poller, 0x18, 0x2000, kernel ? 0 : PSP_THREAD_ATTR_USER, NULL);
	if (th < 0) return 0;
	sceKernelStartThread(th, 0, NULL);
	active = 1;
	return 1;
}

int pspurp_remote_active(void) { return active; }
void pspurp_remote_pause(int p) { paused = p; }

unsigned pspurp_remote_buttons(void) {
	if (!active || !r_mask) return 0;
	if (now_us() >= r_until) { r_mask = 0; return 0; }
	return r_mask;
}

void pspurp_remote_apply(SceCtrlData *pad) {
	if (!started) pspurp_remote_start(0);
	if (!active || !r_until) return;
	if (now_us() >= r_until) { r_mask = 0; r_until = 0; return; }
	pad->Buttons |= r_mask;
	if (r_lx >= 0) pad->Lx = (unsigned char)(r_lx > 255 ? 255 : r_lx);
	if (r_ly >= 0) pad->Ly = (unsigned char)(r_ly > 255 ? 255 : r_ly);
}

int pspurp_remote_launch(char *id, int len) {
	if (!launch_pending) return 0;
	launch_pending = 0;
	int n = 0;
	while (launch_id[n] && n < len - 1) { id[n] = launch_id[n]; n++; }
	id[n] = 0;
	return n > 0;
}

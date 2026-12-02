//=============================================================================
//
// PSP sprite prefetch: a background thread reads the raw (still compressed)
// data of sprites the engine is about to need (the next frames of running
// view loops) from the sprite file with its own file handle, so that Memory
// Stick reads do not stall animation. SpriteFile::LoadSprite takes a ready
// buffer instead of reading the file; decoding stays on the main thread.
//
//=============================================================================
#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP

#include <pspkernel.h>
#include <pspiofilemgr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform/psp/psp_system.h"
#include "platform/psp/psp_prefetch.h"
extern "C" {
#include "platform/psp/lastrun.h"
}

namespace {

enum SlotState { kFree = 0, kQueued, kReading, kReady };
struct Slot
{
    volatile int state = kFree;
    int index = -1;
    int64_t off = 0;
    uint32_t len = 0;
    uint8_t *buf = nullptr;
    uint32_t seq = 0;
};

const int NUM_SLOTS = 24;
const uint32_t BUDGET = 2u * 1024 * 1024;   // bytes held in queued/ready slots
const uint32_t MAX_ONE = 640u * 1024;       // bigger sprites are read by the engine itself

Slot slots[NUM_SLOTS];
char file_path[300];
int64_t file_base;
SceUID sema = -1, thread = -1;
SceUID fd = -1;
volatile uint32_t held, seq_counter;
volatile unsigned stat_hits, stat_waits, stat_requests, stat_dropped, stat_errors;
volatile unsigned long long stat_read_us, stat_bytes;
bool enabled;

struct Lock
{
    int intr;
    Lock() : intr(sceKernelCpuSuspendIntr()) {}
    ~Lock() { sceKernelCpuResumeIntr(intr); }
};

} // namespace
extern "C" volatile unsigned psp_resume_gen;
namespace {
unsigned fd_gen;

bool read_at(int64_t off, uint8_t *buf, uint32_t len)
{
    // a handle opened before a sleep is dead after the resume: reopen first
    if (fd >= 0 && fd_gen != psp_resume_gen)
    {
        sceIoClose(fd);
        fd = -1;
    }
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        if (fd < 0) fd_gen = psp_resume_gen;
        if (fd < 0)
            fd = sceIoOpen(file_path, PSP_O_RDONLY, 0);
        if (fd < 0)
            return false;
        if (sceIoLseek(fd, off, PSP_SEEK_SET) == off && sceIoRead(fd, buf, len) == (int)len)
            return true;
        // after a sleep the old handle may be dead: reopen once
        sceIoClose(fd);
        fd = -1;
    }
    return false;
}

int prefetch_thread(SceSize, void *)
{
    psp_thread_init();
    for (;;)
    {
        sceKernelWaitSema(sema, 1, NULL);
        for (;;)
        {
            // oldest queued slot
            Slot *s = nullptr;
            {
                Lock l;
                for (auto &c : slots)
                    if (c.state == kQueued && c.buf && (!s || c.seq < s->seq)) s = &c;
                if (s) s->state = kReading;
            }
            if (!s) break;
            SceUInt64 t0 = sceKernelGetSystemTimeWide();
            bool ok = s->buf && read_at(file_base + s->off, s->buf, s->len);
            stat_read_us += sceKernelGetSystemTimeWide() - t0;
            uint8_t *drop = nullptr;
            {
                Lock l;
                if (ok)
                {
                    s->state = kReady;
                    stat_bytes += s->len;
                }
                else
                {
                    stat_errors++;
                    drop = s->buf;
                    held -= s->len;
                    s->buf = nullptr;
                    s->index = -1;
                    s->state = kFree;
                }
            }
            free(drop); // never call into libc (locks) with interrupts off
        }
    }
    return 0;
}

} // namespace

extern "C" int psp_sw_prefetch; // psp.cfg psp_prefetch=0 turns the prefetcher off (psp_system.cpp)
extern "C" void psp_prefetch_init(const char *path, long long base)
{
    if (!psp_sw_prefetch) return;
    snprintf(file_path, sizeof file_path, "%s", path);
    file_base = base;
    if (sema < 0)
    {
        sema = sceKernelCreateSema("ags prefetch", 0, 0, 1000, NULL);
        // lower priority than the main thread (0x20): reads block in the kernel anyway
        thread = sceKernelCreateThread("ags prefetch", prefetch_thread, 0x24, 0x4000, PSP_THREAD_ATTR_USER, NULL);
        if (thread >= 0)
            sceKernelStartThread(thread, 0, NULL);
    }
    enabled = thread >= 0;
    if (psp_debug_logging()) lr_printf("prefetch", "file=%s base=%lld %s", path, base, enabled ? "on" : "off");
}

extern "C" void psp_prefetch_request(int index, long long off, unsigned len)
{
    if (!enabled || len == 0 || len > MAX_ONE)
        return;
    int free_slot = -1;
    {
        Lock l;
        for (int i = 0; i < NUM_SLOTS; ++i)
        {
            if (slots[i].state != kFree && slots[i].index == index)
                return; // already queued / read
            if (slots[i].state == kFree && free_slot < 0)
                free_slot = i;
        }
        if (free_slot < 0 || held + len > BUDGET)
        {
            stat_dropped++;
            return;
        }
        held += len;
        slots[free_slot].state = kQueued; // reserved; buffer below
        slots[free_slot].index = index;
        slots[free_slot].buf = nullptr;
    }
    uint8_t *buf = (uint8_t *)malloc(len);
    Lock l;
    Slot &s = slots[free_slot];
    if (!buf)
    {
        held -= len;
        s.state = kFree;
        s.index = -1;
        return;
    }
    // state stays kQueued only once the buffer is set: the thread skips slots without one
    s.buf = buf;
    s.off = off;
    s.len = len;
    s.seq = ++seq_counter;
    stat_requests++;
    sceKernelSignalSema(sema, 1);
}

extern "C" int psp_prefetch_take(int index, unsigned char **buf, unsigned *len)
{
    if (!enabled)
        return 0;
    for (int spins = 0;; ++spins)
    {
        uint8_t *drop = nullptr;
        {
            Lock l;
            Slot *s = nullptr;
            for (auto &c : slots)
                if (c.state != kFree && c.index == index) { s = &c; break; }
            if (!s)
                return 0;
            if (s->state == kQueued && s->buf)
            {
                // not started: the engine reads it now itself
                drop = s->buf;
                held -= s->len;
                s->buf = nullptr;
                s->state = kFree;
                s->index = -1;
            }
            if (s->state == kReady)
            {
                *buf = s->buf;
                *len = s->len;
                held -= s->len;
                s->buf = nullptr;
                s->state = kFree;
                s->index = -1;
                stat_hits++;
                if (spins) stat_waits++;
                return 1;
            }
        }
        if (drop)
        {
            free(drop);
            return 0;
        }
        // being read right now (or the request is still being set up): wait rather than read twice
        sceKernelDelayThread(500);
    }
}

extern "C" void psp_prefetch_stats(char *out, int n)
{
    snprintf(out, n, "pf_req=%u pf_hit=%u pf_wait=%u pf_drop=%u pf_err=%u pf_kb=%u pf_ms=%u",
        stat_requests, stat_hits, stat_waits, stat_dropped, stat_errors,
        (unsigned)(stat_bytes / 1024), (unsigned)(stat_read_us / 1000));
}

#endif // AGS_PLATFORM_OS_PSP

//=============================================================================
//
// PSP sprite prefetch: a background thread reads the raw (still compressed)
// data of sprites the engine is about to need (the next frames of running
// view loops) from the sprite file with its own file handle, so that Memory
// Stick reads do not stall animation. SpriteFile::LoadSprite decodes from a
// ready buffer instead of reading the file; decoding stays on the main thread.
// Read buffers are kept after use (least recently used dropped first) as a
// cache of compressed sprite data: a long full-screen animation loop that the
// decoded sprite cache cannot hold (e.g. a 640x400 title animation) is read
// from the card once, then only decoded. The cache grows with the free heap.
// Decoding of the next frames is done ahead on the same (lower priority)
// thread when a decoder is set (SpriteFile): it runs while the main thread
// waits for the GE / the frame timer, so a 500 KB frame no longer costs the
// main thread ~90 ms of inflate. At most DEC_BUDGET bytes are held decoded.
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
void *__real_malloc(size_t n); // psp_bigalloc.c wraps malloc
}

namespace {

enum SlotState { kFree = 0, kQueued, kReading, kReady, kDecoding };
struct Slot
{
    volatile int state = kFree;
    int index = -1;
    int64_t off = 0;
    uint32_t len = 0;
    uint8_t *buf = nullptr;
    uint32_t seq = 0;
    uint32_t used = 0;  // last request / take (LRU stamp)
    volatile int want = 0;          // requested again while kept: decode it ahead
    void *decoded = nullptr;        // decoder output (handed over by take)
    uint32_t dec_bytes = 0;
};

const int NUM_SLOTS = 96;
const uint32_t BUDGET_MIN = 2u * 1024 * 1024;  // bytes held in queued/ready slots, at least
const uint32_t BUDGET_MAX = 10u * 1024 * 1024; // and at most (free heap permitting)
const uint32_t HEAP_KEEP_KB = 9u * 1024;       // free heap left to everything else
const uint32_t MAX_ONE = 640u * 1024;          // bigger sprites are read by the engine itself
const uint32_t DEC_BUDGET = 1536u * 1024;      // decoded frames held ahead

Slot slots[NUM_SLOTS];
char file_path[300];
int64_t file_base;
SceUID sema = -1, thread = -1;
SceUID fd = -1;
volatile uint32_t held, seq_counter;
uint32_t use_clock, budget = BUDGET_MIN, budget_check;
volatile uint32_t dec_held;
volatile unsigned stat_decoded, stat_dec_hits;
volatile unsigned long long stat_dec_us;
psp_prefetch_decoder_fn dec_fn;
psp_prefetch_free_fn dec_free;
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
            if (!s)
            {
                // no reads pending: decode a kept frame the engine asked for again (oldest request first)
                Slot *d = nullptr;
                void *stale = nullptr;
                {
                    Lock l;
                    if (dec_fn)
                        for (auto &c : slots)
                            if (c.state == kReady && c.want && !c.decoded && (!d || (int32_t)(c.used - d->used) < 0)) d = &c;
                    if (d && dec_held >= DEC_BUDGET)
                    {
                        // full: give up the decoded frame least recently asked for, if older than this request
                        // (a frame the engine then did not load, e.g. drawn from a cached texture)
                        Slot *old = nullptr;
                        for (auto &c : slots)
                            if (c.state == kReady && c.decoded && (!old || (int32_t)(c.used - old->used) < 0)) old = &c;
                        if (old && (int32_t)(old->used - d->used) < 0)
                        {
                            stale = old->decoded;
                            dec_held -= old->dec_bytes;
                            old->decoded = nullptr;
                            old->dec_bytes = 0;
                        }
                        else
                            d = nullptr;
                    }
                    if (d) d->state = kDecoding;
                }
                if (stale) dec_free(stale);
                if (!d) break;
                SceUInt64 t0 = sceKernelGetSystemTimeWide();
                unsigned bytes = 0;
                void *out = dec_fn(d->buf, d->len, &bytes);
                stat_dec_us += sceKernelGetSystemTimeWide() - t0;
                Lock l;
                d->want = 0;
                d->decoded = out;
                d->dec_bytes = out ? bytes : 0;
                dec_held += d->dec_bytes;
                if (out) stat_decoded++;
                d->state = kReady;
                continue;
            }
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
        // lower priority than the main thread (0x20): reads block in the kernel anyway; decoding (inflate,
        // exception unwinding on a failed allocation) needs more than a read-only thread
        thread = sceKernelCreateThread("ags prefetch", prefetch_thread, 0x24, 0x10000, PSP_THREAD_ATTR_USER, NULL);
        if (thread >= 0)
            sceKernelStartThread(thread, 0, NULL);
    }
    enabled = thread >= 0;
    if (psp_debug_logging()) lr_printf("prefetch", "file=%s base=%lld %s", path, base, enabled ? "on" : "off");
}

// Budget for held buffers: what the heap can spare beyond HEAP_KEEP_KB (checked every 32 requests)
static uint32_t current_budget()
{
    if ((budget_check++ & 31) == 0)
    {
        const unsigned total = psp_heap_total_kb(), used = psp_heap_used_kb();
        const unsigned free_kb = total > used ? total - used : 0;
        // the free heap already excludes what we hold: allow held + the spare part
        const uint32_t spare = free_kb > HEAP_KEEP_KB ? (free_kb - HEAP_KEEP_KB) * 1024u : 0;
        uint32_t b = held + spare;
        budget = b < BUDGET_MIN ? BUDGET_MIN : b > BUDGET_MAX ? BUDGET_MAX : b;
    }
    return budget;
}

// Frees ready (kept) buffers, least recently used first, until `need` more bytes fit in the budget and a
// slot is free. Main thread only (the prefetch thread never touches ready slots). Returns a free slot or -1.
static int make_room(uint32_t need)
{
    const uint32_t limit = current_budget();
    for (;;)
    {
        int free_slot = -1, lru = -1;
        uint8_t *drop = nullptr;
        void *dec = nullptr;
        {
            Lock l;
            for (int i = 0; i < NUM_SLOTS; ++i)
            {
                if (slots[i].state == kFree && free_slot < 0) free_slot = i;
                if (slots[i].state == kReady && (lru < 0 || (int32_t)(slots[i].used - slots[lru].used) < 0)) lru = i;
            }
            if (free_slot >= 0 && held + need <= limit)
                return free_slot;
            if (lru < 0)
                return -1;
            drop = slots[lru].buf;
            held -= slots[lru].len;
            dec = slots[lru].decoded;
            dec_held -= slots[lru].dec_bytes;
            slots[lru].decoded = nullptr;
            slots[lru].dec_bytes = 0;
            slots[lru].want = 0;
            slots[lru].buf = nullptr;
            slots[lru].index = -1;
            slots[lru].state = kFree;
        }
        free(drop);
        if (dec) dec_free(dec);
    }
}

extern "C" void psp_prefetch_request(int index, long long off, unsigned len)
{
    if (!enabled || len == 0 || len > MAX_ONE)
        return;
    {
        Lock l;
        for (int i = 0; i < NUM_SLOTS; ++i)
            if (slots[i].state != kFree && slots[i].index == index)
            {
                slots[i].used = ++use_clock;
                // kept from an earlier pass: have it decoded ahead
                if (slots[i].state == kReady && dec_fn && !slots[i].want && !slots[i].decoded)
                {
                    slots[i].want = 1;
                    sceKernelSignalSema(sema, 1);
                }
                return; // already queued / read / kept
            }
    }
    const int free_slot = make_room(len);
    if (free_slot < 0)
    {
        stat_dropped++;
        return;
    }
    {
        Lock l;
        if (slots[free_slot].state != kFree)
        {
            stat_dropped++;
            return;
        }
        held += len;
        slots[free_slot].state = kQueued; // reserved; buffer below
        slots[free_slot].index = index;
        slots[free_slot].buf = nullptr;
        slots[free_slot].used = ++use_clock;
    }
    // the small-block heap, never the big-block region (psp_bigalloc.c): the region's room is planned for the
    // sprite / texture caches and room data; free() tells the two apart
    uint8_t *buf = (uint8_t *)__real_malloc(len);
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

extern "C" int psp_prefetch_take(int index, unsigned char **buf, unsigned *len, void **decoded)
{
    *decoded = nullptr;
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
                // the buffer stays here (kept, LRU): valid until the next request / take / forget call
                *buf = s->buf;
                *len = s->len;
                s->used = ++use_clock;
                s->want = 0;
                if (s->decoded)
                {
                    *decoded = s->decoded;
                    dec_held -= s->dec_bytes;
                    s->decoded = nullptr;
                    s->dec_bytes = 0;
                    stat_dec_hits++;
                    sceKernelSignalSema(sema, 1); // budget freed: more may be decoded ahead
                }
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

// drop one sprite's kept data (it did not decode) or, with index < 0, all kept data (low memory)
extern "C" void psp_prefetch_forget(int index)
{
    if (!enabled)
        return;
    for (int i = 0; i < NUM_SLOTS; ++i)
    {
        uint8_t *drop = nullptr;
        void *dec = nullptr;
        {
            Lock l;
            Slot &s = slots[i];
            if (s.state == kReady && (index < 0 || s.index == index))
            {
                dec = s.decoded;
                dec_held -= s.dec_bytes;
                s.decoded = nullptr;
                s.dec_bytes = 0;
                s.want = 0;
                drop = s.buf;
                held -= s.len;
                s.buf = nullptr;
                s.index = -1;
                s.state = kFree;
            }
        }
        free(drop);
        if (dec) dec_free(dec);
    }
}

extern "C" void psp_prefetch_set_decoder(psp_prefetch_decoder_fn fn, psp_prefetch_free_fn release)
{
    if (release) dec_free = release; // kept: decoded objects may still be held
    dec_fn = fn;
}

extern "C" void psp_prefetch_stats(char *out, int n)
{
    snprintf(out, n, "pf_req=%u pf_hit=%u pf_wait=%u pf_drop=%u pf_err=%u pf_kb=%u pf_ms=%u pf_held_kb=%u/%u pf_dec=%u pf_dec_hit=%u pf_dec_ms=%u",
        stat_requests, stat_hits, stat_waits, stat_dropped, stat_errors,
        (unsigned)(stat_bytes / 1024), (unsigned)(stat_read_us / 1000), (unsigned)(held / 1024), (unsigned)(budget / 1024),
        stat_decoded, stat_dec_hits, (unsigned)(stat_dec_us / 1000));
}

#endif // AGS_PLATFORM_OS_PSP

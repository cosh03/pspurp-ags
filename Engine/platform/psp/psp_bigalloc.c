/* Big-block arena for the PSP build (see psp_bigalloc.h).
 *
 * newlib's malloc keeps everything in one heap. On the PSP the sprite cache and textures churn blocks of
 * 50 KB - 1 MB while scripts and the engine keep many small long-lived blocks; the small ones settle in the holes
 * the big ones leave, and after a few minutes no 400 KB hole is left with 25 MB free (IOAWN4T, PPSSPP + PSP).
 * Here malloc / calloc / realloc / free are wrapped (-Wl,--wrap): requests of BIG_MIN bytes or more come from
 * one region reserved at startup (and room data in a second one, the room arena), managed in 4 KB pages with best fit and coalescing, so small blocks can never
 * pin holes between big ones. When the region is full the request falls back to newlib. */
#include <pspkernel.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <malloc.h>
#include "platform/psp/psp_bigalloc.h"

void *__real_malloc(size_t n);
void __real_free(void *p);
void *__real_calloc(size_t n, size_t m);
void *__real_realloc(void *p, size_t n);

#define PAGE 4096u
#define BIG_MIN (48u * 1024u)
#define MAX_RANGES 2048

/* Region 0: general big blocks. Region 1 (optional): the room arena - a room's backgrounds and masks are
 * loaded into it while psp_alloc_room is set and all freed when the room unloads, so after any number of room
 * changes it is empty again and a big room never meets a heap fragmented by sprites and textures. */
struct Region {
    uint8_t *base, *end;
    unsigned npages;
    uint16_t *alloc_len;      /* pages of the block starting at page i (0 = no block starts here) */
    uint32_t *alloc_caller;   /* who allocated the block starting at page i (memory breakdown) */
    struct { uint16_t start, len; } fr[MAX_RANGES]; /* free ranges, sorted by start */
    int nfr;
    unsigned used_pages, peak_pages;
};
static struct Region regs[2];
void *volatile psp_alloc_caller;            /* set by operator new around its malloc */
volatile int psp_alloc_room;                /* room loading: big blocks go to the room arena */
static volatile unsigned fallbacks;

static inline int lock(void) { return sceKernelCpuSuspendIntr(); }
static inline void unlock(int s) { sceKernelCpuResumeIntr(s); }

static void *region_alloc(struct Region *g, size_t n, void *ra);
static void region_free(struct Region *g, void *p);

/* Bookkeeping arrays of a region: alloc_caller (uint32) first, 16-byte aligned, then alloc_len (uint16).
 * They used to be alloc_len then alloc_caller, so with an odd page count alloc_caller sat at a 2-byte offset
 * and its stores raised an "Address store" exception: on hardware the PSP powered off (heap size, hence the
 * page count, differs from PPSSPP). */
#define META_BYTES(pages) (16u + (pages) * (sizeof(uint32_t) + sizeof(uint16_t)))
static void set_meta(struct Region *g, uint8_t *meta, unsigned pages)
{
    g->alloc_caller = (uint32_t *)(((uintptr_t)meta + 15u) & ~(uintptr_t)15u);
    g->alloc_len = (uint16_t *)(g->alloc_caller + pages);
    memset(g->alloc_caller, 0, pages * sizeof(uint32_t));
    memset(g->alloc_len, 0, pages * sizeof(uint16_t));
}

static unsigned region_init(struct Region *g, unsigned kb)
{
    unsigned pages = kb * 1024u / PAGE;
    if (pages > 65535u) pages = 65535u;
    while (pages > 256u) {
        uint8_t *r = __real_malloc(pages * PAGE + PAGE + META_BYTES(pages));
        if (r) {
            g->base = (uint8_t *)(((uintptr_t)r + PAGE - 1) & ~(uintptr_t)(PAGE - 1));
            g->end = g->base + pages * PAGE;
            set_meta(g, g->end, pages);
            g->npages = pages;
            g->fr[0].start = 0; g->fr[0].len = (uint16_t)pages; g->nfr = 1;
            return pages * PAGE / 1024u;
        }
        pages -= pages / 8u;
    }
    return 0;
}

unsigned psp_bigalloc_init(unsigned kb) { return region_init(&regs[0], kb); }
/* the room arena is carved out of the general region (one block, taken while it is still unfragmented) */
unsigned psp_bigalloc_init_room_arena(unsigned kb)
{
    if (regs[1].base) return regs[1].npages * (PAGE / 1024u);
    unsigned pages = kb * 1024u / PAGE;
    while (pages > 64u) {
        uint8_t *b = region_alloc(&regs[0], (size_t)pages * PAGE, __builtin_return_address(0));
        uint8_t *meta = b ? __real_malloc(META_BYTES(pages)) : NULL;
        if (b && meta) {
            struct Region *g = &regs[1];
            g->base = b;
            g->end = b + pages * PAGE;
            set_meta(g, meta, pages);
            g->npages = pages;
            g->fr[0].start = 0; g->fr[0].len = (uint16_t)pages; g->nfr = 1;
            return pages * PAGE / 1024u;
        }
        if (b) region_free(&regs[0], b);
        pages -= pages / 8u;
    }
    return 0;
}

static void *region_alloc(struct Region *g, size_t n, void *ra)
{
    if (!g->base) return NULL;
    const unsigned need = (unsigned)((n + PAGE - 1) / PAGE);
    int s = lock();
    int best = -1;
    for (int i = 0; i < g->nfr; i++)
        if (g->fr[i].len >= need && (best < 0 || g->fr[i].len < g->fr[best].len)) {
            best = i;
            if (g->fr[i].len == need) break;
        }
    void *p = NULL;
    if (best >= 0) {
        const unsigned start = g->fr[best].start;
        if (g->fr[best].len == need) {
            memmove(&g->fr[best], &g->fr[best + 1], (g->nfr - best - 1) * sizeof g->fr[0]);
            g->nfr--;
        } else {
            g->fr[best].start += need;
            g->fr[best].len -= need;
        }
        g->alloc_len[start] = (uint16_t)need;
        g->alloc_caller[start] = (uint32_t)(uintptr_t)(psp_alloc_caller ? psp_alloc_caller : ra);
        g->used_pages += need;
        if (g->used_pages > g->peak_pages) g->peak_pages = g->used_pages;
        p = g->base + start * PAGE;
    }
    unlock(s);
    return p;
}

static void *big_alloc(size_t n, void *ra)
{
    void *p = NULL;
    if (psp_alloc_room && regs[1].base)
        p = region_alloc(&regs[1], n, ra);
    if (!p)
        p = region_alloc(&regs[0], n, ra);
    return p;
}

static inline struct Region *region_of(const void *p)
{
    for (int i = 1; i >= 0; i--) /* the room arena first: it lies inside the general region */
        if (regs[i].base && (const uint8_t *)p >= regs[i].base && (const uint8_t *)p < regs[i].end) return &regs[i];
    return NULL;
}

static void region_free(struct Region *g, void *p)
{
    const unsigned start = (unsigned)(((uint8_t *)p - g->base) / PAGE);
    int s = lock();
    const unsigned len = g->alloc_len[start];
    if (!len) { unlock(s); return; }          /* not a block start: ignore rather than corrupt the lists */
    g->alloc_len[start] = 0;
    g->used_pages -= len;
    int i = 0;
    while (i < g->nfr && g->fr[i].start < start) i++;
    const int merge_prev = i > 0 && g->fr[i - 1].start + g->fr[i - 1].len == start;
    const int merge_next = i < g->nfr && start + len == g->fr[i].start;
    if (merge_prev && merge_next) {
        g->fr[i - 1].len += len + g->fr[i].len;
        memmove(&g->fr[i], &g->fr[i + 1], (g->nfr - i - 1) * sizeof g->fr[0]);
        g->nfr--;
    } else if (merge_prev) {
        g->fr[i - 1].len += len;
    } else if (merge_next) {
        g->fr[i].start = (uint16_t)start;
        g->fr[i].len += len;
    } else if (g->nfr < MAX_RANGES) {
        memmove(&g->fr[i + 1], &g->fr[i], (g->nfr - i) * sizeof g->fr[0]);
        g->fr[i].start = (uint16_t)start; g->fr[i].len = (uint16_t)len;
        g->nfr++;
    } /* else: the range is lost (cannot happen with 4 KB pages and 2048 ranges in practice) */
    unlock(s);
}

void *__wrap_malloc(size_t n)
{
    if (n >= BIG_MIN) {
        void *p = big_alloc(n, __builtin_return_address(0));
        if (p) return p;
        fallbacks++;
    }
    return __real_malloc(n);
}

void __wrap_free(void *p)
{
    if (!p) return;
    struct Region *g = region_of(p);
    if (g) region_free(g, p);
    else __real_free(p);
}

void *__wrap_calloc(size_t n, size_t m)
{
    const size_t t = n * m;
    if (m && t / m != n) return NULL;
    if (t >= BIG_MIN) {
        void *p = big_alloc(t, __builtin_return_address(0));
        if (p) { memset(p, 0, t); return p; }
        fallbacks++;
    }
    return __real_calloc(n, m);
}

void *__wrap_realloc(void *p, size_t n)
{
    if (!p) return __wrap_malloc(n);
    struct Region *g = region_of(p);
    if (!g) {
        if (n < BIG_MIN) return __real_realloc(p, n);
        void *q = big_alloc(n, __builtin_return_address(0));
        if (!q) { fallbacks++; return __real_realloc(p, n); }
        size_t old = malloc_usable_size(p);
        memcpy(q, p, old < n ? old : n);
        __real_free(p);
        return q;
    }
    const unsigned start = (unsigned)(((uint8_t *)p - g->base) / PAGE);
    const size_t have = (size_t)g->alloc_len[start] * PAGE;
    if (n <= have && n >= BIG_MIN) return p;
    if (n == 0) { region_free(g, p); return NULL; }
    void *q = __wrap_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, have < n ? have : n);
    region_free(g, p);
    return q;
}

/* "caller:KB" of the 8 biggest users of the general region (symbolize with psp-addr2line) */
void psp_bigalloc_top(char *out, int size)
{
    struct Region *g = &regs[0];
    struct { uint32_t caller; unsigned pages; } t[64];
    int nt = 0;
    int s = lock();
    for (unsigned i = 0; i < g->npages; i++) {
        if (!g->alloc_len[i]) continue;
        int k = 0;
        while (k < nt && t[k].caller != g->alloc_caller[i]) k++;
        if (k == nt) { if (nt == 64) continue; t[nt].caller = g->alloc_caller[i]; t[nt].pages = 0; nt++; }
        t[k].pages += g->alloc_len[i];
    }
    unlock(s);
    int n = 0;
    out[0] = 0;
    for (int r = 0; r < 8 && nt > 0 && n < size; r++) {
        int best = 0;
        for (int k = 1; k < nt; k++) if (t[k].pages > t[best].pages) best = k;
        n += snprintf(out + n, size - n, "%s%08x:%u", r ? " " : "", (unsigned)t[best].caller, t[best].pages * (PAGE / 1024u));
        t[best] = t[--nt];
    }
}

static void region_stats(struct Region *g, unsigned *used_kb, unsigned *size_kb, unsigned *largest_kb)
{
    int s = lock();
    unsigned largest = 0;
    for (int i = 0; i < g->nfr; i++) if (g->fr[i].len > largest) largest = g->fr[i].len;
    unlock(s);
    *used_kb = g->used_pages * (PAGE / 1024u);
    *size_kb = g->npages * (PAGE / 1024u);
    *largest_kb = largest * (PAGE / 1024u);
}

void psp_bigalloc_stats(unsigned *used_kb, unsigned *size_kb, unsigned *largest_kb, unsigned *fallback_count)
{
    region_stats(&regs[0], used_kb, size_kb, largest_kb);
    *fallback_count = fallbacks;
}

void psp_bigalloc_room_stats(unsigned *used_kb, unsigned *size_kb, unsigned *largest_kb)
{
    region_stats(&regs[1], used_kb, size_kb, largest_kb);
}

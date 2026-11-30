/* Big-block arena for the PSP build (see psp_bigalloc.h).
 *
 * newlib's malloc keeps everything in one heap. On the PSP the sprite cache and textures churn blocks of
 * 50 KB - 1 MB while scripts and the engine keep many small long-lived blocks; the small ones settle in the holes
 * the big ones leave, and after a few minutes no 400 KB hole is left with 25 MB free (IOAWN4T, PPSSPP + PSP).
 * Here malloc / calloc / realloc / free are wrapped (-Wl,--wrap): requests of BIG_MIN bytes or more come from
 * one region reserved at startup, managed in 4 KB pages with best fit and coalescing, so small blocks can never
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

static uint8_t *region, *region_end;
static unsigned npages;
static uint16_t *alloc_len;                 /* pages of the block starting at page i (0 = no block starts here) */
static uint32_t *alloc_caller;              /* who allocated the block starting at page i (memory breakdown) */
void *volatile psp_alloc_caller;            /* set by operator new around its malloc */
static struct { uint16_t start, len; } fr[MAX_RANGES];   /* free ranges, sorted by start */
static int nfr;
static volatile unsigned used_pages, peak_pages, fallbacks;

static inline int lock(void) { return sceKernelCpuSuspendIntr(); }
static inline void unlock(int s) { sceKernelCpuResumeIntr(s); }

unsigned psp_bigalloc_init(unsigned kb)
{
    unsigned pages = kb * 1024u / PAGE;
    if (pages > 65535u) pages = 65535u;
    while (pages > 256u) {
        uint8_t *r = __real_malloc(pages * PAGE + PAGE + pages * (sizeof(uint16_t) + sizeof(uint32_t)));
        if (r) {
            region = (uint8_t *)(((uintptr_t)r + PAGE - 1) & ~(uintptr_t)(PAGE - 1));
            region_end = region + pages * PAGE;
            alloc_len = (uint16_t *)region_end;
            memset(alloc_len, 0, pages * sizeof(uint16_t));
            alloc_caller = (uint32_t *)(alloc_len + pages);
            memset(alloc_caller, 0, pages * sizeof(uint32_t));
            npages = pages;
            fr[0].start = 0; fr[0].len = (uint16_t)pages; nfr = 1;
            return pages * PAGE / 1024u;
        }
        pages -= pages / 8u;
    }
    return 0;
}

static void *big_alloc(size_t n, void *ra)
{
    if (!region) return NULL;
    const unsigned need = (unsigned)((n + PAGE - 1) / PAGE);
    int s = lock();
    int best = -1;
    for (int i = 0; i < nfr; i++)
        if (fr[i].len >= need && (best < 0 || fr[i].len < fr[best].len)) {
            best = i;
            if (fr[i].len == need) break;
        }
    void *p = NULL;
    if (best >= 0) {
        const unsigned start = fr[best].start;
        if (fr[best].len == need) {
            memmove(&fr[best], &fr[best + 1], (nfr - best - 1) * sizeof fr[0]);
            nfr--;
        } else {
            fr[best].start += need;
            fr[best].len -= need;
        }
        alloc_len[start] = (uint16_t)need;
        alloc_caller[start] = (uint32_t)(uintptr_t)(psp_alloc_caller ? psp_alloc_caller : ra);
        used_pages += need;
        if (used_pages > peak_pages) peak_pages = used_pages;
        p = region + start * PAGE;
    }
    unlock(s);
    return p;
}

static inline int is_big(const void *p) { return (const uint8_t *)p >= region && (const uint8_t *)p < region_end; }

static void big_free(void *p)
{
    const unsigned start = (unsigned)(((uint8_t *)p - region) / PAGE);
    int s = lock();
    const unsigned len = alloc_len[start];
    if (!len) { unlock(s); return; }          /* not a block start: ignore rather than corrupt the lists */
    alloc_len[start] = 0;
    used_pages -= len;
    int i = 0;
    while (i < nfr && fr[i].start < start) i++;
    const int merge_prev = i > 0 && fr[i - 1].start + fr[i - 1].len == start;
    const int merge_next = i < nfr && start + len == fr[i].start;
    if (merge_prev && merge_next) {
        fr[i - 1].len += len + fr[i].len;
        memmove(&fr[i], &fr[i + 1], (nfr - i - 1) * sizeof fr[0]);
        nfr--;
    } else if (merge_prev) {
        fr[i - 1].len += len;
    } else if (merge_next) {
        fr[i].start = (uint16_t)start;
        fr[i].len += len;
    } else if (nfr < MAX_RANGES) {
        memmove(&fr[i + 1], &fr[i], (nfr - i) * sizeof fr[0]);
        fr[i].start = (uint16_t)start; fr[i].len = (uint16_t)len;
        nfr++;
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
    if (is_big(p)) big_free(p);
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
    if (!is_big(p)) {
        if (n < BIG_MIN) return __real_realloc(p, n);
        void *q = big_alloc(n, __builtin_return_address(0));
        if (!q) { fallbacks++; return __real_realloc(p, n); }
        size_t old = malloc_usable_size(p);
        memcpy(q, p, old < n ? old : n);
        __real_free(p);
        return q;
    }
    const unsigned start = (unsigned)(((uint8_t *)p - region) / PAGE);
    const size_t have = (size_t)alloc_len[start] * PAGE;
    if (n <= have && n >= BIG_MIN) return p;
    if (n == 0) { big_free(p); return NULL; }
    void *q = __wrap_malloc(n);
    if (!q) return NULL;
    memcpy(q, p, have < n ? have : n);
    big_free(p);
    return q;
}

/* "caller:KB" of the 8 biggest users of the region (symbolize with psp-addr2line) */
void psp_bigalloc_top(char *out, int size)
{
    struct { uint32_t caller; unsigned pages; } t[64];
    int nt = 0;
    int s = lock();
    for (unsigned i = 0; i < npages; i++) {
        if (!alloc_len[i]) continue;
        int k = 0;
        while (k < nt && t[k].caller != alloc_caller[i]) k++;
        if (k == nt) { if (nt == 64) continue; t[nt].caller = alloc_caller[i]; t[nt].pages = 0; nt++; }
        t[k].pages += alloc_len[i];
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

void psp_bigalloc_stats(unsigned *used_kb, unsigned *size_kb, unsigned *largest_kb, unsigned *fallback_count)
{
    int s = lock();
    unsigned largest = 0;
    for (int i = 0; i < nfr; i++) if (fr[i].len > largest) largest = fr[i].len;
    unlock(s);
    *used_kb = used_pages * (PAGE / 1024u);
    *size_kb = npages * (PAGE / 1024u);
    *largest_kb = largest * (PAGE / 1024u);
    *fallback_count = fallbacks;
}

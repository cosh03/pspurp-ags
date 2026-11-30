//=============================================================================
//
// PSP sprite prefetch (see psp_prefetch.cpp)
//
//=============================================================================
#ifndef __AGS_EE_PLATFORM__PSP_PREFETCH_H
#define __AGS_EE_PLATFORM__PSP_PREFETCH_H

#ifdef __cplusplus
extern "C" {
#endif

// path = the real file holding the sprite stream, base = the stream's offset in it
void psp_prefetch_init(const char *path, long long base);
// queue a read of [off, off+len) of the sprite stream for sprite `index` (non-blocking)
void psp_prefetch_request(int index, long long off, unsigned len);
// 1 + a malloc'd buffer (caller frees) when the sprite's data was prefetched
int  psp_prefetch_take(int index, unsigned char **buf, unsigned *len);
void psp_prefetch_stats(char *out, int n);
// per-frame: queue the next frames of running view loops (ac/psp_targets.cpp)
void psp_prefetch_tick(void);

#ifdef __cplusplus
}
#endif

#endif

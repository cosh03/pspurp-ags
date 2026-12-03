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
// 1 + the sprite's prefetched data when it was read ahead; the buffer stays owned by the prefetcher (kept as a
// cache of compressed data) and is valid until the next psp_prefetch_* call on the main thread
// *decoded = the decoder's output when the frame was decoded ahead (the caller owns it), else NULL.
int  psp_prefetch_take(int index, unsigned char **buf, unsigned *len, void **decoded);
// background decoding of kept frames: fn(data, len, &bytes) returns an owned object or NULL (not decodable off
// the main thread); release(obj) frees one that was never taken. Called on the prefetch thread.
typedef void *(*psp_prefetch_decoder_fn)(const unsigned char *data, unsigned len, unsigned *bytes);
typedef void (*psp_prefetch_free_fn)(void *obj);
void psp_prefetch_set_decoder(psp_prefetch_decoder_fn fn, psp_prefetch_free_fn release);
// drop the kept data of one sprite, or of all with index < 0 (low memory)
void psp_prefetch_forget(int index);
void psp_prefetch_stats(char *out, int n);
// per-frame: queue the next frames of running view loops (ac/psp_targets.cpp)
void psp_prefetch_tick(void);

#ifdef __cplusplus
}
#endif

#endif

/* Big-block arena for the PSP build: malloc/calloc/realloc/free wrapped (-Wl,--wrap) so blocks of 48 KB or more
 * come from one region reserved at startup (4 KB pages, best fit), keeping them apart from small blocks. */
#ifndef PSP_BIGALLOC_H
#define PSP_BIGALLOC_H
#ifdef __cplusplus
extern "C" {
#endif
/* reserve the region (KB, shrunk if the heap cannot give it); returns the KB reserved */
unsigned psp_bigalloc_init(unsigned kb);
void psp_bigalloc_top(char *out, int size);
/* room arena: a second region for room backgrounds and masks (allocations made while psp_alloc_room != 0) */
unsigned psp_bigalloc_init_room_arena(unsigned kb);
void psp_bigalloc_room_stats(unsigned *used_kb, unsigned *size_kb, unsigned *largest_kb);
extern volatile int psp_alloc_room;
extern void *volatile psp_alloc_caller;
void psp_bigalloc_stats(unsigned *used_kb, unsigned *size_kb, unsigned *largest_kb, unsigned *fallback_count);
#ifdef __cplusplus
}
#endif
#endif

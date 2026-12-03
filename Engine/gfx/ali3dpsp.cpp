//=============================================================================
//
// Adventure Game Studio (AGS)
//
// PSP GE renderer, see ali3dpsp.h. The batch / draw-list logic follows the
// OpenGL renderer (ali3dogl.cpp) closely; sprites are transformed on the CPU
// with the same matrices and drawn as GU_SPRITES in 2D (through) mode, cut in
// 64-texel strips (GE texture cache friendly; also removes the 512x512 texture
// size limit, every strip binds its own texture window).
//
//=============================================================================
#include "gfx/ali3dpsp.h"

#if AGS_PLATFORM_OS_PSP

#include <algorithm>
#include <cmath>
#include <stack>
#include <malloc.h>
#include <string.h>
#include <pspkernel.h>
#include <pspgu.h>
#include <pspge.h>
#include <pspdisplay.h>
#include <SDL.h>
#include "ac/sys_events.h"
#include "debug/out.h"
#include "gfx/ali3dexception.h"
#include "gfx/gfx_def.h"
#include "gfx/gfx_util.h"
#include "platform/base/agsplatformdriver.h"
#include "platform/base/sys_main.h"
#include "util/matrix.h"
#include "glm/glm.hpp"
#include "glm/ext.hpp"
extern "C" {
#include "platform/psp/psp_prof.h"
#include "platform/psp/lastrun.h"
}
#include "platform/psp/psp_system.h"
#include "platform/psp/pspurp_flip.h"

// Necessary to update textures from 8-bit bitmaps
extern RGB palette[256];

namespace AGS
{
namespace Engine
{
namespace PSPGE
{

using namespace AGS::Common;

// ---------------------------------------------------------------------------
// GE helpers
// ---------------------------------------------------------------------------
static const int SCR_W = 480, SCR_H = 272, FB_STRIDE = 512;
static const uint32_t FB_SIZE = FB_STRIDE * SCR_H * 2;          // 16-bit frame buffer
// three screen buffers (0x000000-0x0CC000), flips latched at vblank, mailbox (pspurp_flip.c); the heap follows
static const int FB_COUNT = 3;
static const uint32_t VRAM_HEAP_START = FB_SIZE * FB_COUNT;
static const uint32_t VRAM_SIZE = 2u * 1024 * 1024;
static const uint32_t VRAM_CACHE_MAX_TILE = 256 * 1024;         // textures up to this size get a VRAM copy

// display list: uncached (written by the CPU, read by the GE)
static unsigned int __attribute__((aligned(64))) ge_list_mem[384 * 1024 / 4];
static unsigned int *ge_list() { return (unsigned int *)((uintptr_t)ge_list_mem | 0x40000000u); }
// CLUTs for 8-bit textures: entry 0 transparent / opaque
static uint32_t __attribute__((aligned(64))) clut_trans[256];
static uint32_t __attribute__((aligned(64))) clut_opaque[256];

static inline uint8_t *vram_cpu(uint32_t off) { return (uint8_t *)(0x44000000u + off); }
static inline void *vram_ge(uint32_t off) { return (void *)(0x04000000u + off); }

struct GeVertex
{
    float u, v;
    uint32_t color;
    float x, y, z;
};
static const int GE_VTYPE = GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D;
static const int GE_VTYPE_NOTEX = GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D;
struct GeVertexC
{
    uint32_t color;
    float x, y, z;
};

// logs, then throws (an uncaught exception would only say "abort")
[[noreturn]] static void ge_fail(const String &msg)
{
    lr_line("error", msg.GetCStr());
    Debug::Printf(kDbgMsg_Error, "PSPGE: %s", msg.GetCStr());
    throw Ali3DException(msg);
}

// 64-byte aligned buffers on top of malloc (newlib's memalign fragments the PSP heap badly:
// it left the heap unable to serve 256 KB with 33 MB free)
static size_t tex_ram_bytes; // texture data in RAM (memory breakdown)
static uint8_t *tex_alloc(size_t n)
{
    uint8_t *raw = (uint8_t *)malloc(n + 64);
    if (!raw) return nullptr;
    uint8_t *p = (uint8_t *)(((uintptr_t)raw + 64) & ~(uintptr_t)63);
    ((uint8_t **)p)[-1] = raw;
    ((size_t *)p)[-2] = n;
    tex_ram_bytes += n;
    return p;
}
static void tex_free(uint8_t *p)
{
    if (!p) return;
    tex_ram_bytes -= ((size_t *)p)[-2];
    free(((uint8_t **)p)[-1]);
}
extern "C" unsigned psp_tex_ram_kb(void) { return (unsigned)(tex_ram_bytes / 1024); }

static bool ge_dump; // one frame dumped into agsdebug.log (debug builds with a "debuglog" file)
static inline int bpp_of(int psm) { return psm == GU_PSM_T8 ? 1 : (psm == GU_PSM_8888 ? 4 : 2); }
static inline int pow2_at_least(int v) { int p = 1; while (p < v) p <<= 1; return p; }

// raw scissor / drawing region (end coordinates exclusive)
static void ge_scissor(int x0, int y0, int x1, int y1)
{
    if (x1 <= x0 || y1 <= y0) { x0 = y0 = 0; x1 = y1 = 1; }
    sceGuSendCommandi(212, (y0 << 10) | x0);
    sceGuSendCommandi(213, ((y1 - 1) << 10) | (x1 - 1));
}
static void ge_region(int w, int h)
{
    sceGuSendCommandi(21, 0);
    sceGuSendCommandi(22, ((h - 1) << 10) | (w - 1));
}

// ---------------------------------------------------------------------------
// VRAM heap: render targets and the texture cache share it (first fit)
// ---------------------------------------------------------------------------
struct VramBlock { uint32_t off, size; };
static std::vector<VramBlock> vram_free_list;
static std::vector<PSPTextureTile *> vram_cached; // tiles holding a VRAM cache copy (LRU by lastUse)
static uint32_t vram_frame;
static PspurpFlip ge_flip;
static uint32_t vram_stat_uploads, vram_stat_evicts;

static void vram_reset()
{
    vram_free_list.clear();
    vram_free_list.push_back({ VRAM_HEAP_START, VRAM_SIZE - VRAM_HEAP_START });
    vram_cached.clear();
}

static uint32_t vram_alloc_raw(uint32_t size)
{
    size = (size + 63) & ~63u;
    for (size_t i = 0; i < vram_free_list.size(); ++i)
    {
        if (vram_free_list[i].size >= size)
        {
            uint32_t off = vram_free_list[i].off;
            vram_free_list[i].off += size;
            vram_free_list[i].size -= size;
            if (vram_free_list[i].size == 0)
                vram_free_list.erase(vram_free_list.begin() + i);
            return off;
        }
    }
    return 0;
}

static void vram_free_raw(uint32_t off, uint32_t size)
{
    size = (size + 63) & ~63u;
    if (!off || !size) return;
    auto it = vram_free_list.begin();
    while (it != vram_free_list.end() && it->off < off) ++it;
    it = vram_free_list.insert(it, { off, size });
    // merge with next
    auto nx = it + 1;
    if (nx != vram_free_list.end() && it->off + it->size == nx->off)
    {
        it->size += nx->size;
        vram_free_list.erase(nx);
    }
    // merge with previous
    if (it != vram_free_list.begin())
    {
        auto pv = it - 1;
        if (pv->off + pv->size == it->off)
        {
            pv->size += it->size;
            vram_free_list.erase(it);
        }
    }
}

static void vram_drop_cache_copy(PSPTextureTile *tile)
{
    if (!tile->vramSize) return;
    vram_free_raw(tile->vramOff, tile->vramSize);
    tile->vramOff = 0;
    tile->vramSize = 0;
    auto it = std::find(vram_cached.begin(), vram_cached.end(), tile);
    if (it != vram_cached.end()) vram_cached.erase(it);
}

// evicts the least recently used cache copy that was not used by this frame or the previous one
// (a working set bigger than VRAM then stays partly in RAM instead of thrashing every frame);
// render targets may evict anything not used by the frame being built
static bool vram_evict_one(bool for_rt = false)
{
    PSPTextureTile *lru = nullptr;
    const uint32_t keep_from = for_rt ? vram_frame : vram_frame - 1;
    for (auto *t : vram_cached)
        if (t->lastUse < keep_from && (!lru || t->lastUse < lru->lastUse)) lru = t;
    if (!lru) return false;
    vram_drop_cache_copy(lru);
    vram_stat_evicts++;
    return true;
}

static uint32_t vram_alloc(uint32_t size, bool for_rt = false)
{
    for (;;)
    {
        uint32_t off = vram_alloc_raw(size);
        if (off) return off;
        if (!vram_evict_one(for_rt)) return 0;
    }
}

static uint32_t vram_free_total()
{
    uint32_t n = 0;
    for (auto &b : vram_free_list) n += b.size;
    return n;
}

size_t PSPTextureTile::memSize() const
{
    return (size_t)stride * dataRows() * bpp_of(psm);
}

// ---- swizzled RAM textures ---------------------------------------------------------------------------
// The GE reads textures in main RAM much faster in its swizzled layout (16-byte x 8-row blocks): linear
// full-screen layers made the GE the bottleneck on hardware (The Cabin's title: 4 x 640x400 layers, ~25 ms of
// GE time a frame, 23 fps; the LOVE port saw 60-90 -> 10 ms from the same change). CPU code keeps working on
// linear rows: a band of rows is unswizzled into a scratch buffer, edited there, and swizzled back.
int psp_ge_swizzle = 1; // [graphics] psp_swizzle in psp.cfg
static std::vector<uint32_t> swz_scratch;

static inline size_t row_bytes(const PSPTextureTile *t) { return (size_t)t->stride * bpp_of(t->psm); }

// linear rows [r0, r1) (multiples of 8, or r1 = dataRows()) from lin (row r0 first) into the swizzled data
static void swz_put(PSPTextureTile *t, const uint8_t *lin, int r0, int r1)
{
    const size_t rb = row_bytes(t), nblk = rb / 16;
    for (int by = r0; by < r1; by += 8)
    {
        uint32_t *dst = (uint32_t *)(t->data + (size_t)by * rb);
        const uint8_t *src = lin + (size_t)(by - r0) * rb;
        for (size_t c = 0; c < nblk; ++c)
            for (int r = 0; r < 8; ++r, dst += 4)
            {
                const uint32_t *q = (const uint32_t *)(src + r * rb + c * 16);
                dst[0] = q[0]; dst[1] = q[1]; dst[2] = q[2]; dst[3] = q[3];
            }
    }
}

// swizzled rows [r0, r1) (multiples of 8 / dataRows()) to linear rows in lin
static void swz_get(const PSPTextureTile *t, uint8_t *lin, int r0, int r1)
{
    const size_t rb = row_bytes(t), nblk = rb / 16;
    for (int by = r0; by < r1; by += 8)
    {
        const uint32_t *src = (const uint32_t *)(t->data + (size_t)by * rb);
        uint8_t *dst = lin + (size_t)(by - r0) * rb;
        for (size_t c = 0; c < nblk; ++c)
            for (int r = 0; r < 8; ++r, src += 4)
            {
                uint32_t *q = (uint32_t *)(dst + r * rb + c * 16);
                q[0] = src[0]; q[1] = src[1]; q[2] = src[2]; q[3] = src[3];
            }
    }
}

static uint8_t *swz_buffer(const PSPTextureTile *t, int rows)
{
    const size_t n = (row_bytes(t) * rows + 3) / 4;
    if (swz_scratch.size() < n) swz_scratch.resize(n);
    return (uint8_t *)swz_scratch.data();
}

// 1 or 2: new (non render target) textures are stored at half size when the whole game is shown at 0.5x or less
// (1280x720 on the 480x272 screen): a quarter of the memory and of the GE's texel reads, and a box-filtered image
static int tex_reduce = 1;
int psp_tex_reduce_hint = 1; // set by draw.cpp around texture creation of huge screen-door overlays

// average of 4 texels of one 16-bit GE format (5551: transparent unless 2+ of the 4 are opaque)
static inline uint16_t avg4(int psm, const uint16_t *p)
{
    if (psm == GU_PSM_5650)
    {
        unsigned r = 0, g = 0, b = 0;
        for (int i = 0; i < 4; i++) { r += p[i] & 0x1F; g += (p[i] >> 5) & 0x3F; b += p[i] >> 11; }
        return (uint16_t)(((r + 2) >> 2) | (((g + 2) >> 2) << 5) | (((b + 2) >> 2) << 11));
    }
    if (psm == GU_PSM_5551)
    {
        unsigned r = 0, g = 0, b = 0, n = 0;
        for (int i = 0; i < 4; i++)
            if (p[i] & 0x8000) { r += p[i] & 0x1F; g += (p[i] >> 5) & 0x1F; b += (p[i] >> 10) & 0x1F; n++; }
        return n >= 2 ? (uint16_t)(0x8000 | ((r + n / 2) / n) | (((g + n / 2) / n) << 5) | (((b + n / 2) / n) << 10)) : 0;
    }
    // 4444: colour weighted by alpha (transparent texels add no colour), alpha averaged
    unsigned c[3] = { 0, 0, 0 }, asum = 0;
    for (int i = 0; i < 4; i++)
    {
        const unsigned a = p[i] >> 12;
        asum += a;
        for (int k = 0; k < 3; k++) c[k] += ((p[i] >> (4 * k)) & 0xF) * a;
    }
    if (!asum) return 0;
    return (uint16_t)(((c[0] + asum / 2) / asum) | (((c[1] + asum / 2) / asum) << 4) | (((c[2] + asum / 2) / asum) << 8) |
        (((asum + 2) >> 2) << 12));
}

// four 5551 texels -> one 4444 texel: colour of the opaque ones, alpha = their share (0, 1/4 .. 4/4)
static inline uint16_t avg4_5551_to_4444(const uint16_t *p)
{
    unsigned r = 0, g = 0, b = 0, n = 0;
    for (int i = 0; i < 4; i++)
        if (p[i] & 0x8000) { r += p[i] & 0x1F; g += (p[i] >> 5) & 0x1F; b += (p[i] >> 10) & 0x1F; n++; }
    if (!n) return 0;
    static const unsigned alpha4[5] = { 0, 4, 8, 11, 15 };
    r = (r + n / 2) / n; g = (g + n / 2) / n; b = (b + n / 2) / n; // 5-bit
    return (uint16_t)((r >> 1) | ((g >> 1) << 4) | ((b >> 1) << 8) | (alpha4[n] << 12));
}

// 8888 (GE order: R in the low byte): colour weighted by alpha, alpha averaged
static inline uint32_t avg4_8888(const uint32_t *p)
{
    unsigned c[3] = { 0, 0, 0 }, asum = 0;
    for (int i = 0; i < 4; i++)
    {
        const unsigned a = p[i] >> 24;
        asum += a;
        for (int k = 0; k < 3; k++) c[k] += ((p[i] >> (8 * k)) & 0xFF) * a;
    }
    if (!asum) return 0;
    return ((c[0] + asum / 2) / asum) | (((c[1] + asum / 2) / asum) << 8) | (((c[2] + asum / 2) / asum) << 16) |
        (((asum + 2) >> 2) << 24);
}

// Transparent texels get the colour of an opaque neighbour (alpha stays 0). The GE filters colour and alpha
// separately (not premultiplied), so with linear filtering a black transparent neighbour darkened the edge of
// every cut-out: dark lines along walk-behind pillars and sprite outlines in Smooth mode.
static void bleed_rows(PSPTextureTile *t, int col0, int col1, int row0, int row1)
{
    const int W = t->dataW(), H = t->dataH();
    if (t->psm == GU_PSM_8888)
    {
        for (int y = row0; y < row1; ++y)
        {
            uint32_t *r = (uint32_t *)(t->data + (size_t)y * t->stride * 4);
            const uint32_t *up = y > 0 ? r - t->stride : nullptr, *dn = y + 1 < H ? r + t->stride : nullptr;
            for (int x = col0; x < col1; ++x)
            {
                if (r[x] >> 24) continue;
                uint32_t c = 0;
                if (x > 0 && (r[x - 1] >> 24)) c = r[x - 1];
                else if (x + 1 < W && (r[x + 1] >> 24)) c = r[x + 1];
                else if (up && (up[x] >> 24)) c = up[x];
                else if (dn && (dn[x] >> 24)) c = dn[x];
                r[x] = c & 0xFFFFFF;
            }
        }
        return;
    }
    const uint16_t amask = t->psm == GU_PSM_5551 ? 0x8000 : 0xF000;
    for (int y = row0; y < row1; ++y)
    {
        uint16_t *r = (uint16_t *)(t->data + (size_t)y * t->stride * 2);
        const uint16_t *up = y > 0 ? r - t->stride : nullptr, *dn = y + 1 < H ? r + t->stride : nullptr;
        for (int x = col0; x < col1; ++x)
        {
            if (r[x] & amask) continue;
            uint16_t c = 0;
            if (x > 0 && (r[x - 1] & amask)) c = r[x - 1];
            else if (x + 1 < W && (r[x + 1] & amask)) c = r[x + 1];
            else if (up && (up[x] & amask)) c = up[x];
            else if (dn && (dn[x] & amask)) c = dn[x];
            r[x] = c & ~amask;
        }
    }
}

static void bleed_transparent(PSPTextureTile *t, int col0, int col1, int row0, int row1)
{
    const int W = t->dataW(), H = t->dataH();
    row0 = std::max(0, row0 - 1); row1 = std::min(H, row1 + 1);
    col0 = std::max(0, col0 - 1); col1 = std::min(W, col1 + 1);
    if (!t->swz)
    {
        bleed_rows(t, col0, col1, row0, row1);
        return;
    }
    // bands of 16 rows, unswizzled with 8 rows above and below (the bleed reads the neighbouring rows)
    const int R = t->dataRows();
    uint8_t *const saved = t->data;
    for (int bs = row0 & ~7; bs < row1; bs += 16)
    {
        const int be = std::min(bs + 16, R), ls = std::max(0, bs - 8), le = std::min(R, be + 8);
        uint8_t *buf = swz_buffer(t, le - ls);
        swz_get(t, buf, ls, le);
        t->data = buf - (size_t)ls * row_bytes(t);
        bleed_rows(t, col0, col1, std::max(row0, bs), std::min(row1, be));
        t->data = saved;
        swz_put(t, buf + (size_t)(bs - ls) * row_bytes(t), bs, be);
    }
}

// one 32-bit AGS row to GE 8888; fully transparent texels become 0 (no magenta / colour fringes when filtered)
static void convert_row_8888(const uint8_t *line, uint32_t *dst, int w, bool has_alpha)
{
    const uint32_t *src = (const uint32_t *)line;
    for (int x = 0; x < w; ++x)
    {
        const uint32_t p = src[x];
        const uint32_t a = has_alpha ? (p >> 24) : (((p & 0xFFFFFF) == (MASK_COLOR_32 & 0xFFFFFF)) ? 0 : 255);
        dst[x] = a ? ((a << 24) | ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF)) : 0;
    }
}

// one bitmap row (16 or 32-bit AGS pixels) to the tile's 16-bit GE format
static void convert_row(const uint8_t *line, uint16_t *dst, int w, int depth, bool opaque, bool has_alpha)
{
    if (depth == 16)
    {
        const uint16_t *src = (const uint16_t *)line;
        if (opaque)
            for (int x = 0; x < w; ++x) { const uint16_t p = src[x]; dst[x] = (uint16_t)(((p & 0x1F) << 11) | (p & 0x7E0) | (p >> 11)); }
        else
            for (int x = 0; x < w; ++x)
            {
                const uint16_t p = src[x];
                dst[x] = (p == MASK_COLOR_16) ? 0 :
                    (uint16_t)(0x8000 | ((p & 0x1F) << 10) | (((p >> 6) & 0x1F) << 5) | (p >> 11));
            }
        return;
    }
    const uint32_t *src = (const uint32_t *)line;
    for (int x = 0; x < w; ++x)
    {
        const uint32_t p = src[x];
        const uint32_t r = (p >> 16) & 0xFF, g = (p >> 8) & 0xFF, b = p & 0xFF;
        if (opaque)
            dst[x] = (uint16_t)(((b >> 3) << 11) | ((g >> 2) << 5) | (r >> 3));
        else if (has_alpha)
            dst[x] = (p >> 28) ? (uint16_t)(((p >> 28) << 12) | ((b >> 4) << 8) | ((g >> 4) << 4) | (r >> 4)) : 0;
        else
            dst[x] = ((p & 0xFFFFFF) == (MASK_COLOR_32 & 0xFFFFFF)) ? 0 :
                (uint16_t)(0x8000 | ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3));
    }
}

PSPTexture::~PSPTexture()
{
    if (_tiles)
    {
        for (size_t i = 0; i < _numTiles; ++i)
        {
            auto &t = _tiles[i];
            if (RenderTarget && t.vramOff && !t.vramSize)
                vram_free_raw(t.vramOff, t.memSize());
            else
            {
                vram_drop_cache_copy(&t);
                tex_free(t.data);
            }
            tex_free(t.mip1);
        }
        delete[] _tiles;
    }
}

size_t PSPTexture::GetMemSize() const
{
    size_t sz = 0u;
    for (size_t i = 0; i < _numTiles; ++i)
        if (!(RenderTarget && _tiles[i].vramOff))
            sz += _tiles[i].memSize();
    return sz;
}

const GfxFilterInfo PSPGfxFilter::FilterInfo = GfxFilterInfo("StdScale", "Nearest-neighbour");
const GfxFilterInfo PSPLinearGfxFilter::FilterInfo = GfxFilterInfo("Linear", "Linear interpolation");

class PSPDisplayModeList : public IGfxModeList
{
public:
    int GetModeCount() const override { return 1; }
    bool GetMode(int index, DisplayMode &mode) const override
    {
        if (index != 0) return false;
        mode = DisplayMode(GraphicResolution(SCR_W, SCR_H, 16));
        return true;
    }
};

// ---------------------------------------------------------------------------
// Driver
// ---------------------------------------------------------------------------
PSPGraphicsDriver::PSPGraphicsDriver()
{
    _vmem_r_shift_32 = 0;
    _vmem_g_shift_32 = 8;
    _vmem_b_shift_32 = 16;
    _vmem_a_shift_32 = 24;
}

PSPGraphicsDriver::~PSPGraphicsDriver()
{
    PSPGraphicsDriver::UnInit();
}

extern PSPGraphicsDriver *psp_driver_instance;
void PSPGraphicsDriver::InitGe()
{
    psp_driver_instance = this;
    if (_geReady) return;
    vram_reset();
    _drawFbp = 0;
    _dispFbp = FB_SIZE;
    sceGuInit();
    sceGuStart(GU_DIRECT, ge_list());
    sceGuDrawBuffer(GU_PSM_5650, (void *)_drawFbp, FB_STRIDE);
    sceGuDispBuffer(SCR_W, SCR_H, (void *)_dispFbp, FB_STRIDE);
    sceGuDepthBuffer((void *)(VRAM_SIZE - 16), FB_STRIDE); // unused (no depth test)
    sceGuOffset(2048 - SCR_W / 2, 2048 - SCR_H / 2);
    sceGuViewport(2048, 2048, SCR_W, SCR_H);
    sceGuScissor(0, 0, SCR_W, SCR_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDepthMask(GU_TRUE);
    sceGuDisable(GU_CULL_FACE);
    sceGuDisable(GU_CLIP_PLANES);
    sceGuDisable(GU_LIGHTING);
    // ordered dithering into the 16-bit frame buffer: blended / filtered colours (light pools, fades,
    // shrunk images) show far less banding; exact 16-bit texture colours are unaffected
    {
        static ScePspIMatrix4 dith = { { -4, 0, -3, 1 }, { 2, -2, 3, -1 }, { -3, 1, -4, 0 }, { 3, -1, 2, -2 } };
        sceGuSetDither(&dith);
        sceGuEnable(GU_DITHER);
    }
    sceGuShadeModel(GU_FLAT);
    sceGuEnable(GU_TEXTURE_2D);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuAlphaFunc(GU_GREATER, 0, 0xff);
    sceGuEnable(GU_ALPHA_TEST);
    sceGuClearColor(0xff000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    sceGuFinish();
    sceGuSync(0, 0);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);
    {
        void *bufs[FB_COUNT];
        for (int i = 0; i < FB_COUNT; i++) bufs[i] = vram_ge(i * FB_SIZE);
        pspurp_flip_init(&ge_flip, FB_COUNT, bufs, FB_STRIDE, PSP_DISPLAY_PIXEL_FORMAT_565); // shows the cleared buffer 0
        _dispFbp = 0;
        _drawFbp = (uint32_t)(uintptr_t)pspurp_flip_vram_off(pspurp_flip_next_draw(&ge_flip));
    }
    _geReady = true;
    Debug::Printf(kDbgMsg_Info, "PSPGE: GE initialized, VRAM heap %u KB", vram_free_total() / 1024);
}

void PSPGraphicsDriver::UpdateDeviceScreen(const Size &)
{
    _mode.Width = SCR_W;
    _mode.Height = SCR_H;
}

void PSPGraphicsDriver::RenderSpritesAtScreenResolution(bool enabled)
{
    _doRenderToTexture = !enabled;
}

bool PSPGraphicsDriver::IsModeSupported(const DisplayMode &mode)
{
    if (mode.Width <= 0 || mode.Height <= 0)
    {
        SDL_SetError("Invalid resolution parameters: %d x %d", mode.Width, mode.Height);
        return false;
    }
    return true;
}

void PSPGraphicsDriver::SetGraphicsFilter(PPSPFilter filter)
{
    _filter = filter;
    OnSetFilter();
    SetupViewport();
}

PGfxFilter PSPGraphicsDriver::GetGraphicsFilter() const
{
    return _filter;
}

void PSPGraphicsDriver::SetupNativeTarget()
{
    if (_nativeSurface)
    {
        DestroyDDB(_nativeSurface);
        _nativeSurface = nullptr;
        _nativeBackbuffer = BackbufferState();
    }
    if (!IsNativeSizeValid() || !_geReady)
        return;
    const Size surf_size = _srcRect.GetSize();
    _nativeSurface = (PSPBitmap*)CreateRenderTargetDDB(surf_size.Width, surf_size.Height, 16, kTxFlags_Opaque);
    PSPTextureTile &t = _nativeSurface->GetTexture()->_tiles[0];
    if (!t.vramOff)
    {
        Debug::Printf(kDbgMsg_Warn, "PSPGE: no VRAM for the native surface, rendering at screen resolution");
        DestroyDDB(_nativeSurface);
        _nativeSurface = nullptr;
        return;
    }
    _nativeBackbuffer = BackbufferState();
    _nativeBackbuffer.Fbp = t.vramOff;
    _nativeBackbuffer.Stride = t.stride;
    _nativeBackbuffer.SurfSize = surf_size;
    _nativeBackbuffer.RendSize = surf_size;
    _nativeBackbuffer.Viewport = RectWH(0, 0, surf_size.Width, surf_size.Height);
    _nativeBackbuffer.Projection = glm::ortho(0.0f, (float)surf_size.Width, 0.0f, (float)surf_size.Height, 0.0f, 1.0f);
}

void PSPGraphicsDriver::SetupViewport()
{
    if (!IsModeSet() || !IsRenderFrameValid())
        return;
    _screenBackbuffer = BackbufferState();
    _screenBackbuffer.Screen = true;
    _screenBackbuffer.Stride = FB_STRIDE;
    _screenBackbuffer.SurfSize = Size(SCR_W, SCR_H);
    _screenBackbuffer.RendSize = _srcRect.GetSize();
    _screenBackbuffer.Viewport = _dstRect;
    _screenBackbuffer.Projection = glm::ortho(0.0f, (float)_srcRect.GetWidth(), 0.0f, (float)_srcRect.GetHeight(), 0.0f, 1.0f);
    _screenBackbuffer.Scaling = _scaling;
    _screenBackbuffer.Linear = _filter && _filter->UseLinearFiltering();
    // whole game shown at 0.5x or less: keep new textures at half size (see tex_reduce)
    tex_reduce = (_srcRect.GetWidth() >= 2 * _dstRect.GetWidth() && _srcRect.GetHeight() >= 2 * _dstRect.GetHeight()) ? 2 : 1;
}

bool PSPGraphicsDriver::SetDisplayMode(const DisplayMode &mode)
{
    ReleaseDisplayMode();
    if (_initGfxCallback != nullptr)
        _initGfxCallback(nullptr);
    // an SDL window exists for the event code; the GE draws on its own
    if (!sys_get_window())
        sys_window_create("", 0, SCR_W, SCR_H, kWnd_Fullscreen, 0);
    InitGe();
    OnInit();
    DisplayMode final_mode = mode;
    final_mode.Width = SCR_W;
    final_mode.Height = SCR_H;
    final_mode.ColorDepth = 16;
    OnModeSet(final_mode);
    CreateVirtualScreen();
    SetupNativeTarget();
    SetupViewport();
    return true;
}

void PSPGraphicsDriver::CreateVirtualScreen()
{
    if (!IsModeSet() || !IsNativeSizeValid())
        return;
    SetStageScreen(0, _srcRect.GetSize());
}

bool PSPGraphicsDriver::SetNativeResolution(const GraphicResolution &native_res)
{
    OnSetNativeRes(native_res);
    SetupNativeTarget();
    CreateVirtualScreen();
    return !_srcRect.IsEmpty();
}

bool PSPGraphicsDriver::SetRenderFrame(const Rect &dst_rect)
{
    if (!IsNativeSizeValid())
        return false;
    OnSetRenderFrame(dst_rect);
    SetupViewport();
    return !_dstRect.IsEmpty();
}

int PSPGraphicsDriver::GetDisplayDepthForNativeDepth(int /*native_color_depth*/) const
{
    return 16; // the GE frame buffer is RGB565
}

IGfxModeList *PSPGraphicsDriver::GetSupportedModeList(int, int)
{
    return new PSPDisplayModeList();
}

void PSPGraphicsDriver::ReleaseDisplayMode()
{
    if (!IsModeSet())
        return;
    _screenBackbuffer = BackbufferState();
    OnModeReleased();
    ClearDrawLists();
    ClearDrawBackups();
    DestroyFxPool();
    DestroyAllStageScreens();
}

void PSPGraphicsDriver::UnInit()
{
    OnUnInit();
    ReleaseDisplayMode();
    if (_prescaleSurface)
    {
        DestroyDDB(_prescaleSurface);
        _prescaleSurface = nullptr;
    }
    if (_nativeSurface)
    {
        DestroyDDB(_nativeSurface);
        _nativeSurface = nullptr;
        _nativeBackbuffer = BackbufferState();
    }
    if (_geReady)
    {
        sceGuDisplay(GU_FALSE);
        sceGuTerm();
        _geReady = false;
    }
    sys_window_destroy();
}

bool PSPGraphicsDriver::SetVsyncImpl(bool enabled, bool &vsync_res)
{
    _vsync = enabled;
    vsync_res = enabled;
    return true;
}

uint64_t PSPGraphicsDriver::GetAvailableTextureMemory()
{
    // textures live in main RAM (VRAM only caches copies of the ones in use): the engine's texture cache was
    // limited to 2/3 of the free VRAM (about 1 MB), so animation frames were rebuilt from sprites all the time
    return 0;
}

int PSPGraphicsDriver::GetCompatibleBitmapFormat(int color_depth)
{
    if (color_depth == 8)
        return 8;
    if (color_depth > 8 && color_depth <= 16)
        return 16;
    return 32;
}

// ---------------------------------------------------------------------------
// Textures
// ---------------------------------------------------------------------------
IDriverDependantBitmap *PSPGraphicsDriver::CreateDDB()
{
    return new PSPBitmap();
}

IDriverDependantBitmap *PSPGraphicsDriver::CreateDDB(int width, int height, int color_depth, int txflags)
{
    if (color_depth != GetCompatibleBitmapFormat(color_depth))
        ge_fail("CreateDDB: bitmap colour depth not supported");
    PSPBitmap *ddb = new PSPBitmap(width, height, color_depth, txflags);
    ddb->SetTexture(std::shared_ptr<PSPTexture>(
        reinterpret_cast<PSPTexture*>(CreateTexture(width, height, color_depth, txflags))));
    return ddb;
}

IDriverDependantBitmap *PSPGraphicsDriver::CreateDDB(std::shared_ptr<Texture> txdata, int txflags)
{
    PSPBitmap *ddb = new PSPBitmap(txdata->Res.Width, txdata->Res.Height, txdata->Res.ColorDepth, txflags);
    ddb->SetTexture(std::static_pointer_cast<PSPTexture>(txdata));
    return ddb;
}

IDriverDependantBitmap *PSPGraphicsDriver::CreateRenderTargetDDB(int width, int height, int color_depth, int txflags)
{
    txflags |= kTxFlags_RenderTarget;
    auto txdata = std::shared_ptr<PSPTexture>(
        reinterpret_cast<PSPTexture*>(CreateTexture(width, height, color_depth, txflags)));
    PSPBitmap *ddb = new PSPBitmap(width, height, color_depth, txflags);
    ddb->SetTexture(txdata);
    return ddb;
}

std::shared_ptr<Texture> PSPGraphicsDriver::GetTexture(IDriverDependantBitmap *ddb)
{
    return std::static_pointer_cast<Texture>((reinterpret_cast<PSPBitmap*>(ddb))->GetSharedTexture());
}

Texture *PSPGraphicsDriver::CreateTexture(int width, int height, int color_depth, int txflags)
{
    assert(width > 0 && height > 0);
    const bool as_render_target = (txflags & kTxFlags_RenderTarget) != 0;
    auto *txdata = new PSPTexture(GraphicResolution(width, height, color_depth), as_render_target);
    PSPTextureTile *t = new PSPTextureTile[1];
    t->x = 0; t->y = 0; t->width = width; t->height = height;
    t->allocWidth = pow2_at_least(width);
    t->allocHeight = pow2_at_least(height);
    if (as_render_target)
    {
        // render targets live in VRAM, buffer width a multiple of 64 pixels; RGB565 when opaque,
        // else 5551 (the GE writes the fragment alpha into the alpha bit)
        t->psm = (txflags & kTxFlags_Opaque) ? GU_PSM_5650 : GU_PSM_5551;
        t->stride = (width + 63) & ~63;
        uint32_t off = (width <= 1024 && height <= 1024) ? vram_alloc(t->memSize(), true) : 0;
        if (off)
        {
            t->vramOff = off;
            t->data = vram_cpu(off);
            memset(t->data, 0, t->memSize());
        }
        else
        {
            Debug::Printf(kDbgMsg_Warn, "PSPGE: no VRAM for a %dx%d render target", width, height);
            t->stride = (width + 7) & ~7;
            t->data = tex_alloc(t->memSize());
            if (t->data) memset(t->data, 0, t->memSize());
        }
    }
    else
    {
        if (color_depth == 8)
        {
            t->psm = GU_PSM_T8;
            t->stride = (width + 15) & ~15;
        }
        else
        {
            t->psm = (txflags & kTxFlags_Opaque) ? GU_PSM_5650 : (color_depth == 32 ? GU_PSM_4444 : GU_PSM_5551);
            t->reduce = (tex_reduce > 1 && width >= 2 && height >= 2) ? tex_reduce : 1;
            if (psp_tex_reduce_hint > t->reduce && color_depth == 16 && !(txflags & kTxFlags_Opaque) &&
                width >= psp_tex_reduce_hint && height >= psp_tex_reduce_hint)
                t->reduce = psp_tex_reduce_hint;
            // big 32-bit textures with alpha (lighting / vignette overlays: smooth gradients) keep 8 bits per
            // channel; 4444's 16 alpha levels band visibly there
            // (above 200K texels: full-screen overlays; animated layers below that stay 4444, half the memory)
            if (t->psm == GU_PSM_4444 && t->dataW() * t->dataH() >= 200 * 1024)
                t->psm = GU_PSM_8888;
            // half-size textures of masked (5551) images become 4444: the share of opaque texels in each
            // 2x2 block becomes alpha (antialiased edges; screen-door alpha patterns become real alpha)
            if (t->psm == GU_PSM_5551 && t->reduce > 1)
                t->psm = GU_PSM_4444;
            // quarter-size screen-door overlays: 8888, alpha smoothed over neighbouring blocks (see upload)
            if (t->psm == GU_PSM_4444 && t->reduce > 2 && color_depth == 16)
                t->psm = GU_PSM_8888;
            t->stride = (t->dataW() + 7) & ~7;
            t->swz = psp_ge_swizzle && t->reduce <= 2 && t->dataH() >= 8;
        }
        t->data = tex_alloc(t->memSize());
        if (!t->data)
            ge_fail(String::FromFormat("CreateTexture: out of memory (%dx%d)", width, height));
    }
    txdata->_tiles = t;
    txdata->_numTiles = 1;
    return txdata;
}

static void upload_linear(PSPTextureTile *tile, const Bitmap *bitmap, bool has_alpha, bool opaque, const Rect *area);

void PSPGraphicsDriver::UpdateTextureRegion(PSPTextureTile *tile, const Bitmap *bitmap, bool has_alpha, bool opaque,
    const Rect *area)
{
    struct UploadProf { unsigned t0 = psp_prof_now(); ~UploadProf() { psp_prof_add(PSP_PROF_UPLOAD, t0); } } prof;
    if (!tile->data) return;
    if (!tile->swz || bitmap->GetColorDepth() == 8)
    {
        upload_linear(tile, bitmap, has_alpha, opaque, area);
    }
    else
    {
        // swizzled: convert into linear bands of 8 data rows, then swizzle each band into place; a band only
        // partly covered by the area is unswizzled first (its other texels must survive)
        const int w = std::min(tile->width, bitmap->GetWidth()), h = std::min(tile->height, bitmap->GetHeight());
        const Rect all = RectWH(0, 0, w, h);
        const Rect a = area ? ClampToRect(all, *area) : all;
        if (a.IsEmpty() || a.Right < a.Left || a.Bottom < a.Top) return;
        const int r = tile->reduce, R = tile->dataRows();
        const int dy0 = a.Top / r, dy1 = std::min(R, a.Bottom / r + 1);
        const bool full_w = a.Left == 0 && a.Right >= w - 1;
        uint8_t *const saved = tile->data;
        for (int bs = dy0 & ~7; bs < dy1; bs += 8) // one block row: the band stays in the 16 KB data cache
        {
            const int be = std::min(bs + 8, R);
            uint8_t *buf = swz_buffer(tile, be - bs);
            if (!(full_w && bs >= dy0 && (be <= dy1 || dy1 * r >= h)))
                swz_get(tile, buf, bs, be);
            tile->data = buf - (size_t)bs * row_bytes(tile);
            const Rect sub(a.Left, std::max(a.Top, bs * r), a.Right, std::min(a.Bottom, be * r - 1));
            upload_linear(tile, bitmap, has_alpha, opaque, &sub);
            tile->data = saved;
            swz_put(tile, buf, bs, be);
        }
    }
    if ((uintptr_t)tile->data < 0x40000000u)
        sceKernelDcacheWritebackRange(tile->data, tile->memSize());
    tile->dirty = true;
    tile->mip1Dirty = true;
}

static void upload_linear(PSPTextureTile *tile, const Bitmap *bitmap, bool has_alpha, bool opaque, const Rect *area)
{
    const int w = std::min(tile->width, bitmap->GetWidth());
    const int h = std::min(tile->height, bitmap->GetHeight());
    const int depth = bitmap->GetColorDepth();
    if (!tile->data) return;
    // the part to convert (whole bitmap, or a dirty rectangle; even-aligned for half-size textures)
    int x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (area)
    {
        x0 = std::max(0, area->Left); y0 = std::max(0, area->Top);
        x1 = std::min(w, area->Right + 1); y1 = std::min(h, area->Bottom + 1);
        if (tile->reduce > 1)
        {
            const int r = tile->reduce;
            x0 -= x0 % r; y0 -= y0 % r;
            x1 = std::min(w, (x1 + r - 1) / r * r); y1 = std::min(h, (y1 + r - 1) / r * r);
        }
        if (x0 >= x1 || y0 >= y1) return;
    }
    if (depth == 8)
    {
        tile->psm = GU_PSM_T8;
        for (int y = y0; y < y1; ++y)
            memcpy(tile->data + y * tile->stride + x0, bitmap->GetScanLine(y) + x0, x1 - x0);
    }
    else if (tile->psm == GU_PSM_8888 && depth == 16 && tile->reduce > 2)
    {
        // quarter-size screen-door overlay (a 16-bit masked image whose alpha is an ordered on/off pattern):
        // each r x r block's opaque share is only one of r*r+1 levels (17 for 4x4), which bands as visible
        // rings in smooth light pools. Count opaque texels per block, then smooth the counts over the
        // neighbouring blocks (1-2-1 both ways) into 8-bit alpha; colour = average of the opaque texels.
        const int r = tile->reduce, W = tile->dataW(), H = tile->dataH();
        const int bx0 = std::max(0, x0 / r - 1), bx1 = std::min(W, (x1 + r - 1) / r + 1);
        const int by0 = std::max(0, y0 / r - 1), by1 = std::min(H, (y1 + r - 1) / r + 1);
        const int bw = bx1 - bx0, bh = by1 - by0, px0 = bx0 * r, pw = std::min(w, bx1 * r) - px0;
        static std::vector<uint16_t> rows;
        static std::vector<uint8_t> cnt;
        rows.resize((size_t)pw * r);
        cnt.resize((size_t)bw * bh);
        for (int by = by0; by < by1; ++by)
        {
            for (int k = 0; k < r; ++k)
                convert_row(bitmap->GetScanLine(std::min(r * by + k, h - 1)) + px0 * 2, rows.data() + (size_t)k * pw,
                    pw, 16, false, false);
            const bool inner = by >= y0 / r && by < (y1 + r - 1) / r;
            uint32_t *dst = (uint32_t *)(tile->data + (size_t)by * tile->stride * 4);
            for (int bx = bx0; bx < bx1; ++bx)
            {
                unsigned c0 = 0, c1 = 0, c2 = 0, n = 0;
                for (int k = 0; k < r; ++k)
                    for (int i = 0; i < r; ++i)
                    {
                        const uint16_t p = rows[(size_t)k * pw + std::min((bx - bx0) * r + i, pw - 1)];
                        if (p & 0x8000) { c0 += p & 0x1F; c1 += (p >> 5) & 0x1F; c2 += (p >> 10) & 0x1F; n++; }
                    }
                cnt[(size_t)(by - by0) * bw + (bx - bx0)] = (uint8_t)n;
                if (inner && bx >= x0 / r && bx < (x1 + r - 1) / r)
                    dst[bx] = n ? ((((c0 * 255 + n * 15) / (n * 31))) | ((((c1 * 255 + n * 15) / (n * 31))) << 8) |
                        ((((c2 * 255 + n * 15) / (n * 31))) << 16)) : 0;
            }
        }
        const int rr = r * r;
        for (int by = std::max(by0, y0 / r); by < std::min(by1, (y1 + r - 1) / r); ++by)
        {
            uint32_t *dst = (uint32_t *)(tile->data + (size_t)by * tile->stride * 4);
            const int ry = by - by0;
            const uint8_t *cu = &cnt[(size_t)std::max(0, ry - 1) * bw], *cm = &cnt[(size_t)ry * bw],
                *cd = &cnt[(size_t)std::min(bh - 1, ry + 1) * bw];
            for (int bx = std::max(bx0, x0 / r); bx < std::min(bx1, (x1 + r - 1) / r); ++bx)
            {
                const int xm = bx - bx0, xl = std::max(0, xm - 1), xr = std::min(bw - 1, xm + 1);
                const unsigned sum = cu[xl] + 2 * cu[xm] + cu[xr] + 2 * (cm[xl] + 2 * cm[xm] + cm[xr]) +
                    cd[xl] + 2 * cd[xm] + cd[xr]; // 0 .. 16 * rr
                const unsigned a = (sum * 255 + 8 * rr) / (16 * rr);
                uint32_t c = dst[bx] & 0xFFFFFF;
                if (cm[xm] == 0 && a) // empty block made partly opaque by its neighbours: borrow their colour
                {
                    if (cm[xl]) c = dst[bx0 + xl] & 0xFFFFFF;
                    else if (cm[xr]) c = dst[bx0 + xr] & 0xFFFFFF;
                    else if (cu[xm] && by > 0) c = dst[bx - (int)tile->stride] & 0xFFFFFF;
                    else if (cd[xm] && by + 1 < H) c = dst[bx + tile->stride] & 0xFFFFFF;
                }
                dst[bx] = c | (a << 24);
            }
        }
    }
    else if (tile->psm == GU_PSM_8888 && depth == 32)
    {
        const int cw = x1 - x0;
        if (tile->reduce == 1)
        {
            for (int y = y0; y < y1; ++y)
                convert_row_8888(bitmap->GetScanLine(y) + x0 * 4, (uint32_t *)(tile->data + y * tile->stride * 4) + x0, cw, has_alpha);
        }
        else
        {
            static std::vector<uint32_t> rows32;
            rows32.resize((size_t)cw * 2);
            uint32_t *ra = rows32.data(), *rb = rows32.data() + cw;
            for (int y = y0 / 2; y < (y1 + 1) / 2; ++y)
            {
                convert_row_8888(bitmap->GetScanLine(2 * y) + x0 * 4, ra, cw, has_alpha);
                convert_row_8888(bitmap->GetScanLine(std::min(2 * y + 1, h - 1)) + x0 * 4, rb, cw, has_alpha);
                uint32_t *dst = (uint32_t *)(tile->data + y * tile->stride * 4) + x0 / 2;
                for (int x = 0; x < (cw + 1) / 2; ++x)
                {
                    const int xa = 2 * x, xb = std::min(2 * x + 1, cw - 1);
                    const uint32_t p[4] = { ra[xa], ra[xb], rb[xa], rb[xb] };
                    dst[x] = avg4_8888(p);
                }
            }
        }
    }
    else
    {
        tile->psm = depth == 16 ? (opaque ? GU_PSM_5650 : GU_PSM_5551) :
            (opaque ? GU_PSM_5650 : (has_alpha ? GU_PSM_4444 : GU_PSM_5551));
        // masked images in half-size textures: converted as 5551, averaged into 4444 (see CreateTexture)
        const bool mask_to_4444 = tile->reduce > 1 && tile->psm == GU_PSM_5551;
        if (mask_to_4444)
            tile->psm = GU_PSM_4444;
        const int bpp = depth / 8;
        if (tile->reduce == 1)
        {
            for (int y = y0; y < y1; ++y)
                convert_row(bitmap->GetScanLine(y) + x0 * bpp, (uint16_t *)(tile->data + y * tile->stride * 2) + x0,
                    x1 - x0, depth, opaque, has_alpha);
        }
        else if (tile->reduce > 2)
        {
            // quarter size (huge screen-door overlays, see psp_tex_reduce_hint): average each r x r block;
            // masked texels: colour of the opaque ones, alpha = their share (17 levels for 4x4)
            const int r = tile->reduce, cw = x1 - x0, rr = r * r;
            static std::vector<uint16_t> rows;
            rows.resize((size_t)cw * r);
            const bool row_alpha = mask_to_4444 ? false : has_alpha;
            for (int y = y0 / r; y < (y1 + r - 1) / r; ++y)
            {
                for (int k = 0; k < r; ++k)
                    convert_row(bitmap->GetScanLine(std::min(r * y + k, h - 1)) + x0 * bpp, rows.data() + (size_t)k * cw,
                        cw, depth, opaque, row_alpha);
                uint16_t *dst = (uint16_t *)(tile->data + y * tile->stride * 2) + x0 / r;
                for (int x = 0; x < (cw + r - 1) / r; ++x)
                {
                    unsigned c0 = 0, c1 = 0, c2 = 0, c3 = 0, n = 0;
                    for (int k = 0; k < r; ++k)
                        for (int i = 0; i < r; ++i)
                        {
                            const uint16_t p = rows[(size_t)k * cw + std::min(r * x + i, cw - 1)];
                            if (mask_to_4444)
                            {
                                if (p & 0x8000) { c0 += p & 0x1F; c1 += (p >> 5) & 0x1F; c2 += (p >> 10) & 0x1F; n++; }
                            }
                            else if (tile->psm == GU_PSM_5650)
                            { c0 += p & 0x1F; c1 += (p >> 5) & 0x3F; c2 += p >> 11; }
                            else
                            { c0 += p & 0xF; c1 += (p >> 4) & 0xF; c2 += (p >> 8) & 0xF; c3 += p >> 12; }
                        }
                    if (mask_to_4444)
                        dst[x] = n ? (uint16_t)((((c0 + n / 2) / n) >> 1) | ((((c1 + n / 2) / n) >> 1) << 4) |
                            ((((c2 + n / 2) / n) >> 1) << 8) | (((n * 15 + rr / 2) / rr) << 12)) : 0;
                    else if (tile->psm == GU_PSM_5650)
                        dst[x] = (uint16_t)((c0 / rr) | ((c1 / rr) << 5) | ((c2 / rr) << 11));
                    else
                        dst[x] = (uint16_t)((c0 / rr) | ((c1 / rr) << 4) | ((c2 / rr) << 8) | ((c3 / rr) << 12));
                }
            }
        }
        else
        {
            // half size: convert two rows, then average each 2x2 block
            const int cw = x1 - x0;
            static std::vector<uint16_t> rows;
            rows.resize((size_t)cw * 2);
            uint16_t *ra = rows.data(), *rb = rows.data() + cw;
            for (int y = y0 / 2; y < (y1 + 1) / 2; ++y)
            {
                const bool row_alpha = mask_to_4444 ? false : has_alpha; // 5551 rows for mask_to_4444
                convert_row(bitmap->GetScanLine(2 * y) + x0 * bpp, ra, cw, depth, opaque, row_alpha);
                convert_row(bitmap->GetScanLine(std::min(2 * y + 1, h - 1)) + x0 * bpp, rb, cw, depth, opaque, row_alpha);
                uint16_t *dst = (uint16_t *)(tile->data + y * tile->stride * 2) + x0 / 2;
                for (int x = 0; x < (cw + 1) / 2; ++x)
                {
                    const int xa = 2 * x, xb = std::min(2 * x + 1, cw - 1);
                    const uint16_t p[4] = { ra[xa], ra[xb], rb[xa], rb[xb] };
                    dst[x] = mask_to_4444 ? avg4_5551_to_4444(p) : avg4(tile->psm, p);
                }
            }
        }
    }
    if (tile->psm != GU_PSM_T8 && tile->psm != GU_PSM_5650)
    {
        const int bx0 = x0 / tile->reduce, bx1 = (x1 + tile->reduce - 1) / tile->reduce;
        const int by0 = y0 / tile->reduce, by1 = (y1 + tile->reduce - 1) / tile->reduce;
        if (tile->bleedX1 <= tile->bleedX0) { tile->bleedX0 = bx0; tile->bleedX1 = bx1; tile->bleedY0 = by0; tile->bleedY1 = by1; }
        else
        {
            tile->bleedX0 = std::min(tile->bleedX0, bx0); tile->bleedX1 = std::max(tile->bleedX1, bx1);
            tile->bleedY0 = std::min(tile->bleedY0, by0); tile->bleedY1 = std::max(tile->bleedY1, by1);
        }
    }
}

// PSP: update only a rectangle of a texture from its bitmap (GUI controls that changed)
PSPGraphicsDriver *psp_driver_instance;
void psp_update_ddb_rect(IDriverDependantBitmap *ddb, const Bitmap *bitmap, const Rect &area, bool has_alpha)
{
    auto *drv = psp_driver_instance;
    PSPBitmap *target = (PSPBitmap*)ddb;
    auto *tx = target ? reinterpret_cast<PSPTexture*>(target->GetTexture()) : nullptr;
    if (!drv || !tx || bitmap->GetColorDepth() != tx->Res.ColorDepth ||
        tx->Res.Width != bitmap->GetWidth() || tx->Res.Height != bitmap->GetHeight())
        return;
    for (size_t i = 0; i < tx->_numTiles; ++i)
        drv->UpdateTextureRegion(&tx->_tiles[i], bitmap, has_alpha, target->IsOpaque(), &area);
    target->SetHasAlpha(has_alpha);
}

void PSPGraphicsDriver::UpdateDDBFromBitmap(IDriverDependantBitmap *ddb, const Bitmap *bitmap, bool has_alpha)
{
    PSPBitmap *target = (PSPBitmap*)ddb;
    UpdateTexture(target->GetTexture(), bitmap, has_alpha, target->IsOpaque());
    target->SetHasAlpha(has_alpha);
}

void PSPGraphicsDriver::UpdateTexture(Texture *txdata, const Bitmap *bitmap, bool has_alpha, bool opaque)
{
    if (bitmap->GetColorDepth() != txdata->Res.ColorDepth)
        ge_fail("UpdateDDBFromBitmap: mismatched colour depths");
    if (txdata->Res.Width != bitmap->GetWidth() || txdata->Res.Height != bitmap->GetHeight())
        ge_fail("UpdateDDBFromBitmap: mismatched bitmap size");
    auto *pspdata = reinterpret_cast<PSPTexture*>(txdata);
    for (size_t i = 0; i < pspdata->_numTiles; ++i)
        UpdateTextureRegion(&pspdata->_tiles[i], bitmap, has_alpha, opaque);
}

void PSPGraphicsDriver::DestroyDDB(IDriverDependantBitmap* ddb)
{
    // Remove deleted DDB from backups
    if (((PSPBitmap*)ddb)->IsRenderTarget())
    {
        for (auto &backup_rt : _backupBatches)
        {
            if (backup_rt.RenderTarget == ddb)
            {
                backup_rt.RenderTarget = nullptr;
                backup_rt.Skip = true;
            }
        }
    }
    for (auto &backup_spr : _backupSpriteList)
    {
        if (backup_spr.ddb == ddb)
            backup_spr.skip = true;
    }
    delete (PSPBitmap*)ddb;
}

uint32_t PSPGraphicsDriver::VramAlloc(uint32_t size, bool) { return vram_alloc(size); }
void PSPGraphicsDriver::VramFree(uint32_t off, uint32_t size) { vram_free_raw(off, size); }
void PSPGraphicsDriver::VramEvictOne() { vram_evict_one(); }

// Makes (or refreshes) the VRAM copy of a texture; the GE does the copy inside the display list.
int psp_ge_vram_cache = 1; // [graphics] psp_vram_cache in psp.cfg
bool PSPGraphicsDriver::VramCacheTile(PSPTextureTile *tile)
{
    if (!psp_ge_vram_cache)
        return false;
    const uint32_t size = tile->memSize();
    if (size > VRAM_CACHE_MAX_TILE || (size & 15) || ((tile->stride * bpp_of(tile->psm)) & 15) ||
        tile->stride * bpp_of(tile->psm) / 2 > 1024)
        return false;
    if (!tile->vramSize)
    {
        uint32_t off = vram_alloc(size);
        if (!off) return false;
        tile->vramOff = off;
        tile->vramSize = size;
        tile->dirty = true;
        vram_cached.push_back(tile);
    }
    if (tile->dirty)
    {
        // copy as 16-bit pixels (8-bit textures: half the width)
        const int bpp = bpp_of(tile->psm);
        const int row_px16 = tile->stride * bpp / 2;
        const int w16 = row_px16; // whole rows
        int rows = tile->dataRows();
        // GE transfers are limited to 512 rows/1024 wide per call
        for (int y = 0; y < rows; y += 512)
        {
            int n = std::min(512, rows - y);
            sceGuCopyImage(GU_PSM_4444, 0, 0, std::min(w16, 1024), n, row_px16,
                tile->data + y * tile->stride * bpp,
                0, 0, row_px16, vram_ge(tile->vramOff + y * tile->stride * bpp));
        }
        sceGuTexSync();
        sceGuTexFlush();
        tile->dirty = false;
        vram_stat_uploads++;
    }
    return true;
}

void PSPGraphicsDriver::UpdateClut()
{
    for (int i = 0; i < 256; ++i)
    {
        const uint32_t r = (palette[i].r << 2) | (palette[i].r >> 4);
        const uint32_t g = (palette[i].g << 2) | (palette[i].g >> 4);
        const uint32_t b = (palette[i].b << 2) | (palette[i].b >> 4);
        const uint32_t c = 0xFF000000u | (b << 16) | (g << 8) | r;
        clut_opaque[i] = c;
        clut_trans[i] = i == 0 ? 0 : c;
    }
    sceKernelDcacheWritebackRange(clut_opaque, sizeof(clut_opaque));
    sceKernelDcacheWritebackRange(clut_trans, sizeof(clut_trans));
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
void PSPGraphicsDriver::BeginList()
{
    if (_listOpen) return;
    sceGuStart(GU_DIRECT, ge_list());
    sceGuTexFlush();
    _listOpen = true;
    vram_frame = ++_frame;
}

void PSPGraphicsDriver::EndList()
{
    if (!_listOpen) return;
    sceGuFinish();
    const unsigned t0 = psp_prof_now();
    sceGuSync(0, 0);
    psp_prof_add(PSP_PROF_GESYNC, t0);
    _listOpen = false;
}

void PSPGraphicsDriver::BindSurface(uint32_t fbp, int stride, const Size &surf, bool clear, int psm)
{
    sceGuDrawBufferList(psm, (void *)fbp, stride);
    ge_region(std::min(surf.Width, 1024), std::min(surf.Height, 1024));
    ge_scissor(0, 0, surf.Width, surf.Height);
    if (clear)
    {
        GeVertexC *v = (GeVertexC *)sceGuGetMemory(2 * sizeof(GeVertexC));
        v[0].color = v[1].color = psm == GU_PSM_5650 ? 0xFF000000 : 0;
        v[0].x = 0; v[0].y = 0; v[0].z = 0;
        v[1].x = (float)surf.Width; v[1].y = (float)surf.Height; v[1].z = 0;
        sceGuDisable(GU_TEXTURE_2D);
        sceGuDisable(GU_BLEND);
        sceGuDisable(GU_ALPHA_TEST);
        sceGuDrawArray(GU_SPRITES, GE_VTYPE_NOTEX, 2, nullptr, v);
        sceGuEnable(GU_TEXTURE_2D);
        sceGuEnable(GU_BLEND);
        sceGuEnable(GU_ALPHA_TEST);
    }
}

void PSPGraphicsDriver::SetBackbufferState(BackbufferState *state, bool clear)
{
    _currentBackbuffer = state;
    const uint32_t fbp = state->Screen ? _drawFbp : state->Fbp;
    BindSurface(fbp, state->Stride, state->SurfSize, clear, state->Psm);
    _curViewport = state->Viewport;
    ge_scissor(_curViewport.Left, _curViewport.Top, _curViewport.Right + 1, _curViewport.Bottom + 1);
    sceGuTexFilter(state->Linear ? GU_LINEAR : GU_NEAREST, state->Linear ? GU_LINEAR : GU_NEAREST);
}

void PSPGraphicsDriver::SetScissor(const Rect &clip, bool render_on_texture, const Size &surface_size)
{
    Rect scissor;
    if (!clip.IsEmpty())
        scissor = render_on_texture ? clip : _currentBackbuffer->Scaling.ScaleRange(clip);
    else
        scissor = render_on_texture ? RectWH(surface_size) : _currentBackbuffer->Viewport;
    scissor = ClampToRect(RectWH(surface_size), scissor);
    ge_scissor(scissor.Left, scissor.Top, scissor.Right + 1, scissor.Bottom + 1);
}

void PSPGraphicsDriver::SetRenderTarget(const PSPSpriteBatch *batch, Size &surface_sz,
    Size &rend_sz, glm::mat4 &projection, Rect &viewport, bool clear)
{
    PSPBitmap *rt = batch ? (PSPBitmap*)batch->RenderTarget : nullptr;
    PSPTextureTile *t = rt && rt->GetTexture() ? &rt->GetTexture()->_tiles[0] : nullptr;
    if (t && t->vramOff && !t->vramSize)
    {
        surface_sz = Size(rt->GetWidth(), rt->GetHeight());
        rend_sz = surface_sz;
        projection = glm::ortho(0.0f, (float)surface_sz.Width, 0.0f, (float)surface_sz.Height, 0.0f, 1.0f);
        viewport = RectWH(0, 0, surface_sz.Width, surface_sz.Height);
        BindSurface(t->vramOff, t->stride, surface_sz, clear, t->psm);
    }
    else
    {
        surface_sz = _currentBackbuffer->SurfSize;
        rend_sz = _currentBackbuffer->RendSize;
        projection = _currentBackbuffer->Projection;
        viewport = _currentBackbuffer->Viewport;
        const uint32_t fbp = _currentBackbuffer->Screen ? _drawFbp : _currentBackbuffer->Fbp;
        BindSurface(fbp, _currentBackbuffer->Stride, surface_sz, false, _currentBackbuffer->Psm);
        ge_scissor(viewport.Left, viewport.Top, viewport.Right + 1, viewport.Bottom + 1);
        if (clear && !_currentBackbuffer->Screen) {}
    }
    _curViewport = viewport;
    sceGuTexFlush();
}

void PSPGraphicsDriver::BindTile(PSPTextureTile *tile)
{
    tile->lastUse = _frame;
    if (tile->psm == GU_PSM_T8)
        sceGuClutMode(GU_PSM_8888, 0, 0xff, 0);
}

// Half-size copy of a 16-bit texture, each texel the average of a 2x2 block (box filter); drawn with linear
// filtering instead of the full texture when a sprite is shrunk below 0.6x (not at 0.75x, the usual scale of
// half-size textures in 1280x720 games: the mip was then magnified and room objects looked blurry), so thin lines and text of
// high-resolution games keep their weight instead of losing rows (a single bilinear tap only reads 2x2 texels).
static bool build_mip1(PSPTextureTile *t)
{
    const int W = t->dataW(), H = t->dataH();
    if (t->psm == GU_PSM_T8 || t->psm == GU_PSM_8888 || W < 2 || H < 2)
        return false;
    const int w1 = (W + 1) / 2, h1 = (H + 1) / 2;
    const int stride1 = (w1 + 7) & ~7;
    if (!t->mip1)
    {
        t->mip1 = tex_alloc((size_t)stride1 * h1 * 2);
        if (!t->mip1)
            return false;
        t->mip1Stride = stride1;
    }
    // swizzled data: read through linear bands of 16 rows (rows are read in increasing order)
    int band = -1;
    uint8_t *buf = nullptr;
    auto row = [&](int y) -> const uint16_t * {
        if (!t->swz) return (const uint16_t *)(t->data + (size_t)y * t->stride * 2);
        if (y / 16 != band)
        {
            band = y / 16;
            buf = swz_buffer(t, 16);
            swz_get(t, buf, band * 16, std::min(band * 16 + 16, t->dataRows()));
        }
        return (const uint16_t *)(buf + (size_t)(y - band * 16) * t->stride * 2);
    };
    static std::vector<uint16_t> r0copy;
    r0copy.resize(W);
    for (int y = 0; y < h1; ++y)
    {
        memcpy(r0copy.data(), row(std::min(2 * y, H - 1)), W * 2);
        const uint16_t *r0 = r0copy.data();
        const uint16_t *r1 = row(std::min(2 * y + 1, H - 1));
        uint16_t *d = (uint16_t *)(t->mip1 + (size_t)y * stride1 * 2);
        for (int x = 0; x < w1; ++x)
        {
            const int xa = 2 * x, xb = std::min(2 * x + 1, W - 1);
            const uint16_t p[4] = { r0[xa], r0[xb], r1[xa], r1[xb] };
            d[x] = avg4(t->psm, p);
        }
    }
    sceKernelDcacheWritebackRange(t->mip1, (size_t)stride1 * h1 * 2);
    t->mip1Dirty = false;
    return true;
}

void PSPGraphicsDriver::RenderTexture(PSPBitmap *bmpToDraw, int draw_x, int draw_y,
    const glm::mat4 &projection, const glm::mat4 &matGlobal,
    const SpriteColorTransform &color, const Size &rend_sz)
{
    const int alpha = (color.Alpha * bmpToDraw->GetAlpha()) / 255;
    if (alpha <= 0)
        return;
    int tint_r, tint_g, tint_b, tint_sat, light_lev;
    bmpToDraw->GetTint(tint_r, tint_g, tint_b, tint_sat);
    light_lev = bmpToDraw->GetLightLevel();
    uint32_t r = 255, g = 255, b = 255;
    bool add = false;
    if (tint_sat > 0)
    {
        // GE has no luminance tint: multiply by the tint colour mixed with white
        float s = tint_sat / 255.f;
        float lum = (light_lev > 0) ? light_lev / 255.f : 1.f;
        if (lum > 1.f) lum = 1.f;
        r = (uint32_t)((255 * (1 - s) + tint_r * s) * lum);
        g = (uint32_t)((255 * (1 - s) + tint_g * s) * lum);
        b = (uint32_t)((255 * (1 - s) + tint_b * s) * lum);
    }
    else if (light_lev > 0 && light_lev < 256)
    {
        // darker: same scale as the software / OpenGL renderers
        r = g = b = (uint32_t)((light_lev * 192) / 256 + 64);
    }
    else if (light_lev > 256)
    {
        add = true; // brighter: texture + vertex colour
        r = g = b = (uint32_t)std::min(255, (light_lev - 256) / 2);
    }
    const uint32_t vcolor = ((uint32_t)alpha << 24) | (b << 16) | (g << 8) | r;

    auto *txdata = bmpToDraw->GetTexture();
    if (!txdata || !txdata->_numTiles)
        return;
    PSPTextureTile *tile = &txdata->_tiles[0];
    if (!tile->data)
        return;

    float width = bmpToDraw->GetWidthToRender();
    float height = bmpToDraw->GetHeightToRender();
    float thisX = draw_x, thisY = draw_y;
    float widthToScale = width, heightToScale = height;
    if ((bmpToDraw->GetFlip() & kFlip_Horizontal) != 0)
    {
        widthToScale = -widthToScale;
        thisX += width;
    }
    if ((bmpToDraw->GetFlip() & kFlip_Vertical) != 0)
    {
        heightToScale = -heightToScale;
        thisY += height;
    }
    thisX = (-(rend_sz.Width / 2.0f)) + thisX;
    thisY = (rend_sz.Height / 2.0f) - thisY;
    glm::mat4 transform = projection;
    transform = glmex::translate(transform, rend_sz.Width / 2.0f, rend_sz.Height / 2.0f);
    transform = transform * matGlobal;
    transform = glmex::transform2d(transform, thisX, thisY, widthToScale, heightToScale, 0.f);
    // the unit quad (0,0)-(1,-1) in NDC, then in surface pixels (top-down)
    const glm::vec4 p0 = transform * glm::vec4(0.f, 0.f, 0.f, 1.f);
    const glm::vec4 p1 = transform * glm::vec4(1.f, -1.f, 0.f, 1.f);
    const Rect &vp = _curViewport;
    const float vw = (float)vp.GetWidth(), vh = (float)vp.GetHeight();
    float sx0 = vp.Left + (p0.x + 1.f) * 0.5f * vw;
    float sx1 = vp.Left + (p1.x + 1.f) * 0.5f * vw;
    float sy0 = vp.Top + (1.f - p0.y) * 0.5f * vh;
    float sy1 = vp.Top + (1.f - p1.y) * 0.5f * vh;
    if (_rectOverride)
    {
        sx0 = _rectOverride[0]; sy0 = _rectOverride[1]; sx1 = _rectOverride[2]; sy1 = _rectOverride[3];
    }
    else if (bmpToDraw->TextScale > 1.f && !txdata->RenderTarget && _drawingToBack)
    {
        if (_nativeSurface && _currentBackbuffer == &_nativeBackbuffer)
        {
            // floating text: drawn after the native surface is on the screen, at screen resolution
            _screenText.push_back({ bmpToDraw, sx0, sy0, sx1, sy1, color });
            return;
        }
        // no native surface: already drawing on the screen, enlarge in place
        _forceFilter = text_screen_rect(bmpToDraw, sx0, sy0, sx1, sy1, _dstRect) ? 1 : 2;
    }
    // games shown shrunk (half-size textures): place sprites on whole screen pixels, like the background, so
    // filtering does not resample them a second time at a sub-pixel offset (objects looked blurrier)
    if (tex_reduce > 1 && !txdata->RenderTarget && !_forceFilter)
    {
        const float w = sx1 - sx0, h = sy1 - sy0;
        sx0 = std::floor(sx0 + 0.5f); sy0 = std::floor(sy0 + 0.5f);
        sx1 = sx0 + std::round(w); sy1 = sy0 + std::round(h);
    }
    if (ge_dump)
        Debug::Printf(kDbgMsg_Info, "GEDUMP spr %dx%d at %d,%d -> (%.1f,%.1f)-(%.1f,%.1f) psm %d a %d vp %d,%d %dx%d rt %d",
            tile->width, tile->height, draw_x, draw_y, sx0, sy0, sx1, sy1, tile->psm, alpha,
            vp.Left, vp.Top, vp.GetWidth(), vp.GetHeight(), (int)txdata->RenderTarget);

    // texture source: VRAM cache copy when possible; the half-size copy for strong downscaling (Smooth mode)
    const bool is_rt = txdata->RenderTarget && tile->vramOff && !tile->vramSize;
    const float scale_x = std::fabs((sx1 - sx0) / tile->dataW()), scale_y = std::fabs((sy1 - sy0) / tile->dataH());
    const bool smooth = (psp_screen_mode == PSP_SCREEN_SHARP || psp_screen_mode == PSP_SCREEN_STRETCH) && !is_rt;
    // drawn filtered: transparent texels uploaded since the last time get their neighbours' colour first
    if (tile->bleedX1 > tile->bleedX0 && !is_rt && tile->data &&
        ((_smoothScaling && bmpToDraw->GetUseResampler() && bmpToDraw->GetSizeToRender() != bmpToDraw->GetSize()) ||
         (smooth && (scale_x < 0.95f || scale_y < 0.95f)) || tile->reduce > 2 || _forceFilter == 2))
    {
        bleed_transparent(tile, tile->bleedX0, tile->bleedX1, tile->bleedY0, tile->bleedY1);
        tile->bleedX0 = tile->bleedX1 = 0;
        if ((uintptr_t)tile->data < 0x40000000u)
            sceKernelDcacheWritebackRange(tile->data, tile->memSize());
        tile->dirty = true;
        tile->mip1Dirty = true;
    }
    const bool use_mip = smooth && scale_x <= 0.5f && scale_y <= 0.5f &&
        ((tile->mip1 && !tile->mip1Dirty) || build_mip1(tile));
    const uint8_t *base;
    if (use_mip)
        base = tile->mip1;
    else if (is_rt)
        base = (const uint8_t *)vram_ge(tile->vramOff);
    else if (VramCacheTile(tile))
        base = (const uint8_t *)vram_ge(tile->vramOff);
    else
        base = tile->data;
    BindTile(tile);
    const int bpp = bpp_of(tile->psm);

    if (tile->psm == GU_PSM_T8)
        sceGuClutLoad(32, bmpToDraw->IsOpaque() ? clut_opaque : clut_trans);
    const bool swz = tile->swz && !use_mip && !is_rt;
    sceGuTexMode(tile->psm, 0, 0, swz ? 1 : 0);
    if (add)
        sceGuTexFunc(GU_TFX_ADD, GU_TCC_RGBA);
    else
        sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    bool linear = (_smoothScaling && bmpToDraw->GetUseResampler() &&
        bmpToDraw->GetSizeToRender() != bmpToDraw->GetSize()) || (_currentBackbuffer && _currentBackbuffer->Linear && is_rt) ||
        use_mip || (smooth && (scale_x < 0.95f || scale_y < 0.95f)) || tile->reduce > 2; // quarter-size overlays: always smooth
    if (_forceFilter)
        linear = _forceFilter == 2;
    if (linear)
        sceGuTexFilter(GU_LINEAR, GU_LINEAR);

    const int tw = use_mip ? (tile->dataW() + 1) / 2 : tile->dataW(), th = use_mip ? (tile->dataH() + 1) / 2 : tile->dataH();
    const int tstride = use_mip ? tile->mip1Stride : tile->stride;
    const float dxdu = (sx1 - sx0) / tw, dydv = (sy1 - sy0) / th;
    const int STRIP = 64;
    for (int v0 = 0; v0 < th; v0 += 512)
    {
        const int rows = std::min(512, th - v0);
        const int tex_h = std::min(512, pow2_at_least(rows + (linear ? 1 : 0)));
        const float ya = sy0 + v0 * dydv, yb = sy0 + (v0 + rows) * dydv;
        for (int u0 = 0; u0 < tw; u0 += STRIP)
        {
            const int cols = std::min(STRIP, tw - u0);
            // linear filtering: the texture window starts 16 bytes before the strip (texel addresses must be
            // 16-byte aligned), so the strip's first texels blend with the real previous ones instead of a
            // clamped edge; declared 128 wide, the last ones blend with the next strip's. Without the left
            // margin every strip seam showed as a thin line once quarter-size overlays were magnified (aeaf28c).
            const int lead = (linear && u0 > 0) ? 16 / bpp : 0;
            // swizzled: a 16-byte column step is one 128-byte block (u0 and lead are whole blocks)
            const uint8_t *tbp = base + (size_t)v0 * tstride * bpp + (size_t)(u0 - lead) * bpp * (swz ? 8 : 1);
            sceGuTexImage(0, linear ? 128 : 64, tex_h, tstride, tbp);
            const float xa = sx0 + u0 * dxdu, xb = sx0 + (u0 + cols) * dxdu;
            GeVertex *v = (GeVertex *)sceGuGetMemory(2 * sizeof(GeVertex));
            // linear: at the image's own right / bottom edge stop half a texel short, so filtering never reads
            // the stride padding or the row below the data
            const float ins_u = (linear && u0 + cols >= tw) ? 0.5f : 0.f, ins_v = (linear && v0 + rows >= th) ? 0.5f : 0.f;
            float ua = (float)lead, ub = (float)(lead + cols) - ins_u, va = 0.f, vb = (float)rows - ins_v;
            float x0 = xa, x1 = xb, y0 = ya, y1 = yb;
            if (x1 < x0) { std::swap(x0, x1); std::swap(ua, ub); }
            if (y1 < y0) { std::swap(y0, y1); std::swap(va, vb); }
            v[0].u = ua; v[0].v = va; v[0].color = vcolor; v[0].x = x0; v[0].y = y0; v[0].z = 0;
            v[1].u = ub; v[1].v = vb; v[1].color = vcolor; v[1].x = x1; v[1].y = y1; v[1].z = 0;
            sceGuDrawArray(GU_SPRITES, GE_VTYPE, 2, nullptr, v);
        }
    }
    if (linear && !(_currentBackbuffer && _currentBackbuffer->Linear))
        sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    else if (!linear && _currentBackbuffer && _currentBackbuffer->Linear)
        sceGuTexFilter(GU_LINEAR, GU_LINEAR);
    if (!_rectOverride)
        _forceFilter = 0;
}

// ---- floating text at screen resolution (see psp_set_text_scale) ----

void psp_set_text_scale(IDriverDependantBitmap *ddb, float factor, float ax, float ay)
{
    if (!ddb) return;
    auto *b = static_cast<PSPBitmap*>(ddb);
    b->TextScale = factor > 1.f ? factor : 0.f;
    b->TextAncX = ax; b->TextAncY = ay;
}

float psp_screen_scale_y()
{
    auto *drv = psp_driver_instance;
    return drv ? drv->ScreenScaleY() : 0.f;
}

// The screen rect (x0..y1, screen pixels, the image's normal place) becomes the enlarged one: the image at
// TextScale x the game's vertical screen scale, same factor across (no stretch-mode distortion), around its
// anchor, kept inside 'bounds'. Returns true when that lands on whole screen pixels (1:1, 2:1: nearest = crisp).
bool PSPGraphicsDriver::text_screen_rect(const PSPBitmap *bmp, float &x0, float &y0, float &x1, float &y1,
    const Rect &bounds) const
{
    const float ky = ScreenScaleY();
    float t = bmp->TextScale * (ky > 0.f ? ky : 1.f);
    const float tr = std::round(t);
    const bool whole = tr >= 1.f && std::fabs(t - tr) < 0.1f;
    if (whole) t = tr;
    const float nw = bmp->GetWidthToRender() * t, nh = bmp->GetHeightToRender() * t;
    const float ax = x0 + bmp->TextAncX * (x1 - x0), ay = y0 + bmp->TextAncY * (y1 - y0);
    float nx = ax - bmp->TextAncX * nw, ny = ay - bmp->TextAncY * nh;
    if (whole) { nx = std::floor(nx + 0.5f); ny = std::floor(ny + 0.5f); }
    const float L = (float)bounds.Left, T = (float)bounds.Top, R = (float)bounds.Right + 1, B = (float)bounds.Bottom + 1;
    if (nw <= R - L) nx = std::min(std::max(nx, L), R - nw);
    if (nh <= B - T) ny = std::min(std::max(ny, T), B - nh);
    x0 = nx; y0 = ny; x1 = nx + nw; y1 = ny + nh;
    return whole;
}

void PSPGraphicsDriver::DrawScreenText()
{
    if (_screenText.empty())
        return;
    const float kx = (float)_dstRect.GetWidth() / _srcRect.GetWidth(), ky = (float)_dstRect.GetHeight() / _srcRect.GetHeight();
    _presentBackbuffer = _screenBackbuffer;
    _presentBackbuffer.Viewport = RectWH(0, 0, SCR_W, SCR_H);
    _presentBackbuffer.Linear = false;
    SetBackbufferState(&_presentBackbuffer, false);
    sceGuTexFilter(GU_NEAREST, GU_NEAREST);
    for (const auto &e : _screenText)
    {
        // native surface pixels -> screen pixels (where the scaled blit put them), then enlarged
        float r[4] = { _dstRect.Left + e.x0 * kx, _dstRect.Top + e.y0 * ky, _dstRect.Left + e.x1 * kx, _dstRect.Top + e.y1 * ky };
        _forceFilter = text_screen_rect(e.bmp, r[0], r[1], r[2], r[3], _dstRect) ? 1 : 2;
        _rectOverride = r;
        RenderTexture(e.bmp, 0, 0, _presentBackbuffer.Projection, glmex::identity(), e.color, Size(SCR_W, SCR_H));
        _rectOverride = nullptr;
    }
    _forceFilter = 0;
    _screenText.clear();
}

void PSPGraphicsDriver::Render()
{
    Render(0, 0, kFlip_None);
}

void PSPGraphicsDriver::Render(int /*xoff*/, int /*yoff*/, GraphicFlip /*flip*/)
{
    RenderAndPresent(true);
}

void PSPGraphicsDriver::RenderToBackBuffer()
{
    RenderImpl(true);
}

void PSPGraphicsDriver::Render(IDriverDependantBitmap *target)
{
    PSPBitmap *bitmap = (PSPBitmap*)target;
    PSPTextureTile *t = bitmap->GetTexture() ? &bitmap->GetTexture()->_tiles[0] : nullptr;
    if (!t || !t->vramOff || t->vramSize)
        return; // not a VRAM render target
    BackbufferState backbuffer;
    backbuffer.Fbp = t->vramOff;
    backbuffer.Stride = t->stride;
    backbuffer.Psm = t->psm;
    backbuffer.SurfSize = bitmap->GetSize();
    backbuffer.RendSize = bitmap->GetSize();
    backbuffer.Viewport = RectWH(0, 0, bitmap->GetWidth(), bitmap->GetHeight());
    backbuffer.Projection = glm::ortho(0.0f, (float)bitmap->GetWidth(), 0.0f, (float)bitmap->GetHeight(), 0.0f, 1.0f);
    BeginList();
    UpdateClut();
    RenderToSurface(&backbuffer, true);
    EndList();
}

void PSPGraphicsDriver::RenderAndPresent(bool clearDrawListAfterwards)
{
    RenderImpl(clearDrawListAfterwards);
    // present: the frame just drawn is latched for the next vblank (SETBUF_NEXTFRAME, no tearing); a newer
    // frame presented before that vblank replaces it. The next frame draws into the third buffer, which is
    // neither shown nor latched: no vblank wait anywhere (two buffers made RenderImpl wait for that vblank,
    // a 45 fps game dropped toward 30).
    pspurp_flip_present(&ge_flip, vram_ge(_drawFbp));
    _dispFbp = _drawFbp; // the last presented frame (GetCopyOfScreen)
    _drawFbp = (uint32_t)(uintptr_t)pspurp_flip_vram_off(pspurp_flip_next_draw(&ge_flip));
}

// --- screen modes -------------------------------------------------------------------
// Nearest (default): fill with nearest (the original look). Sharp: the native frame is copied ceil(scale) times bigger with nearest, then that copy is drawn to the
// screen rect with linear filtering (even pixels, soft only at pixel edges). Pixel-perfect: the engine uses
// an integer render frame (kFrame_Round), drawn with nearest. Nearest: fill with nearest (the old look).
int psp_screen_mode = PSP_SCREEN_NEAREST; // owner: nearest fill looks best for pixel art
static char overlay_text[64];
static unsigned overlay_until;
static bool overlay_on, overlay_dirty;
static uint16_t __attribute__((aligned(64))) overlay_tex[512 * 16];
static int overlay_w;
extern "C" unsigned char msx[];   // pspdebug's 8x8 font

void psp_screen_overlay(const char *text)
{
    snprintf(overlay_text, sizeof overlay_text, "%s", text);
    overlay_until = sceKernelGetSystemTimeLow() + 2000000u;
    overlay_on = true;
    overlay_dirty = true;
}

bool PSPGraphicsDriver::EnsurePrescale(int w, int h)
{
    if (_prescaleSurface && _prescaleSurface->GetWidth() == w && _prescaleSurface->GetHeight() == h)
        return true;
    if (_prescaleSurface)
    {
        DestroyDDB(_prescaleSurface);
        _prescaleSurface = nullptr;
    }
    if (w > 1024 || h > 1024)
        return false;
    _prescaleSurface = (PSPBitmap*)CreateRenderTargetDDB(w, h, 16, kTxFlags_Opaque);
    PSPTextureTile &t = _prescaleSurface->GetTexture()->_tiles[0];
    if (!t.vramOff)
    {
        // no VRAM: never a RAM render target here (the GE draws to VRAM only); plain linear instead
        DestroyDDB(_prescaleSurface);
        _prescaleSurface = nullptr;
        return false;
    }
    _prescaleBackbuffer = BackbufferState();
    _prescaleBackbuffer.Fbp = t.vramOff;
    _prescaleBackbuffer.Stride = t.stride;
    _prescaleBackbuffer.SurfSize = Size(w, h);
    _prescaleBackbuffer.RendSize = _srcRect.GetSize();
    _prescaleBackbuffer.Viewport = RectWH(0, 0, w, h);
    _prescaleBackbuffer.Projection = glm::ortho(0.0f, (float)_srcRect.GetWidth(), 0.0f, (float)_srcRect.GetHeight(), 0.0f, 1.0f);
    return true;
}

void PSPGraphicsDriver::PresentNative()
{
    const int sw = _srcRect.GetWidth(), sh = _srcRect.GetHeight();
    const int dw = _dstRect.GetWidth(), dh = _dstRect.GetHeight();
    const bool sharp = psp_screen_mode == PSP_SCREEN_SHARP || psp_screen_mode == PSP_SCREEN_STRETCH;
    const int k = sharp ? std::max((dw + sw - 1) / sw, (dh + sh - 1) / sh) : 1;
    const bool exact = (dw % sw) == 0 && (dh % sh) == 0 && dw / sw == dh / sh;
    _presentBackbuffer = _screenBackbuffer;
    if (sharp && k >= 2 && !exact && EnsurePrescale(sw * k, sh * k))
    {
        _prescaleBackbuffer.Linear = false;
        SetBackbufferState(&_prescaleBackbuffer, false);
        RenderTexture(_nativeSurface, 0, 0, _prescaleBackbuffer.Projection, glmex::identity(),
            SpriteColorTransform(), _srcRect.GetSize());
        const Size pre(sw * k, sh * k);
        _presentBackbuffer.Projection = glm::ortho(0.0f, (float)pre.Width, 0.0f, (float)pre.Height, 0.0f, 1.0f);
        _presentBackbuffer.RendSize = pre;
        _presentBackbuffer.Linear = true;
        SetBackbufferState(&_presentBackbuffer, true);
        RenderTexture(_prescaleSurface, 0, 0, _presentBackbuffer.Projection, glmex::identity(),
            SpriteColorTransform(), pre);
        return;
    }
    if (!sharp && _prescaleSurface)
    {
        DestroyDDB(_prescaleSurface); // give its VRAM back to the texture cache
        _prescaleSurface = nullptr;
    }
    // Smooth downscale to 0.5x or less: first a 2:1 pass on the GE (linear sampling exactly between 2x2 texels =
    // box filter) into a half-size VRAM target, then linear to the screen; a single bilinear pass only reads 2x2
    // texels per screen pixel and drops thin lines there. Above 0.5x a single bilinear pass covers every source
    // pixel; the half-size pass (used up to 0.75x before) threw detail away and then enlarged it again (blur).
    if (sharp && (dw * 2 <= sw) && (dh * 2 <= sh) && EnsurePrescale(sw / 2, sh / 2))
    {
        const Size half(sw / 2, sh / 2);
        _prescaleBackbuffer.Linear = true;
        SetBackbufferState(&_prescaleBackbuffer, false);
        RenderTexture(_nativeSurface, 0, 0, _prescaleBackbuffer.Projection, glmex::identity(),
            SpriteColorTransform(), _srcRect.GetSize());
        _presentBackbuffer.Projection = glm::ortho(0.0f, (float)half.Width, 0.0f, (float)half.Height, 0.0f, 1.0f);
        _presentBackbuffer.RendSize = half;
        _presentBackbuffer.Linear = true;
        SetBackbufferState(&_presentBackbuffer, true);
        RenderTexture(_prescaleSurface, 0, 0, _presentBackbuffer.Projection, glmex::identity(),
            SpriteColorTransform(), half);
        return;
    }
    // sharp with an exact integer scale or a mild downscale, or no VRAM: linear (exact: nearest is the same)
    _presentBackbuffer.Linear = sharp && !exact;
    SetBackbufferState(&_presentBackbuffer, true);
    RenderTexture(_nativeSurface, 0, 0, _presentBackbuffer.Projection, glmex::identity(),
        SpriteColorTransform(), _srcRect.GetSize());
}

void PSPGraphicsDriver::DrawOverlay()
{
    if (!overlay_on)
        return;
    if ((int)(overlay_until - sceKernelGetSystemTimeLow()) <= 0)
    {
        overlay_on = false;
        return;
    }
    if (overlay_dirty)
    {
        // white 8x8 text on a black box (5551, opaque), 4 px margin
        const int len = (int)strlen(overlay_text);
        overlay_w = std::min(512, len * 8 + 8);
        for (int i = 0; i < 512 * 16; i++) overlay_tex[i] = 0x8000;
        for (int c = 0; c < len && 4 + c * 8 + 8 <= 512; c++)
        {
            const unsigned char *g = &msx[(unsigned char)overlay_text[c] * 8];
            for (int y = 0; y < 8; y++)
                for (int x = 0; x < 8; x++)
                    if (g[y] & (0x80 >> x))
                        overlay_tex[(4 + y) * 512 + 4 + c * 8 + x] = 0xFFFF;
        }
        sceKernelDcacheWritebackRange(overlay_tex, sizeof overlay_tex);
        overlay_dirty = false;
    }
    // full-screen state, nearest, above everything
    _presentBackbuffer = _screenBackbuffer;
    _presentBackbuffer.Viewport = RectWH(0, 0, SCR_W, SCR_H);
    _presentBackbuffer.Linear = false;
    SetBackbufferState(&_presentBackbuffer, false);
    sceGuTexFlush();
    sceGuTexMode(GU_PSM_5551, 0, 0, 0);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    sceGuTexImage(0, 512, 16, 512, overlay_tex);
    GeVertex *v = (GeVertex *)sceGuGetMemory(2 * sizeof(GeVertex));
    const float x0 = 6.f, y0 = 6.f;
    v[0].u = 0; v[0].v = 0; v[0].color = 0xffffffff; v[0].x = x0; v[0].y = y0; v[0].z = 0;
    v[1].u = (float)overlay_w; v[1].v = 16; v[1].color = 0xffffffff; v[1].x = x0 + overlay_w; v[1].y = y0 + 16; v[1].z = 0;
    sceGuDrawArray(GU_SPRITES, GE_VTYPE, 2, nullptr, v);
}

void PSPGraphicsDriver::RenderImpl(bool clearDrawListAfterwards)
{
    // _drawFbp is neither on screen nor latched (picked at the last present): no vblank wait here
    const unsigned prof_t0 = psp_prof_now();
    unsigned prof_wait = 0, prof_sync0 = psp_prof_us[PSP_PROF_GESYNC];
    ge_dump = psp_log_enabled() && (_frame == 1500 || _frame == 3000);
    if (ge_dump)
        Debug::Printf(kDbgMsg_Info, "GEDUMP frame %u native %d src %dx%d dst %d,%d %dx%d list %u", _frame,
            (int)(_doRenderToTexture && _nativeSurface), _srcRect.GetWidth(), _srcRect.GetHeight(),
            _dstRect.Left, _dstRect.Top, _dstRect.GetWidth(), _dstRect.GetHeight(), (unsigned)_spriteList.size());
    _screenText.clear();
    BeginList();
    UpdateClut();
    const bool to_native = _doRenderToTexture && _nativeSurface;
    RenderToSurface(to_native ? &_nativeBackbuffer : &_screenBackbuffer, clearDrawListAfterwards);
    if (to_native)
        PresentNative(); // draw the native surface on the screen
    DrawScreenText();
    DrawOverlay();
    EndList();
    ge_dump = false;
    {
        const unsigned total = psp_prof_now() - prof_t0, sync = psp_prof_us[PSP_PROF_GESYNC] - prof_sync0;
        if (total > prof_wait + sync) psp_prof_us[PSP_PROF_GE] += total - prof_wait - sync;
    }
    if (lr_tenths() > 0)
    {
        static unsigned last_log;
        unsigned t = lr_tenths();
        if (t / 100 != last_log)
        {
            last_log = t / 100;
            Debug::Printf(kDbgMsg_Info, "PSPGE: vram free %u KB, cached %u, uploads %u, evicts %u",
                vram_free_total() / 1024, (unsigned)vram_cached.size(), vram_stat_uploads, vram_stat_evicts);
        }
    }
}

void PSPGraphicsDriver::RenderToSurface(BackbufferState *state, bool clearDrawListAfterwards)
{
    SetBackbufferState(state, true);
    _stageMatrixes.Projection = _currentBackbuffer->Projection;
    RenderSpriteBatches();
    if (clearDrawListAfterwards)
    {
        BackupDrawLists();
        ClearDrawLists();
    }
    ResetFxPool();
}

void PSPGraphicsDriver::RenderSpriteBatches()
{
    assert(_currentBackbuffer);
    while (_actSpriteBatch != UINT32_MAX)
        EndSpriteBatch();
    if (_spriteBatchDesc.size() == 0)
        return;

    // Same nested render-target walk as the OpenGL renderer
    std::stack<unsigned> rt_parents;
    const PSPBitmap *back_buffer = nullptr;
    const PSPBitmap *cur_rt = back_buffer;
    Size surface_sz = _currentBackbuffer->SurfSize;
    Size rend_sz = _currentBackbuffer->RendSize;
    glm::mat4 use_projection = _currentBackbuffer->Projection;
    Rect viewport = _currentBackbuffer->Viewport;
    const size_t last_batch_to_rend = _spriteBatchDesc.size() - 1;
    for (size_t cur_bat = 0u, last_bat = 0u, cur_spr = 0u; last_bat <= last_batch_to_rend;)
    {
        const auto &batch = _spriteBatches[cur_bat];
        const bool new_batch = cur_bat == last_bat;
        if (new_batch)
        {
            if (rt_parents.empty() || batch.RenderTarget)
                rt_parents.push(cur_bat);
            else
                rt_parents.push(rt_parents.top());
        }
        if (_spriteBatchRange[cur_bat].first < _spriteBatchRange[cur_bat].second)
        {
            const auto &rt_parent = _spriteBatches[rt_parents.top()];
            const PSPBitmap *want_rt = (const PSPBitmap*)rt_parent.RenderTarget;
            if (want_rt != cur_rt)
            {
                cur_rt = want_rt;
                SetRenderTarget(&rt_parent, surface_sz, rend_sz, use_projection, viewport, new_batch);
            }
        }
        if (ge_dump)
            Debug::Printf(kDbgMsg_Info, "GEDUMP batch %u parent %d vp %d,%d %dx%d rt %p sprites %u..%u",
                (unsigned)cur_bat, (int)_spriteBatchDesc[cur_bat].Parent, batch.Viewport.Left, batch.Viewport.Top,
                batch.Viewport.GetWidth(), batch.Viewport.GetHeight(), batch.RenderTarget,
                (unsigned)_spriteBatchRange[cur_bat].first, (unsigned)_spriteBatchRange[cur_bat].second);
        if ((cur_spr < _spriteList.size()) && (cur_bat == _spriteList[cur_spr].node))
        {
            SetScissor(batch.Viewport, (cur_rt != back_buffer), surface_sz);
            _stageMatrixes.World = batch.Matrix;
            _rendSpriteBatch = batch.ID;
            _drawingToBack = (cur_rt == back_buffer);
            cur_spr = RenderSpriteBatch(batch, cur_spr, use_projection, rend_sz);
        }
        const uint32_t was_bat = cur_bat;
        while ((cur_bat != UINT32_MAX) && (cur_spr >= _spriteBatchRange[cur_bat].second) &&
            ((last_bat == last_batch_to_rend) || (_spriteBatchDesc[last_bat + 1].Parent != cur_bat)))
        {
            rt_parents.pop();
            cur_bat = _spriteBatchDesc[cur_bat].Parent;
        }
        if ((was_bat == cur_bat) || (cur_bat == UINT32_MAX))
        {
            cur_bat = ++last_bat;
        }
    }
    SetRenderTarget(nullptr, surface_sz, rend_sz, use_projection, viewport, false);
    _rendSpriteBatch = UINT32_MAX;
    _stageMatrixes.World = _spriteBatches[0].Matrix;
}

size_t PSPGraphicsDriver::RenderSpriteBatch(const PSPSpriteBatch &batch, size_t from,
    const glm::mat4 &projection, const Size &surface_size)
{
    if (batch.Skip)
    {
        for (; (from < _spriteList.size()) && (_spriteList[from].node == batch.ID); ++from);
        return from;
    }
    for (; (from < _spriteList.size()) && (_spriteList[from].node == batch.ID); ++from)
    {
        const auto &e = _spriteList[from];
        if (e.skip)
            continue;
        switch (reinterpret_cast<uintptr_t>(e.ddb))
        {
        case DRAWENTRY_STAGECALLBACK:
        {
            int sx, sy;
            if (auto *ddb = DoSpriteEvtCallback(e.x, 0, sx, sy))
                RenderTexture((PSPBitmap*)ddb, sx, sy, projection, batch.Matrix, batch.Color, surface_size);
            break;
        }
        default:
            RenderTexture(e.ddb, e.x, e.y, projection, batch.Matrix, batch.Color, surface_size);
            break;
        }
    }
    return from;
}

void PSPGraphicsDriver::InitSpriteBatch(size_t index, const SpriteBatchDesc &desc)
{
    // Identical to the OpenGL renderer
    float flip_sx = 1.f, flip_sy = 1.f;
    switch (desc.Flip)
    {
    case kFlip_Vertical: flip_sx = -flip_sx; break;
    case kFlip_Horizontal: flip_sy = -flip_sy; break;
    case kFlip_Both: flip_sx = -flip_sx; flip_sy = -flip_sy; break;
    default: break;
    }
    glm::mat4 mflip = glmex::scale(flip_sx, flip_sy);
    glm::mat4 model = mflip;
    float scaled_offx = _srcRect.GetWidth() * ((1.f - desc.Transform.ScaleX) * 0.5f);
    float scaled_offy = _srcRect.GetHeight() * ((1.f - desc.Transform.ScaleY) * 0.5f);
    model = glmex::translate(model, -scaled_offx, -(-scaled_offy));
    glm::mat4 msrt = glmex::make_transform2d((float)desc.Transform.X, (float)-desc.Transform.Y,
        desc.Transform.ScaleX, desc.Transform.ScaleY, 0.f);
    model = model * msrt;
    glm::mat4 mat_viewport = glmex::make_transform2d(
        (float)desc.Transform.X, (float)desc.Transform.Y,
        desc.Transform.ScaleX, desc.Transform.ScaleY, 0.f);
    glm::mat4 vp_flip_off = glmex::translate(
        _srcRect.GetWidth() * ((1.f - flip_sx) * 0.5f),
        _srcRect.GetHeight() * ((1.f - flip_sy) * 0.5f));
    mat_viewport = mflip * mat_viewport;
    mat_viewport = vp_flip_off * mat_viewport;
    Rect viewport = desc.Viewport;
    if ((desc.Parent != UINT32_MAX) && !desc.RenderTarget)
    {
        const auto &parent = _spriteBatches[desc.Parent];
        model = parent.Matrix * model;
        mat_viewport = parent.ViewportMat * mat_viewport;
        if (!viewport.IsEmpty())
        {
            viewport = glmex::full_transform(viewport, parent.ViewportMat);
            viewport = ClampToRect(parent.Viewport, viewport);
        }
        else
        {
            viewport = parent.Viewport;
        }
    }
    else if (viewport.IsEmpty())
    {
        viewport = desc.RenderTarget ?
            RectWH(0, 0, desc.RenderTarget->GetWidth(), desc.RenderTarget->GetHeight()) :
            _srcRect;
    }
    if (_spriteBatches.size() <= index)
        _spriteBatches.resize(index + 1);
    _spriteBatches[index] = PSPSpriteBatch(index, (PSPBitmap*)desc.RenderTarget,
        viewport, model, mat_viewport, desc.Transform.Color);
    SetStageScreen(index, viewport.GetSize());
}

void PSPGraphicsDriver::ResetAllBatches()
{
    _spriteBatches.clear();
    _spriteList.clear();
}

void PSPGraphicsDriver::ClearDrawBackups()
{
    _backupBatchDescs.clear();
    _backupBatchRange.clear();
    _backupBatches.clear();
    _backupSpriteList.clear();
}

void PSPGraphicsDriver::BackupDrawLists()
{
    _backupBatchDescs = _spriteBatchDesc;
    _backupBatchRange = _spriteBatchRange;
    _backupBatches = _spriteBatches;
    _backupSpriteList = _spriteList;
}

void PSPGraphicsDriver::RestoreDrawLists()
{
    _spriteBatchDesc = _backupBatchDescs;
    _spriteBatchRange = _backupBatchRange;
    _spriteBatches = _backupBatches;
    _spriteList = _backupSpriteList;
    _actSpriteBatch = UINT32_MAX;
}

void PSPGraphicsDriver::FilterSpriteBatches(uint32_t skip_filter)
{
    if (skip_filter == 0)
        return;
    for (size_t i = 0; i < _spriteBatchDesc.size(); ++i)
    {
        if (_spriteBatchDesc[i].FilterFlags & skip_filter)
        {
            const auto range = _spriteBatchRange[i];
            for (size_t spr = range.first; spr < range.second; ++spr)
                _spriteList[spr].skip = true;
        }
    }
}

void PSPGraphicsDriver::RedrawLastFrame(uint32_t skip_filter)
{
    RestoreDrawLists();
    FilterSpriteBatches(skip_filter);
}

void PSPGraphicsDriver::DrawSprite(int x, int y, IDriverDependantBitmap* ddb)
{
    assert(_actSpriteBatch != UINT32_MAX);
    if (ddb && ddb->IsValid())
        _spriteList.push_back(PSPDrawListEntry((PSPBitmap*)ddb, _actSpriteBatch, x, y));
}

void PSPGraphicsDriver::AddRenderEvent(int evt, int param)
{
    assert(_actSpriteBatch != UINT32_MAX);
    _spriteList.push_back(PSPDrawListEntry(nullptr, _actSpriteBatch, evt, param));
}

void PSPGraphicsDriver::SetScreenFade(int red, int green, int blue)
{
    assert(_actSpriteBatch != UINT32_MAX);
    PSPBitmap *ddb = static_cast<PSPBitmap*>(MakeFx(red, green, blue));
    ddb->SetStretch(_spriteBatches[_actSpriteBatch].Viewport.GetWidth(),
        _spriteBatches[_actSpriteBatch].Viewport.GetHeight(), false);
    ddb->SetAlpha(255);
    _spriteList.push_back(PSPDrawListEntry(ddb, _actSpriteBatch, 0, 0));
}

void PSPGraphicsDriver::SetScreenTint(int red, int green, int blue)
{
    assert(_actSpriteBatch != UINT32_MAX);
    if (red == 0 && green == 0 && blue == 0) return;
    PSPBitmap *ddb = static_cast<PSPBitmap*>(MakeFx(red, green, blue));
    ddb->SetStretch(_spriteBatches[_actSpriteBatch].Viewport.GetWidth(),
        _spriteBatches[_actSpriteBatch].Viewport.GetHeight(), false);
    ddb->SetAlpha(128);
    _spriteList.push_back(PSPDrawListEntry(ddb, _actSpriteBatch, 0, 0));
}

void PSPGraphicsDriver::GetCopyOfScreenIntoDDB(IDriverDependantBitmap *target, uint32_t batch_skip_filter)
{
    RedrawLastFrame(batch_skip_filter);
    Render(target);
}

bool PSPGraphicsDriver::GetCopyOfScreenIntoBitmap(Bitmap *destination,
    const Rect *src_rect, bool at_native_res,
    GraphicResolution *want_fmt, uint32_t batch_skip_filter)
{
    const bool native_rt = _doRenderToTexture && _nativeSurface;
    if (native_rt)
        at_native_res = true;
    Rect copy_from = src_rect ? *src_rect : _srcRect;
    if (!at_native_res)
        copy_from = _scaling.ScaleRange(copy_from);
    if (destination->GetColorDepth() != 16 || destination->GetSize() != copy_from.GetSize())
    {
        if (want_fmt)
            *want_fmt = GraphicResolution(copy_from.GetWidth(), copy_from.GetHeight(), 16);
        return false;
    }
    uint32_t fbp;
    int stride;
    if (at_native_res && native_rt)
    {
        // re-render the last frame into the native surface (fills it even if filtered)
        RedrawLastFrame(batch_skip_filter);
        BeginList();
        UpdateClut();
        RenderToSurface(&_nativeBackbuffer, true);
        EndList();
        PSPTextureTile &t = _nativeSurface->GetTexture()->_tiles[0];
        fbp = t.vramOff;
        stride = t.stride;
    }
    else
    {
        if (batch_skip_filter != 0)
        {
            RedrawLastFrame(batch_skip_filter);
            RenderImpl(true);
            fbp = _drawFbp;
        }
        else
            fbp = _dispFbp; // the frame on display
        stride = FB_STRIDE;
        if (at_native_res)
            copy_from = _scaling.ScaleRange(copy_from); // best effort: copy the scaled area
    }
    const uint16_t *src = (const uint16_t *)vram_cpu(fbp);
    const int w = std::min(destination->GetWidth(), copy_from.GetWidth());
    const int h = std::min(destination->GetHeight(), copy_from.GetHeight());
    for (int y = 0; y < h; ++y)
    {
        const uint16_t *s = src + (copy_from.Top + y) * stride + copy_from.Left;
        uint16_t *d = (uint16_t *)destination->GetScanLineForWriting(y);
        for (int x = 0; x < w; ++x)
        {
            const uint16_t p = s[x];
            d[x] = (uint16_t)(((p & 0x1F) << 11) | (p & 0x7E0) | (p >> 11));
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Factory
// ---------------------------------------------------------------------------
PSPGraphicsFactory *PSPGraphicsFactory::_factory = nullptr;

PSPGraphicsFactory::~PSPGraphicsFactory()
{
    _factory = nullptr;
}

size_t PSPGraphicsFactory::GetFilterCount() const
{
    return 2;
}

const GfxFilterInfo *PSPGraphicsFactory::GetFilterInfo(size_t index) const
{
    switch (index)
    {
    case 0: return &PSPGfxFilter::FilterInfo;
    case 1: return &PSPLinearGfxFilter::FilterInfo;
    default: return nullptr;
    }
}

String PSPGraphicsFactory::GetDefaultFilterID() const
{
    return PSPGfxFilter::FilterInfo.Id;
}

/* static */ PSPGraphicsFactory *PSPGraphicsFactory::GetFactory()
{
    if (!_factory)
        _factory = new PSPGraphicsFactory();
    return _factory;
}

PSPGraphicsDriver *PSPGraphicsFactory::EnsureDriverCreated()
{
    if (!_driver)
        _driver = new PSPGraphicsDriver();
    return _driver;
}

PSPGfxFilter *PSPGraphicsFactory::CreateFilter(const String &id)
{
    if (PSPGfxFilter::FilterInfo.Id.CompareNoCase(id) == 0)
        return new PSPGfxFilter();
    if (PSPLinearGfxFilter::FilterInfo.Id.CompareNoCase(id) == 0)
        return new PSPLinearGfxFilter();
    return nullptr;
}

} // namespace PSPGE
} // namespace Engine
} // namespace AGS

#endif // AGS_PLATFORM_OS_PSP

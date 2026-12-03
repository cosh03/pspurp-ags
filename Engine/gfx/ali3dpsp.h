//=============================================================================
//
// Adventure Game Studio (AGS)
//
// PSP GE (graphics engine) renderer, modelled on the OpenGL renderer (ali3dogl):
// textures per sprite/background, sprite batches with matrices and viewports,
// alpha / light level / tint via GE texture functions and vertex colours,
// render targets in VRAM. Textures are 16-bit (5650/5551/4444) or CLUT8 for
// 8-bit bitmaps, kept in main RAM; small ones are copied into a VRAM texture
// cache on demand (LRU) because the GE samples VRAM about twice as fast.
//
//=============================================================================
#ifndef __AGS_EE_GFX__ALI3DPSP_H
#define __AGS_EE_GFX__ALI3DPSP_H

#include "platform/platform.h"
#if AGS_PLATFORM_OS_PSP

#include <memory>
#include <vector>
#include "glm/glm.hpp"
#include "gfx/bitmap.h"
#include "gfx/ddb.h"
#include "gfx/gfxdriverfactorybase.h"
#include "gfx/gfxdriverbase.h"
#include "gfx/gfxfilter_scaling.h"
#include "util/string.h"

namespace AGS
{
namespace Engine
{
namespace PSPGE
{

// screen modes (Select+L cycles them, see platform/psp/psp_input.cpp and main/graphics_mode.cpp)
// cycle order, default first; Stretch fills the whole screen (aspect not kept), filtered like Sharp/Smooth
enum { PSP_SCREEN_NEAREST = 0, PSP_SCREEN_SHARP, PSP_SCREEN_PIXEL, PSP_SCREEN_STRETCH, PSP_SCREEN_MODES };
extern int psp_screen_mode;
// a short text in the top-left corner for 2 s, drawn by the GE above the game
void psp_screen_overlay(const char *text);
// textures created while this is 4 are stored at quarter size (huge screen-door alpha overlays: smooth alpha)
extern int psp_tex_reduce_hint;
// update only a rectangle of a texture from its bitmap
void psp_update_ddb_rect(IDriverDependantBitmap *ddb, const Common::Bitmap *bitmap, const Rect &area, bool has_alpha);
// floating text (speech, messages, textual overlays, hover-label GUIs) drawn on the screen after the native
// surface is scaled to it: factor > 1 enlarges it by that much around (ax, ay) (fractions of the image), at
// whole screen pixels when the result is close to 1:1 or 2:1; factor <= 1 = drawn normally (see psp_textscale)
void psp_set_text_scale(IDriverDependantBitmap *ddb, float factor, float ax, float ay);
// vertical scale of the game picture on the screen (screen pixels per game pixel), 0 before the mode is set
float psp_screen_scale_y();

using Common::Bitmap;
using Common::String;

struct PSPTextureTile : public TextureTile
{
    int psm = 0;              // GU_PSM_*
    int stride = 0;           // buffer width in pixels
    uint8_t *data = nullptr;  // main RAM (cached address) or VRAM (uncached address) for render targets
    uint32_t vramOff = 0;     // render target: offset in VRAM; or VRAM cache copy offset (+1, 0 = none)
    uint32_t vramSize = 0;    // VRAM cache copy size
    uint32_t lastUse = 0;     // frame of last use (VRAM cache LRU)
    bool dirty = true;        // RAM data changed since the VRAM copy was made
    int reduce = 1;           // 2: data kept at half size (2x2 box filter) - games shown at 0.5x or less
    bool swz = false;         // data in the GE swizzled layout (16-byte x 8-row blocks, rows padded to 8)
    int dataRows() const { return swz ? ((dataH() + 7) & ~7) : dataH(); }
    int dataW() const { return (width + reduce - 1) / reduce; }
    int dataH() const { return (height + reduce - 1) / reduce; }
    uint8_t *mip1 = nullptr;  // half-size 2x2 box-filtered copy, made on demand for strong downscaling (RAM)
    int mip1Stride = 0;
    bool mip1Dirty = true;    // data changed since mip1 was made
    // rows / columns (data texels) uploaded since the last colour bleed of transparent texels; the bleed only
    // matters for linear filtering, so it runs when the texture is first drawn filtered (not on every upload)
    int bleedX0 = 0, bleedY0 = 0, bleedX1 = 0, bleedY1 = 0;
    size_t memSize() const;
};

struct PSPTexture : Texture
{
    PSPTextureTile *_tiles = nullptr;
    size_t _numTiles = 0;

    PSPTexture(const GraphicResolution &res, bool rt)
        : Texture(res, rt) {}
    PSPTexture(uint32_t id, const GraphicResolution &res, bool rt)
        : Texture(id, res, rt) {}
    ~PSPTexture() override;
    size_t GetMemSize() const override;
};

class PSPBitmap final : public BaseDDB
{
public:
    uint32_t GetRefID() const override { return _data ? _data->ID : UINT32_MAX; }
    bool IsValid() const override { return _data != nullptr; }
    void AttachData(std::shared_ptr<Texture> txdata, int txflags) override
    {
        assert(txdata);
        _data = std::static_pointer_cast<PSPTexture>(txdata);
        _size = _data->Res;
        _scaledSize = _size;
        _colDepth = _data->Res.ColorDepth;
        _txFlags = txflags;
    }
    void DetachData() override { _data = nullptr; }
    bool GetUseResampler() const override { return _useResampler; }
    void SetStretch(int width, int height, bool useResampler) override
    {
        _scaledSize = Size(width, height);
        _useResampler = useResampler;
    }

    PSPBitmap() = default;
    PSPBitmap(int width, int height, int colDepth, int txflags)
    {
        _size = Size(width, height);
        _scaledSize = _size;
        _colDepth = colDepth;
        _txFlags = txflags;
    }
    ~PSPBitmap() override = default;

    PSPTexture *GetTexture() const { return _data.get(); }
    std::shared_ptr<PSPTexture> GetSharedTexture() const { return _data; }
    void SetTexture(std::shared_ptr<PSPTexture> data) { _data = data; }
    bool IsRenderTarget() const { return _data && _data->RenderTarget; }

    float TextScale = 0.f, TextAncX = 0.5f, TextAncY = 0.5f; // psp_set_text_scale

private:
    std::shared_ptr<PSPTexture> _data;
    bool _useResampler = false;
};

struct PSPSpriteBatch : VMSpriteBatch
{
    PSPSpriteBatch() = default;
    PSPSpriteBatch(uint32_t id, const Rect &view, const glm::mat4 &matrix,
                   const glm::mat4 &vp_matrix, const SpriteColorTransform &color)
        : VMSpriteBatch(id, view, matrix, vp_matrix, color) {}
    PSPSpriteBatch(uint32_t id, PSPBitmap *render_target, const Rect view,
        const glm::mat4 &matrix, const glm::mat4 &vp_matrix, const SpriteColorTransform &color)
        : VMSpriteBatch(id, render_target, view, matrix, vp_matrix, color) {}
};

typedef SpriteDrawListEntry<PSPBitmap> PSPDrawListEntry;
typedef std::vector<PSPSpriteBatch>    PSPSpriteBatches;

class PSPGfxFilter : public ScalingGfxFilter
{
public:
    const GfxFilterInfo &GetInfo() const override { return FilterInfo; }
    virtual bool UseLinearFiltering() const { return false; }
    static const GfxFilterInfo FilterInfo;
};

class PSPLinearGfxFilter : public PSPGfxFilter
{
public:
    const GfxFilterInfo &GetInfo() const override { return FilterInfo; }
    bool UseLinearFiltering() const override { return true; }
    static const GfxFilterInfo FilterInfo;
};

class PSPGraphicsDriver : public GPUGraphicsDriver
{
public:
    PSPGraphicsDriver();
    ~PSPGraphicsDriver() override;

    const char *GetDriverID() override { return "PSPGE"; }
    const char *GetDriverName() override { return "PSP GE"; }

    bool ShouldReleaseRenderTargets() override { return false; }

    bool SetDisplayMode(const DisplayMode &mode) override;
    void UpdateDeviceScreen(const Size &screen_size) override;
    bool SetNativeResolution(const GraphicResolution &native_res) override;
    bool SetRenderFrame(const Rect &dst_rect) override;
    int  GetDisplayDepthForNativeDepth(int native_color_depth) const override;
    IGfxModeList *GetSupportedModeList(int display_index, int color_depth) override;
    bool IsModeSupported(const DisplayMode &mode) override;
    PGfxFilter GetGraphicsFilter() const override;

    typedef std::shared_ptr<PSPGfxFilter> PPSPFilter;
    void SetGraphicsFilter(PPSPFilter filter);
    void UnInit();

    bool DoesSupportVsyncToggle() override { return true; }
    void RenderSpritesAtScreenResolution(bool enabled) override;
    void UseSmoothScaling(bool enabled) override { _smoothScaling = enabled; }
    bool SupportsGammaControl() override { return false; }
    void SetGamma(int) override {}

    int  GetCompatibleBitmapFormat(int color_depth) override;
    uint64_t GetAvailableTextureMemory() override;
    IDriverDependantBitmap *CreateDDB() override;
    IDriverDependantBitmap *CreateDDB(int width, int height, int color_depth, int txflags) override;
    IDriverDependantBitmap *CreateRenderTargetDDB(int width, int height, int color_depth, int txflags) override;
    void UpdateDDBFromBitmap(IDriverDependantBitmap *ddb, const Bitmap *bitmap, bool has_alpha) override;
    void DestroyDDB(IDriverDependantBitmap* ddb) override;

    Texture *CreateTexture(int width, int height, int color_depth, int txflags) override;
    void UpdateTexture(Texture *txdata, const Bitmap *bitmap, bool has_alpha, bool opaque) override;
    std::shared_ptr<Texture> GetTexture(IDriverDependantBitmap *ddb) override;

    void DrawSprite(int x, int y, IDriverDependantBitmap *ddb) override;
    void AddRenderEvent(int evt, int param) override;
    void SetScreenFade(int red, int green, int blue) override;
    void SetScreenTint(int red, int green, int blue) override;
    void RedrawLastFrame(uint32_t batch_skip_filter) override;

    void ClearRectangle(int x1, int y1, int x2, int y2, RGB *colorToUse) override {}
    void Render() override;
    void Render(int xoff, int yoff, Common::GraphicFlip flip) override;
    void Render(IDriverDependantBitmap *target) override;
    void RenderToBackBuffer() override;

    void GetCopyOfScreenIntoDDB(IDriverDependantBitmap *target, uint32_t batch_skip_filter = 0u) override;
    bool GetCopyOfScreenIntoBitmap(Bitmap *destination, const Rect *src_rect, bool at_native_res,
        GraphicResolution *want_fmt, uint32_t batch_skip_filter = 0u) override;

protected:
    bool SetVsyncImpl(bool vsync, bool &vsync_res) override;
    IDriverDependantBitmap *CreateDDB(std::shared_ptr<Texture> txdata, int txflags) override;
    size_t GetLastDrawEntryIndex() override { return _spriteList.size(); }

private:
    // A surface being rendered onto: the screen's back buffer or a VRAM render target
    struct BackbufferState
    {
        uint32_t Fbp = 0u;    // VRAM offset of the colour buffer (screen: 0 = use the current draw buffer)
        int Stride = 512;
        int Psm = 0;          // GU_PSM_5650
        bool Screen = false;
        Size SurfSize;        // actual surface size
        Size RendSize;        // coordinate grid size (for centering sprites)
        Rect Viewport;        // in surface pixels, top-down
        glm::mat4 Projection;
        PlaneScaling Scaling;
        bool Linear = false;
        BackbufferState() = default;
    };

    void InitGe();
    void SetupNativeTarget();
    void ReleaseDisplayMode();
    void CreateVirtualScreen();
    void SetupViewport();

    void InitSpriteBatch(size_t index, const SpriteBatchDesc &desc) override;
    void ResetAllBatches() override;
    void BackupDrawLists();
    void RestoreDrawLists();
    void ClearDrawBackups();
    void FilterSpriteBatches(uint32_t skip_filter);

    void BeginList();
    void EndList();
    void RenderAndPresent(bool clearDrawListAfterwards);
    void RenderImpl(bool clearDrawListAfterwards);
    // final blit of the native surface to the screen in the current screen mode (sharp / pixel / nearest)
    void PresentNative();
    bool EnsurePrescale(int w, int h);
    void DrawOverlay();
    // floating text queued by RenderTexture while drawing the native surface, drawn on the screen afterwards
    void DrawScreenText();
    bool text_screen_rect(const PSPBitmap *bmp, float &x0, float &y0, float &x1, float &y1, const Rect &bounds) const;
public:
    float ScreenScaleY() const { return (_srcRect.GetHeight() > 0) ? (float)_dstRect.GetHeight() / _srcRect.GetHeight() : 0.f; }
private:
    void RenderToSurface(BackbufferState *state, bool clearDrawListAfterwards);
    void BindSurface(uint32_t fbp, int stride, const Size &surf, bool clear, int psm = 0 /* GU_PSM_5650 */);
    void SetBackbufferState(BackbufferState *state, bool clear);
    void SetScissor(const Rect &clip, bool render_on_texture, const Size &surface_size);
    void SetRenderTarget(const PSPSpriteBatch *batch, Size &surface_sz, Size &rend_sz,
                         glm::mat4 &projection, Rect &viewport, bool clear);
    void RenderSpriteBatches();
    size_t RenderSpriteBatch(const PSPSpriteBatch &batch, size_t from, const glm::mat4 &projection,
                             const Size &rend_sz);
    void RenderTexture(PSPBitmap *bmpToDraw, int draw_x, int draw_y,
                       const glm::mat4 &projection, const glm::mat4 &matGlobal,
                       const SpriteColorTransform &color, const Size &rend_sz);
    void BindTile(PSPTextureTile *tile);
public:
    void UpdateTextureRegion(PSPTextureTile *tile, const Bitmap *bitmap, bool has_alpha, bool opaque,
        const Rect *area = nullptr);
private:
    void UpdateClut();

    // VRAM: two 480x272 16-bit frame buffers, then a heap for render targets and the texture cache
    uint32_t VramAlloc(uint32_t size, bool for_cache);
    void VramFree(uint32_t off, uint32_t size);
    bool VramCacheTile(PSPTextureTile *tile);
    void VramEvictOne();

    bool _geReady = false;
    bool _vsync = false;
    bool _smoothScaling = false;
    bool _doRenderToTexture = true;
    PPSPFilter _filter{};
    uint32_t _drawFbp = 0, _dispFbp = 0;
    Rect _curViewport; // viewport of the surface being drawn, in surface pixels
    PSPBitmap *_nativeSurface = nullptr;
    BackbufferState _screenBackbuffer;
    BackbufferState _nativeBackbuffer;
    PSPBitmap *_prescaleSurface = nullptr;  // integer-prescaled copy of the native surface (sharp mode)
    BackbufferState _prescaleBackbuffer;
    BackbufferState _presentBackbuffer;     // screen state used by PresentNative / DrawOverlay
    BackbufferState *_currentBackbuffer = nullptr;
    bool _drawingToBack = false;   // RenderSpriteBatches: the current batch draws on the backbuffer (no RT)
    const float *_rectOverride = nullptr; // RenderTexture: screen rect x0,y0,x1,y1 instead of the transform
    int _forceFilter = 0;          // RenderTexture: 1 nearest, 2 linear
    struct ScreenTextEntry { PSPBitmap *bmp; float x0, y0, x1, y1; SpriteColorTransform color; };
    std::vector<ScreenTextEntry> _screenText;
    bool _listOpen = false;
    uint32_t _frame = 0;

    PSPSpriteBatches _spriteBatches;
    std::vector<PSPDrawListEntry> _spriteList;
    SpriteBatchDescs _backupBatchDescs;
    std::vector<std::pair<size_t, size_t>> _backupBatchRange;
    PSPSpriteBatches _backupBatches;
    std::vector<PSPDrawListEntry> _backupSpriteList;
};


class PSPGraphicsFactory : public GfxDriverFactoryBase<PSPGraphicsDriver, PSPGfxFilter>
{
public:
    ~PSPGraphicsFactory() override;

    size_t               GetFilterCount() const override;
    const GfxFilterInfo *GetFilterInfo(size_t index) const override;
    String               GetDefaultFilterID() const override;

    static PSPGraphicsFactory *GetFactory();

private:
    PSPGraphicsDriver   *EnsureDriverCreated() override;
    PSPGfxFilter        *CreateFilter(const String &id) override;

    static PSPGraphicsFactory *_factory;
};

} // namespace PSPGE
} // namespace Engine
} // namespace AGS

#endif // AGS_PLATFORM_OS_PSP
#endif // __AGS_EE_GFX__ALI3DPSP_H

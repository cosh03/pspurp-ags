//=============================================================================
//
// Adventure Game Studio (AGS)
//
// Copyright (C) 1999-2011 Chris Jones and 2011-2026 various contributors
// The full list of copyright holders can be found in the Copyright.txt
// file, which is part of this source code distribution.
//
// The AGS source code is provided under the Artistic License 2.0.
// A copy of this license can be found in the file License.txt and at
// https://opensource.org/license/artistic-2-0/
//
//=============================================================================

#include "platform/platform.h"
#include "gfx/gfx_util.h"
#include "gfx/blender.h"
#include <algorithm>

namespace AGS
{
namespace Engine
{

using namespace Common;

namespace GfxUtil
{

Bitmap *ConvertBitmap(const Bitmap *src, int dst_color_depth, bool keep_mask)
{
    int src_col_depth = src->GetColorDepth();
    if (src_col_depth != dst_color_depth)
    {
        int old_conv = get_color_conversion();
        // TODO: find out what is this, and why do we need to call this every time (do we?)
        set_color_conversion((COLORCONV_KEEP_TRANS * keep_mask) | COLORCONV_TOTAL);
        Bitmap *dst = BitmapHelper::CreateBitmapCopy(src, dst_color_depth);
        set_color_conversion(old_conv);
        return dst;
    }
    return const_cast<Bitmap*>(src);
}


typedef BLENDER_FUNC PfnBlenderCb;

struct BlendModeSetter
{
    // Blender setter for destination with and without alpha channel;
    // assign null pointer if not supported
    PfnBlenderCb AllAlpha;       // src w alpha   -> dst w alpha
    PfnBlenderCb AlphaToOpaque;  // src w alpha   -> dst w/o alpha
    PfnBlenderCb OpaqueToAlpha;  // src w/o alpha -> dst w alpha
    PfnBlenderCb OpaqueToAlphaNoTrans; // src w/o alpha -> dst w alpha (opt-ed for no transparency)
    PfnBlenderCb AllOpaque;      // src w/o alpha -> dst w/o alpha
};

// Array of blender descriptions
// NOTE: set NULL function pointer to fallback to common image blitting
static const BlendModeSetter BlendModeSets[kNumBlendModes] =
{
    { nullptr, nullptr, nullptr, nullptr, nullptr }, // kBlendMode_NoAlpha
    { _argb2argb_blender, _argb2rgb_blender, _rgb2argb_blender, _opaque_alpha_blender, nullptr }, // kBlendMode_Alpha
    // NOTE: add new modes here
};

bool SetBlender(BlendMode blend_mode, bool dst_has_alpha, bool src_has_alpha, int blend_alpha)
{
    if (blend_mode < 0 || blend_mode >= kNumBlendModes)
        return false;
    const BlendModeSetter &set = BlendModeSets[blend_mode];
    PfnBlenderCb blender;
    if (dst_has_alpha)
        blender = src_has_alpha ? set.AllAlpha :
            (blend_alpha == 0xFF ? set.OpaqueToAlphaNoTrans : set.OpaqueToAlpha);
    else
        blender = src_has_alpha ? set.AlphaToOpaque : set.AllOpaque;

    if (blender)
    {
        set_blender_mode(nullptr, nullptr, blender, 0, 0, 0, blend_alpha);
        return true;
    }
    return false;
}

#if AGS_PLATFORM_OS_PSP
// The PSP card copy runs 32-bit games in 16-bit but keeps soft-alpha sprites (glows, shadows) 32-bit. Drawn onto
// a 16-bit surface (a GUI with a background colour, a drawing surface) they were converted first, which dropped
// the alpha: a glow became a solid disc. Blend them per pixel instead; over the transparent key colour a pixel
// is either kept (alpha >= 50%) or left transparent.
static void blend_argb_onto_565(Bitmap *ds, const Bitmap *sprite, int x, int y, int blend_alpha)
{
    const Rect clip = ds->GetClip();
    const int x0 = std::max(x, clip.Left), y0 = std::max(y, clip.Top);
    const int x1 = std::min(x + sprite->GetWidth(), clip.Right + 1), y1 = std::min(y + sprite->GetHeight(), clip.Bottom + 1);
    if (x0 >= x1 || y0 >= y1) return;
    const uint16_t key = (uint16_t)ds->GetMaskColor();
    for (int yy = y0; yy < y1; ++yy)
    {
        const uint32_t *src = (const uint32_t *)sprite->GetScanLine(yy - y) + (x0 - x);
        uint16_t *dst = (uint16_t *)ds->GetScanLineForWriting(yy) + x0;
        for (int xx = x0; xx < x1; ++xx, ++src, ++dst)
        {
            const uint32_t c = *src;
            unsigned a = c >> 24;
            if (blend_alpha < 0xFF) a = a * (unsigned)blend_alpha / 255;
            if (a == 0) continue;
            const unsigned r = (c >> 16) & 0xFF, g = (c >> 8) & 0xFF, b = c & 0xFF;
            if (*dst == key)
            {
                if (a >= 128) *dst = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
                continue;
            }
            const uint16_t d = *dst;
            const unsigned dr = ((d >> 11) & 0x1F) << 3, dg = ((d >> 5) & 0x3F) << 2, db = (d & 0x1F) << 3;
            // 4x4 ordered dither into RGB565: smooth glows instead of rings
            static const uint8_t bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
            const unsigned t = bayer[((yy & 3) << 2) | (xx & 3)];
            // centred dither (-4..+3 for 5-bit, -2..+1 for 6-bit): no bias, so near-black stays black
            auto ch = [](int v) { return (unsigned)std::max(0, std::min(255, v)); };
            const unsigned nr = ch((int)dr + (((int)r - (int)dr) * (int)a) / 255 + (int)(t >> 1) - 4),
                ng = ch((int)dg + (((int)g - (int)dg) * (int)a) / 255 + (int)(t >> 2) - 2),
                nb = ch((int)db + (((int)b - (int)db) * (int)a) / 255 + (int)(t >> 1) - 4);
            *dst = (uint16_t)(((nr >> 3) << 11) | ((ng >> 2) << 5) | (nb >> 3));
        }
    }
}
#endif

void DrawSpriteBlend(Bitmap *ds, const Point &ds_at, const Bitmap *sprite,
                       BlendMode blend_mode,  bool dst_has_alpha, bool src_has_alpha, int blend_alpha)
{
    if (blend_alpha <= 0)
        return; // do not draw 100% transparent image
#if AGS_PLATFORM_OS_PSP
    if (ds->GetColorDepth() == 16 && sprite->GetColorDepth() == 32 && src_has_alpha && blend_mode == kBlendMode_Alpha)
    {
        blend_argb_onto_565(ds, sprite, ds_at.X, ds_at.Y, blend_alpha);
        return;
    }
#endif

    if (// support only 32-bit blending at the moment
        ds->GetColorDepth() == 32 && sprite->GetColorDepth() == 32 &&
        // set blenders if applicable and tell if succeeded
        SetBlender(blend_mode, dst_has_alpha, src_has_alpha, blend_alpha))
    {
        ds->TransBlendBlt(sprite, ds_at.X, ds_at.Y);
    }
    else
    {
        GfxUtil::DrawSpriteWithTransparency(ds, sprite, ds_at.X, ds_at.Y, blend_alpha);
    }
}

void DrawSpriteWithTransparency(Bitmap *ds, const Bitmap *sprite, int x, int y, int alpha)
{
    if (alpha <= 0)
    {
        // fully transparent, don't draw it at all
        return;
    }

    const int surface_depth = ds->GetColorDepth();
    const int sprite_depth  = sprite->GetColorDepth();

    // Allegro does not support masked blit or blend between different formats
    // *except* when drawing 8-bit sprites.
    std::unique_ptr<Bitmap> conv_bm;
    if ((surface_depth != sprite_depth) && (sprite_depth > 8))
    {
        // use ConvertBitmap in order to keep mask pixels
        conv_bm.reset(ConvertBitmap(sprite, surface_depth));
        sprite = conv_bm.get();
    }

    if ((alpha < 0xFF) && (surface_depth > 8) && (sprite_depth > 8))
    {
        set_trans_blender(0, 0, 0, alpha);
        ds->TransBlendBlt(sprite, x, y);
    }
    else
    {
        ds->Blit(sprite, x, y, kBitmap_Transparency);
    }
}

} // namespace GfxUtil

} // namespace Engine
} // namespace AGS

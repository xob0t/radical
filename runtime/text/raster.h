// Glyph rasterization for legacy Font assets: an outline (text/sfnt.h) at a pixel size to an 8-bit coverage bitmap.
//
// It reproduces what Unity's dynamic fonts get from FreeType in the default Smooth rendering mode (unhinted,
// anti-aliased), so text draws as in the Unity player:
// - scaling: font units to 26.6 fixed point exactly as FT_Set_Pixel_Sizes and an unhinted load do (FT_DivFix,
//   FT_MulFix, both rounding), so every point lands on the same 1/64 pixel;
// - the bitmap box: the outline's control box, floored and ceiled to whole pixels (ft_glyphslot_preset_bitmap);
// - coverage: the exact area of each pixel inside the outline (non-zero fill), as an 8-bit value with FreeType's
//   rounding: floor(area * 256), clamped to 255, for an outline drawn clockwise; one less on exact multiples of
//   1/256 for one drawn counter-clockwise (ftgrays.c's gray_hline);
// - curves: flattened with FreeType's rules (conics into 2^n even steps, cubics bisected until flat to half a
//   pixel), so the few curves of a pixel font fall within a level or two of FreeType's.
// Pixel fonts (all-straight, axis-aligned outlines) come out identical to FreeType's. Synthetic bold and the Mono
// mode (Unity's HintedRaster) are approximations; HintedSmooth draws as Smooth (no hinting interpreter).
#pragma once

#include <cstdint>
#include <vector>

#include "text/sfnt.h"

namespace radical::text {

struct GlyphBitmap {
    int width = 0, height = 0;
    int left = 0;  // from the pen position to the bitmap's left column, in pixels
    int top = 0;   // from the baseline up to the bitmap's top row, in pixels
    std::vector<uint8_t> coverage;  // width * height, rows top first, 0-255
};

enum class RasterMode : uint8_t { Smooth, Mono };

struct RasterParams {
    int pixel_size = 16;
    RasterMode mode = RasterMode::Smooth;
    bool oblique = false;   // synthetic italic: FreeType's FT_GlyphSlot_Oblique shear
    bool embolden = false;  // synthetic bold: widened by a 24th of the size, as FT_GlyphSlot_Embolden does
    // The largest bitmap side made: a glyph whose box is larger draws nothing (checked before allocating).
    int max_side = 2048;
};

// Outlines with more commands than this are refused (corrupt data).
constexpr size_t kMaxPathCommands = 1 << 16;

// FreeType's 16.16 scale for a pixel size (FT_DivFix(size * 64, units_per_em)).
int32_t scale_16_16(int pixel_size, int units_per_em);
// A coordinate in font units to 26.6 pixels at that scale (FT_MulFix, rounding half away from zero).
int32_t to_26_6(float units, int32_t scale);
// The unhinted advance in pixels (not rounded): FreeType's glyph->advance.x / 64 under FT_LOAD_NO_HINTING.
float advance_pixels(int advance_units, int pixel_size, int units_per_em);
// The extra advance synthetic bold adds, in pixels.
int embolden_pixels(int pixel_size);

// The bitmap box rasterize would make (left, top, width, height), without rasterizing. False when it would make none.
bool glyph_box(const Path& path, int units_per_em, const RasterParams& params, int& left, int& top, int& width,
               int& height);
// Coverage is computed a strip of rows at a time: the scratch is (width + 2) x 64 doubles at most.
void rasterize(const Path& path, int units_per_em, const RasterParams& params, GlyphBitmap& out);

}  // namespace radical::text

// Font's glyph texture (runtime/text/font.h), on a TrueType font built in memory (test_fonts.h):
// - a glyph renders once into the font's Alpha8 texture with its metrics (advance rounded, bitmap box) and texture
//   coordinates, the texel values its bitmap's;
// - the asset texture the font fills is no longer its asset's data: Resources.UnloadAsset leaves the glyphs alone;
// - a glyph asked for again costs nothing; a full texture grows (and says so: Font.textureRebuilt), keeping its
//   glyphs; full at the largest size, it is rebuilt with the current frame's glyphs only;
// - layout through the font: missing characters, line metrics from the font file.
#include <cstdio>
#include <string>

#include "player/player.h"
#include "render/formats.h"
#include "render/objects.h"
#include "serialize/asset_db.h"
#include "test_assert.h"
#include "test_fonts.h"
#include "text/font.h"
#include "text/layout.h"
#include "text/raster.h"
#include "text/sfnt.h"

using namespace radical;
using namespace radical::text;
using radical::test::check;

int main() {
    auto* font = new Font();
    font->name = "test";
    font->data_bytes = test_fonts::make_ttf();
    // The asset's own texture (0x0, as a dynamic font's is in the data), with a serialized source.
    auto* asset_tex = new render::Texture2D();
    asset_tex->width = asset_tex->height = 0;
    asset_tex->texture_format = render::fmt::tex::RGBA32;
    asset_tex->source.file = reinterpret_cast<serialize::SerializedFile*>(uintptr_t(0x1000));
    asset_tex->source.path_id = 7;
    font->set_texture_for_test(asset_tex);
    player::state.frame_count = 1;

    check(font->dynamic() && font->has_character('A') && !font->has_character('Z'), "dynamic, HasCharacter");
    float asc, desc, lh;
    font->line_metrics(20, asc, desc, lh);
    check(asc == 16 && desc == -4 && lh == 20, "line metrics from the font file (hhea) without asset metrics");

    GlyphQuad q;
    check(font->glyph('A', 21, 0, q) && q.found, "a glyph renders");
    check(q.advance == 13 && q.x0 == 0 && q.x1 == 11 && q.y0 == 0 && q.y1 == 15,
          "metrics: advance 12.59 rounded to 13; the 11 x 15 bitmap box (%g %g %g %g %g)", q.advance, q.x0, q.x1, q.y0,
          q.y1);
    int w, h;
    font->atlas_size_for_test(w, h);
    check(font->texture() == asset_tex && asset_tex->width == 256 && asset_tex->height == 256 &&
              asset_tex->texture_format == render::fmt::tex::Alpha8 && asset_tex->pixel_format == gfx::Format::A8 &&
              w == 256,
          "the asset's texture becomes the 256 x 256 Alpha8 glyph texture");
    check(q.u[0] == 1.0f / 256 && q.u[1] == 12.0f / 256 && q.v[2] == 1.0f / 256 && q.v[0] == 16.0f / 256,
          "texture coordinates: placed one padding pixel in from the corner");
    {
        // The bitmap's second row (top first) is texture row 1 + 15 - 1 - 1 = 14; its right column is x 11.
        const uint8_t texel = asset_tex->pixels[size_t(14) * 256 + 11];
        check(texel == 128, "texels are the bitmap's coverage (half-covered column: %d)", texel);
    }
    check(!asset_tex->source && !asset_tex->unload_asset_data() && asset_tex->pixels.size() == 256u * 256u,
          "the glyph texture is no longer its asset's data: UnloadAsset doesn't drop it");
    check(font->take_rebuilt() == false, "no rebuild for the first glyphs");

    const size_t before = font->glyph_count_for_test();
    font->glyph('A', 21, 0, q);
    check(font->glyph_count_for_test() == before, "a glyph asked for again is reused");
    font->glyph('A', 21, kStyleBold, q);
    check(font->glyph_count_for_test() == before + 1 && q.advance == 14, "bold is its own glyph, one wider");

    // Big glyphs: the texture grows, keeping what it holds.
    font->glyph('A', 400, 0, q);
    font->atlas_size_for_test(w, h);
    check(w * h > 256 * 256 && font->take_rebuilt(), "a full texture grows and reports a rebuild (%dx%d)", w, h);
    GlyphQuad again;
    font->glyph('A', 21, 0, again);
    check(again.u[0] == 1.0f / w && again.v[2] == 1.0f / h, "earlier glyphs stay put; their coordinates rescale");

    // Full at the largest size: rebuilt with this frame's glyphs.
    for (char c : std::string("ABCDEF")) font->glyph(uint32_t(c), 1000, 0, q);
    player::state.frame_count = 2;
    for (char c : std::string("ABCDEF")) font->glyph(uint32_t(c), 999, 0, q);
    font->atlas_size_for_test(w, h);
    check(w == kMaxAtlasSide && h == kMaxAtlasSide && font->take_rebuilt(), "the texture stops at the largest size");
    check(font->glyph_count_for_test() == 6, "rebuilt with only this frame's glyphs (%d held)",
          int(font->glyph_count_for_test()));
    check(font->glyph('A', 999, 0, q) && !q.empty() && q.u[1] > q.u[0], "this frame's glyphs are drawable after it");

    // Through the layout.
    TextSettings s;
    s.font_size = 20;
    s.extents_x = 200;
    s.extents_y = 50;
    s.horizontal_overflow = 1;
    s.vertical_overflow = 1;
    TextLayout l;
    layout_text(*font, u"AZ B", s, l);
    check(l.verts.size() == 8, "'Z' isn't in the font: two glyphs drawn (%d vertices)", int(l.verts.size()));
    return test::summary("font_atlas");
}

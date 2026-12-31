// Font's glyph texture (runtime/text/font.h), on a TrueType font built in memory (test_fonts.h):
// - a glyph renders once into the font's Alpha8 texture with its metrics (advance rounded, bitmap box) and texture
//   coordinates, the texel values its bitmap's;
// - the asset texture the font fills is no longer its asset's data: Resources.UnloadAsset leaves the glyphs alone;
// - a glyph asked for again costs nothing; a full texture grows (and says so: Font.textureRebuilt), keeping its
//   glyphs; full at the largest size, it is rebuilt with the current frame's glyphs only;
// - layout through the font: missing characters, line metrics from the font file;
// - populate: a second label growing the texture during the first's populate (Font.textureRebuilt) doesn't leave
//   the first with stale texture coordinates; best fit renders only the size it picks; corrupt padding is clamped.
#include <cmath>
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
#include "test_runner.h"

using namespace radical;
using namespace radical::text;
using radical::test::check;

namespace {

Font* new_font() {
    auto* f = new Font();
    f->name = "test";
    f->data_bytes = test_fonts::make_ttf();
    return f;
}

TextSettings big_text(int size) {
    TextSettings s;
    s.font_size = size;
    s.extents_x = 2000;
    s.extents_y = 1000;
    s.horizontal_overflow = 1;
    s.vertical_overflow = 1;
    return s;
}

// A second label sharing the font, regenerating when Font.textureRebuilt is raised (as UI.Text does through
// FontUpdateTracker during a canvas rebuild): its glyphs grow the texture again while the first label is mid-populate.
int g_notified = 0;
uint64_t g_gen_before = 0, g_gen_after = 0;
TextLayout g_second;
void second_label(Font* f) {
    if (g_notified++ > 0) return;
    g_gen_before = f->atlas_generation();
    populate(*f, u"BCDEF", big_text(400), g_second, second_label);
    g_gen_after = f->atlas_generation();
}

}  // namespace

RADICAL_TEST_MAIN() {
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
    float asc, desc, lh, la;
    font->line_metrics(20, asc, desc, lh, la);
    check(asc == 16 && desc == -4 && lh == 20 && la == 20,
          "line metrics from the font file (hhea) without asset metrics");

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
    // Two labels sharing a font: the first's texture coordinates survive the second growing the texture under it.
    {
        Font* f = new_font();
        TextLayout first;
        populate(*f, u"A", big_text(400), first, second_label);
        GlyphQuad now;
        f->glyph('A', 400, 0, now);
        check(g_notified >= 1 && g_gen_after != g_gen_before, "the second label grew the texture during the first's populate");
        check(first.verts.size() == 4 && first.verts[0].uv0[0] == now.u[0] && first.verts[0].uv0[1] == now.v[0] &&
                  first.verts[2].uv0[0] == now.u[2] && first.verts[2].uv0[1] == now.v[2],
              "the first label's texture coordinates are the glyph's current ones (laid out again after the growth)");
    }
    // Best fit measures many sizes but renders only the one it picks.
    {
        Font* f = new_font();
        TextSettings s = big_text(0);
        s.best_fit = true;
        s.min_size = 10;
        s.max_size = 300;
        s.extents_x = 1000;
        s.extents_y = 100;
        TextLayout l;
        populate(*f, u"AB", s, l, nullptr);
        check(l.font_size_used == 100 && f->placed_count_for_test() == 2,
              "best fit: size %d, %d glyphs in the texture (only the chosen size's)", l.font_size_used,
              int(f->placed_count_for_test()));
    }
    // Corrupt padding is clamped: placement math stays in range.
    {
        Font* f = new_font();
        f->character_padding = 0x7fffffff;
        GlyphQuad q;
        check(f->glyph('A', 21, 0, q) && q.u[0] == float(kMaxPadding) / 256, "a corrupt character padding is clamped");
    }
    // Destroyed fallback font: Glyph::source_id safely resolves via find_object() without UAF,
    // both when destroyed between measure() and glyph() and when destroyed before grow_or_reset().
    {
        auto make_z_ttf = []() {
            using namespace test_fonts;
            std::vector<std::vector<uint8_t>> glyphs(2);
            glyphs[1] = simple_glyph({{{0, 0}, {0, 700}, {500, 700}, {500, 0}}});
            Buf glyf, loca;
            for (auto& g : glyphs) {
                loca.u32(uint32_t(glyf.b.size()));
                glyf.bytes(g);
                glyf.pad4();
            }
            loca.u32(uint32_t(glyf.b.size()));
            return sfnt(0x00010000, {{"cmap", common_cmap({{'Z', 1}})},
                                     {"glyf", glyf.b},
                                     {"head", common_head(true)},
                                     {"hhea", common_hhea(2)},
                                     {"hmtx", common_hmtx(2, -1)},
                                     {"loca", loca.b},
                                     {"maxp", common_maxp(2, false)}});
        };

        // Case 1: measure() records fallback glyph; fallback is destroyed & freed before glyph() rasterizes it.
        Font* primary = new_font();
        Font* fb1 = new Font();
        fb1->name = "fallback_1";
        fb1->data_bytes = make_z_ttf();
        primary->set_fallbacks_for_test({fb1});
        player::state.frame_count = 10;

        GlyphQuad mq;
        check(primary->measure('Z', 21, 0, mq) && mq.found && mq.advance == 13,
              "measure() finds 'Z' in fallback font");
        player::destroy_immediate(fb1);
        flush_graveyard();

        GlyphQuad rq;
        check(primary->glyph('Z', 21, 0, rq) && rq.empty(),
              "glyph() after fallback font destroyed skips rasterization safely without UAF");

        // Case 2: fallback glyph rendered into atlas; fallback is destroyed & freed before grow_or_reset().
        Font* primary2 = new_font();
        Font* fb2 = new Font();
        fb2->name = "fallback_2";
        fb2->data_bytes = make_z_ttf();
        primary2->set_fallbacks_for_test({fb2});
        player::state.frame_count = 20;

        GlyphQuad gq;
        check(primary2->glyph('Z', 21, 0, gq) && !gq.empty() && gq.u[1] > gq.u[0],
              "fallback glyph 'Z' renders into primary atlas while fallback is live");
        player::destroy_immediate(fb2);
        flush_graveyard();

        // Fill atlas to kMaxAtlasSide x kMaxAtlasSide and force a reset on frame 21 while 'Z' is used this frame.
        for (char c : std::string("ABCDEF")) primary2->glyph(uint32_t(c), 1000, 0, gq);
        player::state.frame_count = 21;
        check(primary2->glyph('Z', 21, 0, gq) && !gq.empty(), "cached fallback glyph still valid before reset");
        for (char c : std::string("ABCDEF")) primary2->glyph(uint32_t(c), 999, 0, gq);
        int rw = 0, rh = 0;
        primary2->atlas_size_for_test(rw, rh);
        check(rw == kMaxAtlasSide && rh == kMaxAtlasSide && primary2->take_rebuilt(),
              "grow_or_reset() completes cleanly with a destroyed fallback font in kept glyphs");
        check(primary2->glyph('A', 999, 0, gq) && !gq.empty() && gq.u[1] > gq.u[0],
              "primary font's own glyphs remain drawable after reset with destroyed fallback");
        check(primary2->glyph('Z', 21, 0, gq) && gq.empty(),
              "destroyed fallback glyph is left unplaced after reset without UAF");

        if (render::Texture2D* t1 = primary->texture()) player::destroy_immediate(t1);
        if (render::Texture2D* t2 = primary2->texture()) player::destroy_immediate(t2);
        player::destroy_immediate(primary);
        player::destroy_immediate(primary2);
        flush_graveyard();
    }
    // Font::line_metrics with positive lineGap: serialized Unity Font asset, dynamic FontFace (hhea), and
    // custom font fallback (ascent == descent == 0).
    {
        auto near = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };

        // 1. Serialized Unity Font asset with positive lineGap (TrajanPro metrics: 16 pt, ascent 12, descent -4,
        //    lineSpacing 19.2 => lineGap 3.2).
        Font* asset_font = new_font();
        asset_font->font_size = 16.0f;
        asset_font->ascent = 12.0f;
        asset_font->descent = -4.0f;
        asset_font->line_spacing = 19.2f;
        float a = 0, d = 0, h = 0, adv = 0;
        asset_font->line_metrics(42, a, d, h, adv);
        check(near(a, 31.5f) && near(d, -10.5f) && near(h, 42.0f) && near(adv, 50.4f),
              "serialized Font with positive lineGap at 42pt: asc=%g desc=%g h=%g adv=%g", a, d, h, adv);
        asset_font->line_metrics(36, a, d, h, adv);
        check(near(a, 27.0f) && near(d, -9.0f) && near(h, 36.0f) && near(adv, 43.2f),
              "serialized Font with positive lineGap at 36pt: asc=%g desc=%g h=%g adv=%g", a, d, h, adv);

        TextSettings s = big_text(42);
        s.extents_x = 500;
        s.extents_y = 0;
        TextLayout l;
        layout_text(*asset_font, u"ABC", s, l);
        check(near(l.extents[3], 42.0f) && l.lines.size() == 1 && l.lines[0].height == 42 &&
                  near(l.lines[0].leading, 8.4f),
              "serialized Font 1-line preferredHeight at 42pt is 42.0 (got %g)", l.extents[3]);

        TextSettings trunc = big_text(36);
        trunc.extents_x = 500;
        trunc.extents_y = 41.151f;
        trunc.vertical_overflow = 0;  // Truncate
        layout_text(*asset_font, u"ABC", trunc, l);
        check(l.lines.size() == 1 && l.verts.size() == 12 && near(l.extents[3], 36.0f),
              "serialized Font 36pt Truncate in 41.151px rect keeps 1 line (%d verts)", int(l.verts.size()));

        // 2. Dynamic TTF FontFace without serialized asset metrics (hhea ascender=750, descender=-250, lineGap=200):
        //    must match serialized Font asset identically.
        auto make_hhea_ttf = [](int ascender, int descender, int line_gap) {
            using namespace test_fonts;
            std::vector<std::vector<uint8_t>> glyphs(3);
            glyphs[1] = simple_glyph({{{0, 0}, {0, 700}, {500, 700}, {500, 0}}});
            glyphs[2] = simple_glyph({{{0, 0}, {0, 700}, {500, 700}, {500, 0}}});
            Buf glyf, loca;
            for (auto& g : glyphs) {
                loca.u32(uint32_t(glyf.b.size()));
                glyf.bytes(g);
                glyf.pad4();
            }
            loca.u32(uint32_t(glyf.b.size()));
            return sfnt(0x00010000, {{"cmap", common_cmap({{'A', 1}, {'B', 2}})},
                                     {"glyf", glyf.b},
                                     {"head", common_head(true)},
                                     {"hhea", common_hhea(3, ascender, descender, line_gap)},
                                     {"hmtx", common_hmtx(3, -1)},
                                     {"loca", loca.b},
                                     {"maxp", common_maxp(3, false)}});
        };
        auto* face_font = new Font();
        face_font->name = "face_linegap";
        face_font->data_bytes = make_hhea_ttf(750, -250, 200);
        face_font->line_metrics(42, a, d, h, adv);
        check(near(a, 31.5f) && near(d, -10.5f) && near(h, 42.0f) && near(adv, 50.4f),
              "dynamic FontFace with positive hhea.lineGap at 42pt: asc=%g desc=%g h=%g adv=%g", a, d, h, adv);
        layout_text(*face_font, u"AB", s, l);
        check(near(l.extents[3], 42.0f) && l.lines.size() == 1 && near(l.lines[0].leading, 8.4f),
              "dynamic FontFace 1-line preferredHeight matches serialized Font (got %g)", l.extents[3]);
        layout_text(*face_font, u"A\nB", s, l);
        check(near(l.extents[3], 92.4f) && l.lines.size() == 2,
              "dynamic FontFace 2-line height uses line_advance (42 + 50.4 = 92.4, got %g)", l.extents[3]);

        // 3. Custom bitmap fonts (!has_font_data()):
        //    - ascent == descent == 0 falls back to line_spacing.
        //    - ascent > 0, descent == 0, line_spacing > ascent (typical Unity Custom Font where inspector does not
        //      expose m_Descent) must NOT shrink line_height to ascent; it falls back to line_advance.
        auto* custom_font = new Font();
        custom_font->name = "custom_no_ascent";
        custom_font->font_size = 16.0f;
        custom_font->line_spacing = 20.0f;
        custom_font->line_metrics(16, a, d, h, adv);
        check(a == 0.0f && d == 0.0f && h == 20.0f && adv == 20.0f,
              "custom Font with zero ascent/descent falls back to line_spacing for line_height");

        auto* custom_ascent_only = new Font();
        custom_ascent_only->name = "custom_ascent_only";
        custom_ascent_only->font_size = 16.0f;
        custom_ascent_only->ascent = 12.0f;
        custom_ascent_only->descent = 0.0f;
        custom_ascent_only->line_spacing = 20.0f;
        custom_ascent_only->line_metrics(16, a, d, h, adv);
        check(!custom_ascent_only->has_font_data() && near(a, 12.0f) && d == 0.0f && near(h, 20.0f) && near(adv, 20.0f),
              "custom bitmap Font with ascent>0, descent==0 keeps line_height==line_advance (got h=%g adv=%g)", h, adv);
        custom_ascent_only->line_metrics(32, a, d, h, adv);
        check(near(a, 24.0f) && d == 0.0f && near(h, 40.0f) && near(adv, 40.0f),
              "custom bitmap Font with ascent>0, descent==0 scaled keeps line_height==line_advance (got h=%g adv=%g)",
              h, adv);

        // 4. Dynamic serialized font with ascent > 0, descent == 0:
        //    - When FontFace has negative hhea.descender, serialized descent == 0 is unpopulated -> fall back to
        //      line_advance.
        //    - When FontFace confirms hhea.descender == 0, descent == 0 is a true zero-descender font -> use span.
        auto* dyn_unpopulated_desc = new Font();
        dyn_unpopulated_desc->name = "dyn_unpopulated_desc";
        dyn_unpopulated_desc->data_bytes = make_hhea_ttf(750, -250, 200);
        dyn_unpopulated_desc->font_size = 16.0f;
        dyn_unpopulated_desc->ascent = 12.0f;
        dyn_unpopulated_desc->descent = 0.0f;
        dyn_unpopulated_desc->line_spacing = 19.2f;
        dyn_unpopulated_desc->line_metrics(42, a, d, h, adv);
        check(near(a, 31.5f) && d == 0.0f && near(h, 50.4f) && near(adv, 50.4f),
              "dynamic serialized Font with descent==0 and negative hhea.descender falls back to line_advance (h=%g adv=%g)",
              h, adv);

        auto* dyn_zero_desc = new Font();
        dyn_zero_desc->name = "dyn_zero_desc";
        dyn_zero_desc->data_bytes = make_hhea_ttf(800, 0, 200);
        dyn_zero_desc->font_size = 16.0f;
        dyn_zero_desc->ascent = 12.8f;
        dyn_zero_desc->descent = 0.0f;
        dyn_zero_desc->line_spacing = 16.0f;
        dyn_zero_desc->line_metrics(40, a, d, h, adv);
        check(near(a, 32.0f) && d == 0.0f && near(h, 32.0f) && near(adv, 40.0f),
              "dynamic serialized Font with descent==0 and hhea.descender==0 uses span (h=%g adv=%g)", h, adv);

        // 5. Dynamic FontFace with negative hhea.lineGap:
        //    - Mild negative lineGap (0 < step < span): line_height stays span, line_advance uses step.
        //    - Extreme negative lineGap (step <= 0): line_advance clamps to line_height.
        auto* face_mild_neg_gap = new Font();
        face_mild_neg_gap->name = "face_mild_neg_gap";
        face_mild_neg_gap->data_bytes = make_hhea_ttf(750, -250, -100);
        face_mild_neg_gap->line_metrics(40, a, d, h, adv);
        check(near(a, 30.0f) && near(d, -10.0f) && near(h, 40.0f) && near(adv, 36.0f),
              "dynamic FontFace with mild negative hhea.lineGap: h=%g adv=%g (0 < step < span)", h, adv);

        auto* face_zero_step = new Font();
        face_zero_step->name = "face_zero_step";
        face_zero_step->data_bytes = make_hhea_ttf(750, -250, -1000);
        face_zero_step->line_metrics(40, a, d, h, adv);
        check(near(a, 30.0f) && near(d, -10.0f) && near(h, 40.0f) && near(adv, 40.0f),
              "dynamic FontFace with hhea.lineGap yielding step==0 clamps line_advance to line_height (h=%g adv=%g)",
              h, adv);

        auto* face_extreme_neg_gap = new Font();
        face_extreme_neg_gap->name = "face_extreme_neg_gap";
        face_extreme_neg_gap->data_bytes = make_hhea_ttf(750, -250, -1200);
        face_extreme_neg_gap->line_metrics(40, a, d, h, adv);
        check(near(a, 30.0f) && near(d, -10.0f) && near(h, 40.0f) && near(adv, 40.0f),
              "dynamic FontFace with extreme negative hhea.lineGap (step<0) clamps line_advance to line_height (h=%g adv=%g)",
              h, adv);

        if (render::Texture2D* t = asset_font->texture()) player::destroy_immediate(t);
        if (render::Texture2D* t = face_font->texture()) player::destroy_immediate(t);
        player::destroy_immediate(asset_font);
        player::destroy_immediate(face_font);
        player::destroy_immediate(custom_font);
        player::destroy_immediate(custom_ascent_only);
        player::destroy_immediate(dyn_unpopulated_desc);
        player::destroy_immediate(dyn_zero_desc);
        player::destroy_immediate(face_mild_neg_gap);
        player::destroy_immediate(face_zero_step);
        player::destroy_immediate(face_extreme_neg_gap);
        flush_graveyard();
    }
    return test::summary("font_atlas");
}

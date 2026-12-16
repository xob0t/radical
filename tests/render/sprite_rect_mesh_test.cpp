#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "render/sprite.h"

namespace {

int g_fails = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_fails;
    }
}

using radical::Rect;
using radical::Vector2;
using radical::Vector3;
using radical::render::Sprite;
using radical::render::Texture2D;

void make_grid_sprite(Sprite& sp, int cols, int rows, float x0, float y0, float x1, float y1,
                      float u0, float v0, float u1, float v1, bool ccw = false, bool hollow_center = false) {
    sp.positions.clear();
    sp.uvs.clear();
    sp.indices.clear();
    for (int r = 0; r <= rows; ++r) {
        const float ty = float(r) / float(rows);
        const float y = y0 + (y1 - y0) * ty;
        const float v = v0 + (v1 - v0) * ty;
        for (int c = 0; c <= cols; ++c) {
            const float tx = float(c) / float(cols);
            const float x = x0 + (x1 - x0) * tx;
            const float u = u0 + (u1 - u0) * tx;
            sp.positions.push_back({x, y, 0.0f});
            sp.uvs.push_back({u, v});
        }
    }
    const int stride = cols + 1;
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            if (hollow_center && r > 0 && r < rows - 1 && c > 0 && c < cols - 1) continue;
            const uint16_t a = uint16_t(r * stride + c);
            const uint16_t b = uint16_t((r + 1) * stride + c);
            const uint16_t d = uint16_t((r + 1) * stride + c + 1);
            const uint16_t e = uint16_t(r * stride + c + 1);
            if (!ccw) {
                sp.indices.insert(sp.indices.end(), {a, b, d, a, d, e});
            } else {
                sp.indices.insert(sp.indices.end(), {a, d, b, a, e, d});
            }
        }
    }
    sp.recompute_bounds();
}

bool nearf(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

void test_canonical_preserved_and_perforated_cw_simplified() {
    Texture2D tex;
    tex.width = 512;
    tex.height = 256;
    Sprite sp;
    sp.texture = &tex;
    sp.rect = {0, 0, 512, 256};
    sp.texture_rect = {64, 32, 384, 192};
    // Hollow 10x10 frame (121 vertices, concave / perforated interior triangles omitted).
    make_grid_sprite(sp, 10, 10, -2.5f, -1.25f, 3.5f, 2.75f, 0.125f, 0.125f, 0.875f, 0.875f, false, true);
    const std::vector<Vector3> orig_pos = sp.positions;
    const std::vector<Vector2> orig_uv = sp.uvs;
    const std::vector<uint16_t> orig_idx = sp.indices;
    const Vector3 orig_center = sp.bounds_center;
    const Vector3 orig_extents = sp.bounds_extents;

    expect(sp.simplify_tight_mesh(64), "perforated high-vert CW affine sprite simplifies");
    expect(sp.simplified_quad != nullptr, "simplified_quad populated");
    // Canonical arrays remain untouched for managed Sprite.vertices/triangles/uv and SpriteMask.
    expect(sp.positions.size() == orig_pos.size(), "canonical positions size unchanged");
    expect(sp.uvs.size() == orig_uv.size(), "canonical uvs size unchanged");
    expect(sp.indices.size() == orig_idx.size(), "canonical indices size unchanged");
    expect(std::memcmp(sp.positions.data(), orig_pos.data(), orig_pos.size() * sizeof(Vector3)) == 0,
           "canonical positions untouched");
    expect(std::memcmp(sp.indices.data(), orig_idx.data(), orig_idx.size() * sizeof(uint16_t)) == 0,
           "canonical indices untouched");
    expect(nearf(sp.bounds_center.x, orig_center.x) && nearf(sp.bounds_center.y, orig_center.y),
           "bounds_center preserved");
    expect(nearf(sp.bounds_extents.x, orig_extents.x) && nearf(sp.bounds_extents.y, orig_extents.y),
           "bounds_extents preserved");

    const Sprite::MeshView dm = sp.draw_mesh();
    expect(dm.vertex_count == 4u && dm.index_count == 6u, "draw_mesh returns 4-vert 6-index quad");
    expect(nearf(dm.positions[0].x, -2.5f) && nearf(dm.positions[0].y, -1.25f) && dm.positions[0].z == 0.0f,
           "quad v0 exact min corner");
    expect(nearf(dm.positions[2].x, 3.5f) && nearf(dm.positions[2].y, 2.75f) && dm.positions[2].z == 0.0f,
           "quad v2 exact max corner");
    expect(nearf(dm.uvs[0].x, 0.125f) && nearf(dm.uvs[0].y, 0.125f), "quad uv0 exact");
    expect(nearf(dm.uvs[2].x, 0.875f) && nearf(dm.uvs[2].y, 0.875f), "quad uv2 exact");
    expect(dm.indices[0] == 0 && dm.indices[1] == 1 && dm.indices[2] == 2 &&
           dm.indices[3] == 0 && dm.indices[4] == 2 && dm.indices[5] == 3,
           "CW winding preserved");

    // Raising threshold above canonical vertex count clears simplified_quad cleanly.
    expect(!sp.simplify_tight_mesh(256), "re-simplifying above vertex count returns false");
    expect(sp.simplified_quad == nullptr, "simplified_quad cleared on reject");
    expect(sp.draw_mesh().vertex_count == orig_pos.size(), "draw_mesh falls back to canonical");

    // build_fallback_quad also clears simplified_quad.
    expect(sp.simplify_tight_mesh(64), "re-simplify succeeds");
    sp.build_fallback_quad();
    expect(sp.simplified_quad == nullptr, "build_fallback_quad clears simplified_quad");
}

void test_ccw_and_flipped_uvs() {
    Texture2D tex;
    tex.width = 256;
    tex.height = 256;
    Sprite sp;
    sp.texture = &tex;
    sp.texture_rect = {32, 64, 192, 128};  // u in [0.125, 0.875], v in [0.25, 0.75]
    // Flipped both U and V (decreasing U with +X, decreasing V with +Y) and CCW winding.
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.875f, 0.75f, 0.125f, 0.25f, true);
    expect(sp.simplify_tight_mesh(64), "CCW flipped-UV sprite simplifies");
    const Sprite::MeshView dm = sp.draw_mesh();
    expect(dm.vertex_count == 4u && dm.index_count == 6u, "CCW draw_mesh quad");
    expect(nearf(dm.uvs[0].x, 0.875f) && nearf(dm.uvs[0].y, 0.75f), "flipped uv0 preserved");
    expect(nearf(dm.uvs[2].x, 0.125f) && nearf(dm.uvs[2].y, 0.25f), "flipped uv2 preserved");
    expect(dm.indices[0] == 0 && dm.indices[1] == 2 && dm.indices[2] == 1 &&
           dm.indices[3] == 0 && dm.indices[4] == 3 && dm.indices[5] == 2,
           "CCW winding preserved");
}

void test_polygon_and_packing_flags() {
    Texture2D tex;
    tex.width = 256;
    tex.height = 256;
    Sprite sp;
    sp.texture = &tex;
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    sp.is_polygon = true;
    expect(!sp.simplify_tight_mesh(64), "polygon sprite rejected");
    expect(sp.simplified_quad == nullptr, "polygon sprite leaves simplified_quad null");
    sp.is_polygon = false;

    // packed=1, packing_mode=0 (tight atlas) -> must reject.
    sp.settings_raw = 1u;
    expect(!sp.simplify_tight_mesh(64), "tight-packed atlas sprite rejected");

    // packed=1, packing_mode=1 (rect atlas), rotation=1 -> must reject.
    sp.settings_raw = 1u | (1u << 1) | (1u << 2);
    expect(!sp.simplify_tight_mesh(64), "rotated atlas sprite rejected");

    // packed=1, packing_mode=1 (rect atlas), rotation=0 -> allowed.
    sp.settings_raw = 1u | (1u << 1);
    expect(sp.simplify_tight_mesh(64), "unrotated rect-packed atlas sprite accepted");
}

void test_missing_texture_and_retire_invalidation() {
    // Missing texture rejected (renderer substitutes opaque white, which would fill perforations).
    {
        Sprite sp;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        expect(!sp.simplify_tight_mesh(64), "missing texture rejected");
    }
    // Zero-sized texture rejected.
    {
        Texture2D tex;
        tex.width = 0;
        tex.height = 256;
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        expect(!sp.simplify_tight_mesh(64), "zero-width texture rejected");
    }
    // Retiring texture invalidates simplified_quad and bumps geo_ver (single forget path).
    {
        auto* tex = new Texture2D();
        tex->width = 256;
        tex->height = 256;
        Sprite sp;
        sp.texture = tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        expect(sp.simplify_tight_mesh(64), "textured sprite simplifies before texture retire");
        const uint32_t ver_before = sp.gpu_geo_.geo_ver;
        radical::retire_object(tex);
        expect(sp.texture == nullptr, "sprite texture cleared on retire");
        expect(sp.simplified_quad == nullptr, "simplified_quad invalidated on texture retire");
        expect(sp.gpu_geo_.geo_ver != ver_before, "geo_ver bumped on texture retire");
        expect(sp.draw_mesh().vertex_count == 81u, "draw_mesh restored to canonical mesh after texture retire");
        radical::flush_graveyard();
    }
    // Batch texture retirement (RenderForgetBatch) also invalidates simplified_quad.
    {
        auto* tex = new Texture2D();
        tex->width = 256;
        tex->height = 256;
        Sprite sp;
        sp.texture = tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        expect(sp.simplify_tight_mesh(64), "textured sprite simplifies before batch retire");
        const uint32_t ver_before = sp.gpu_geo_.geo_ver;
        {
            radical::render::RenderForgetBatch batch(true);
            radical::retire_object(tex);
        }
        expect(sp.texture == nullptr, "sprite texture cleared on batch retire");
        expect(sp.simplified_quad == nullptr, "simplified_quad invalidated on batch retire");
        expect(sp.gpu_geo_.geo_ver != ver_before, "geo_ver bumped on batch retire");
        radical::flush_graveyard();
    }
}

void test_subrect_containment_and_missing_uvs() {
    Texture2D tex;
    tex.width = 512;
    tex.height = 512;
    Sprite sp;
    sp.texture = &tex;
    // Unpacked Multiple-sheet sprite: owned sub-rect is `rect`, while `texture_rect` may be tighter (extrude).
    sp.rect = {128, 128, 128, 128};          // [0.25, 0.50] x [0.25, 0.50]
    sp.texture_rect = {132, 132, 120, 120};  // trimmed opaque core inside rect
    // UVs stay in [0, 1] globally but extend outside rect to 0.75 -> must reject.
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.25f, 0.25f, 0.75f, 0.50f);
    expect(!sp.simplify_tight_mesh(64), "unpacked UV extending outside rect rejected");

    // UVs extending slightly past trimmed texture_rect (e.g. extrude=1) while staying inside rect -> accepted.
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.25f, 0.25f, 0.50f, 0.50f);
    expect(sp.simplify_tight_mesh(64), "unpacked UV inside rect accepted");

    // Rect-packed atlas sprite: owned sub-rect in the atlas is `texture_rect` (not `rect`).
    sp.settings_raw = 1u | (1u << 1);        // packed=1, packing_mode=1 (Rect), rot=0
    sp.rect = {0, 0, 512, 512};              // original un-packed rect (not atlas coords)
    sp.texture_rect = {128, 128, 128, 128};  // [0.25, 0.50] x [0.25, 0.50] in atlas
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.25f, 0.25f, 0.75f, 0.50f);
    expect(!sp.simplify_tight_mesh(64), "rect-packed atlas UV extending outside texture_rect rejected");
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.25f, 0.25f, 0.50f, 0.50f);
    expect(sp.simplify_tight_mesh(64), "rect-packed atlas UV inside texture_rect accepted");
    sp.settings_raw = 0u;

    // Fallback to texture_rect when unpacked rect is empty.
    sp.rect = {0, 0, 0, 0};
    sp.texture_rect = {256, 256, 256, 256};  // [0.5, 1.0] x [0.5, 1.0]
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.25f, 0.50f, 0.75f, 1.0f);
    expect(!sp.simplify_tight_mesh(64), "UV outside texture_rect fallback rejected");
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.50f, 0.50f, 1.0f, 1.0f);
    expect(sp.simplify_tight_mesh(64), "UV inside texture_rect fallback accepted");

    // Missing / constant UVs ({0, 0}) -> rejected.
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.5f, 0.5f, 1.0f, 1.0f);
    for (Vector2& uv : sp.uvs) uv = {0.0f, 0.0f};
    expect(!sp.simplify_tight_mesh(64), "constant {0,0} missing-UV fallback rejected");

    // Pre-clamp nonzero UV span [0.24992, 0.24998] just below lim_u0=0.25 collapses to constant after clamp -> rejected.
    sp.rect = {128, 128, 128, 128};  // [0.25, 0.50] x [0.25, 0.50]
    sp.texture_rect = {0, 0, 0, 0};
    make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.24992f, 0.25f, 0.24998f, 0.50f);
    expect(!sp.simplify_tight_mesh(64), "post-clamp degenerate UV span rejected");

    // Unpacked float-sliced sprites: internal sheet edges must NOT expand past rect (so adjacent
    // contiguous cells can never bleed), while edges already touching a texture boundary (< 1 px
    // from 0 or tex_dim) may use texture_rect up to tex_dim (or +2 px on Clamp-wrapped axes).
    {
        Texture2D sheet;
        sheet.width = 2048;
        sheet.height = 886;
        sheet.wrap_u = 1;  // Clamp
        sheet.wrap_v = 1;
        Sprite fs;
        fs.texture = &sheet;
        // Internal cell whose texture_rect extends +1.16 px into adjacent cell -> rejected.
        fs.rect = {511.8446f, 443.0f, 511.8446f, 443.0f};
        fs.texture_rect = {511.8446f, 459.0429f, 513.0f, 413.8810f};
        make_grid_sprite(fs, 10, 10, -3.0f, 0.2f, 3.4f, 5.7f,
                         511.8446f / 2048.0f, 459.0429f / 886.0f,
                         1024.8446f / 2048.0f, 872.9239f / 886.0f);
        expect(!fs.simplify_tight_mesh(64),
               "internal unpacked sheet cell with texture_rect > rect rejected to prevent neighbour bleed");

        // Edge cell touching texture right boundary (2047.38 on 2048, < 1 px remaining):
        // accepted on Clamp textures, rejected on Repeat textures (which would sample the opposite edge).
        fs.rect = {1535.5338f, 443.0f, 511.8446f, 443.0f};
        fs.texture_rect = {1535.5338f, 459.0429f, 513.0f, 413.8810f};
        sheet.wrap_u = 0;  // Repeat
        make_grid_sprite(fs, 10, 10, -3.0f, 0.2f, 3.4f, 5.7f,
                         1535.5338f / 2048.0f, 459.0429f / 886.0f,
                         2048.5338f / 2048.0f, 872.9239f / 886.0f);
        expect(!fs.simplify_tight_mesh(64), "repeat-wrapped edge cell extruded past texture width rejected");
        sheet.wrap_u = 1;  // Clamp
        make_grid_sprite(fs, 10, 10, -3.0f, 0.2f, 3.4f, 5.7f,
                         1535.5338f / 2048.0f, 459.0429f / 886.0f,
                         2048.5338f / 2048.0f, 872.9239f / 886.0f);
        expect(fs.simplify_tight_mesh(64), "clamped texture-edge cell extruded <=2px past texture width accepted");

        // Full-width texture with sub-pixel rounding at right border (2047.44 -> 2048.0 on Repeat):
        // stays within [0, tw] so safe even on Repeat wrap.
        sheet.wrap_u = 0;
        fs.rect = {0.0f, 0.0f, 2047.44f, 886.0f};
        fs.texture_rect = {0.0f, 0.0f, 2048.0f, 886.0f};
        make_grid_sprite(fs, 10, 10, -3.0f, 0.0f, 3.4f, 5.7f, 0.0f, 0.0f, 1.0f, 1.0f);
        expect(fs.simplify_tight_mesh(64), "texture-edge cell snapping to tex_dim stays inside [0,1] on Repeat");
        sheet.wrap_u = 1;

        // Contiguous integer sprite sheet: 1-pixel overrun into adjacent cell (257/512 vs rect end 256) rejected.
        Texture2D sheet512;
        sheet512.width = 512;
        sheet512.height = 512;
        sheet512.wrap_u = 1;
        sheet512.wrap_v = 1;
        Sprite neighbor;
        neighbor.texture = &sheet512;
        neighbor.rect = {128.0f, 128.0f, 128.0f, 128.0f};
        neighbor.texture_rect = {128.0f, 128.0f, 129.0f, 128.0f};  // +1 px into adjacent cell at x=256
        make_grid_sprite(neighbor, 10, 10, -1.0f, -1.0f, 1.0f, 1.0f,
                         128.0f / 512.0f, 128.0f / 512.0f, 257.0f / 512.0f, 256.0f / 512.0f);
        expect(!neighbor.simplify_tight_mesh(64),
               "contiguous sheet cell with +1px texture_rect overrun into adjacent cell rejected");

        // Corrupt texture_rect far outside texture (>2px pad) still rejects out-of-bounds UVs.
        fs.rect = {1535.5338f, 443.0f, 511.8446f, 443.0f};
        fs.texture_rect = {1535.5338f, 459.0429f, 600.0f, 413.8810f};
        make_grid_sprite(fs, 10, 10, -3.0f, 0.2f, 3.4f, 5.7f,
                         1535.5338f / 2048.0f, 459.0429f / 886.0f,
                         2100.0f / 2048.0f, 872.9239f / 886.0f);
        expect(!fs.simplify_tight_mesh(64), "UVs >2px outside texture width still rejected");
    }
}

void test_geometry_and_winding_rejections() {
    Texture2D tex;
    tex.width = 256;
    tex.height = 256;
    // Non-affine UVs rejected.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        sp.uvs[40].x += 0.05f;
        expect(!sp.simplify_tight_mesh(64), "non-affine UV rejected");
    }
    // Nonzero Z (even tiny 1e-6f) rejected — never silently flattened.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        sp.positions[10].z = 1e-6f;
        expect(!sp.simplify_tight_mesh(64), "nonzero Z=1e-6f rejected");
    }
    // Mixed winding (> 0.1% opposite-sign area) rejected even though net signed area is nonzero.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        std::swap(sp.indices[1], sp.indices[2]);  // 1/127 (~0.79%) CCW while rest CW
        expect(!sp.simplify_tight_mesh(64), "mixed CW/CCW winding rejected");
    }
    // Tiny inverted triangulator corner sliver (< 0.1% of major area, as emitted by Unity's tight mesh extrude) accepted.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        const uint16_t s0 = uint16_t(sp.positions.size());
        sp.positions.push_back({0.0f, 0.0f, 0.0f});
        sp.positions.push_back({0.01f, 0.0f, 0.0f});
        sp.positions.push_back({0.0f, 0.01f, 0.0f});
        sp.uvs.push_back({0.5f, 0.5f});
        sp.uvs.push_back({0.505f, 0.5f});
        sp.uvs.push_back({0.5f, 0.505f});
        // CCW sliver with 2*area = 1e-4 vs major 2*area = 8.0 (ratio 1.25e-5 < 1e-3).
        sp.indices.insert(sp.indices.end(), {s0, uint16_t(s0 + 1), uint16_t(s0 + 2)});
        expect(sp.simplify_tight_mesh(64), "tiny inverted corner sliver (<0.1%) accepted");
        expect(sp.draw_mesh().indices[1] == 1 && sp.draw_mesh().indices[2] == 2, "dominant CW winding preserved");
    }
    // Purely degenerate (zero-area) triangles rejected.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        sp.indices = {0, 0, 1, 2, 2, 3};
        expect(!sp.simplify_tight_mesh(64), "degenerate zero-area mesh rejected");
    }
    // Single zero-area sliver triangle alongside valid uniform-winding triangles is accepted.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 8, 8, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);
        sp.indices.insert(sp.indices.end(), {0, 0, 1});
        expect(sp.simplify_tight_mesh(64), "uniform winding with zero-area sliver accepted");
    }
    // At or below threshold rejected.
    {
        Sprite sp;
        sp.texture = &tex;
        make_grid_sprite(sp, 7, 7, -1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f);  // 64 verts
        expect(!sp.simplify_tight_mesh(64), "64 verts at threshold 64 unchanged");
    }
}

void test_env_parser_boundaries() {
    expect(Sprite::parse_rect_mesh_over(nullptr) == 0u, "null -> 0");
    expect(Sprite::parse_rect_mesh_over("") == 0u, "empty -> 0");
    expect(Sprite::parse_rect_mesh_over("0") == 0u, "0 -> 0");
    expect(Sprite::parse_rect_mesh_over("3") == 0u, "3 -> 0");
    expect(Sprite::parse_rect_mesh_over("4") == 4u, "4 -> 4");
    expect(Sprite::parse_rect_mesh_over("64") == 64u, "64 -> 64");
    expect(Sprite::parse_rect_mesh_over("65536") == 65536u, "65536 -> 65536");
    expect(Sprite::parse_rect_mesh_over("65537") == 0u, "65537 -> 0");
    expect(Sprite::parse_rect_mesh_over("-1") == 0u, "-1 -> 0");
    expect(Sprite::parse_rect_mesh_over("+64") == 0u, "+64 -> 0");
    expect(Sprite::parse_rect_mesh_over(" 64") == 0u, "leading space -> 0");
    expect(Sprite::parse_rect_mesh_over("64 ") == 0u, "trailing space -> 0");
    expect(Sprite::parse_rect_mesh_over("64abc") == 0u, "trailing alpha -> 0");
    expect(Sprite::parse_rect_mesh_over("999999999999999999999") == 0u, "huge overflow -> 0");
}

}  // namespace

int main() {
    test_canonical_preserved_and_perforated_cw_simplified();
    test_ccw_and_flipped_uvs();
    test_polygon_and_packing_flags();
    test_missing_texture_and_retire_invalidation();
    test_subrect_containment_and_missing_uvs();
    test_geometry_and_winding_rejections();
    test_env_parser_boundaries();
    if (g_fails != 0) {
        std::fprintf(stderr, "sprite_rect_mesh_test: %d failures\n", g_fails);
        return 1;
    }
    std::printf("sprite_rect_mesh_test: OK\n");
    return 0;
}

// Sprite -> external SpriteAtlas -> local and external textures, with overlapping path IDs,
// plus tight-mesh and fallback-quad UV reconstruction under SpritePackingRotation.
#include <cmath>
#include <cstring>

#include "assets/assets.h"
#include "render/sprite.h"
#include "serialize/asset_db.h"
#include "serialized_fixture.h"
#include "test_assert.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::test::serialized;
using radical::test::expect;

namespace {
using Bytes = std::vector<uint8_t>;
constexpr int32_t atlas_id = 687078895;
constexpr int64_t local_id = -0x1234567800000042LL;

void push_f32(Bytes& out, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    push_le32(out, u);
}

bool nearf(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) <= eps; }

Bytes schema() {
    std::vector<NodeSpec> sprite = {
        {0, "Sprite", "Base", -1, 0},
        {1, "Rectf", "m_Rect", 16, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "width", 4, 0}, {2, "float", "height", 4, 0},
        {1, "float", "m_PixelsToUnits", 4, 0},
        {1, "Vector2f", "m_Pivot", 8, 0}, {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0},
    };
    std::vector<NodeSpec> atlas = {
        {0, "SpriteAtlas", "Base", -1, 0}, {1, "map", "m_RenderDataMap", -1, 0},
        {2, "Array", "Array", -1, 0}, {3, "int", "size", 4, 0}, {3, "pair", "data", -1, 0},
    };
    const std::vector<NodeSpec> tex = {
        {0, "Texture2D", "Base", -1, 0}, {1, "int", "m_Width", 4, 0}, {1, "int", "m_Height", 4, 0},
    };
    for (bool packed : {false, true}) {
        auto& nodes = packed ? atlas : sprite;
        const int depth = packed ? 4 : 1;
        auto node = [&](int level, const char* type, const char* name, int size = -1, uint32_t flags = 0) {
            nodes.push_back({uint8_t(depth + level), type, name, size, flags});
        };
        auto pptr = [&](int level, const char* name) {
            node(level, "PPtr", name, 12);
            node(level + 1, "int", "m_FileID", 4);
            node(level + 1, "SInt64", "m_PathID", 8);
        };
        node(0, "pair", packed ? "first" : "m_RenderDataKey");
        node(1, "GUID", "first", 16);
        for (auto name : {"data[0]", "data[1]", "data[2]", "data[3]"}) node(2, "unsigned int", name, 4);
        node(1, "SInt64", "second", 8);
        if (!packed) pptr(0, "m_SpriteAtlas");
        node(0, packed ? "SpriteAtlasData" : "SpriteRenderData", packed ? "second" : "m_RD");
        pptr(1, "texture");
        pptr(1, "alphaTexture");
        node(1, "vector", "secondaryTextures");
        node(2, "Array", "Array");
        node(3, "int", "size", 4);
        node(3, "SecondarySpriteTexture", "data");
        pptr(4, "texture");
        node(4, "string", "name");
        node(5, "Array", "Array", -1, 0x4000);
        node(6, "int", "size", 4);
        node(6, "char", "data", 1);
        node(1, "Rectf", "textureRect", 16);
        for (auto f : {"x", "y", "width", "height"}) node(2, "float", f, 4);
        node(1, "unsigned int", "settingsRaw", 4);
        node(1, "Vector4f", "uvTransform", 16);
        for (auto f : {"x", "y", "z", "w"}) node(2, "float", f, 4);
        if (!packed) {
            node(1, "vector", "m_IndexBuffer");
            node(2, "Array", "Array", -1, 0x4000);
            node(3, "int", "size", 4);
            node(3, "UInt8", "data", 1);
            node(1, "VertexData", "m_VertexData");
            node(2, "unsigned int", "m_VertexCount", 4);
            node(2, "vector", "m_Channels");
            node(3, "Array", "Array");
            node(4, "int", "size", 4);
            node(4, "ChannelInfo", "data", 4);
            for (auto f : {"stream", "offset", "format", "dimension"}) node(5, "UInt8", f, 1);
            node(2, "TypelessData", "m_DataSize");
            node(3, "Array", "Array", -1, 0x4000);
            node(4, "int", "size", 4);
            node(4, "UInt8", "data", 1);
        }
    }
    return build_schema({{28, "Texture2D", &tex}, {213, "Sprite", &sprite}, {atlas_id, "SpriteAtlas", &atlas}});
}

void key(Bytes& out, uint32_t last, int64_t id) {
    for (uint32_t v : {1u, 2u, 3u, last}) push_le32(out, v);
    push_le64(out, uint64_t(id));
}

void ref(Bytes& out, int file, int path) {
    push_le32(out, file);
    push_le64(out, path);
}

void push_rect(Bytes& out, Rect r) {
    push_f32(out, r.x);
    push_f32(out, r.y);
    push_f32(out, r.width);
    push_f32(out, r.height);
}

void push_vec4(Bytes& out, Vector4 v) {
    push_f32(out, v.x);
    push_f32(out, v.y);
    push_f32(out, v.z);
    push_f32(out, v.w);
}

Bytes sprite(int texture, int64_t id = local_id, int atlas = 10,
             Rect rect = {0, 0, 64, 32}, float ppu = 100.0f, Vector2 pivot = {0.5f, 0.5f},
             const std::vector<Vector3>& verts = {}, const std::vector<uint16_t>& tris = {}) {
    Bytes out;
    push_rect(out, rect);
    push_f32(out, ppu);
    push_f32(out, pivot.x);
    push_f32(out, pivot.y);
    key(out, 4, id);
    ref(out, 1, atlas);
    ref(out, 0, texture);
    ref(out, 0, 2);
    push_le32(out, 0);                        // secondaryTextures
    push_rect(out, {0, 0, 0, 0});             // textureRect
    push_le32(out, 0);                        // settingsRaw
    push_vec4(out, {0, 0, 0, 0});             // uvTransform
    // m_IndexBuffer (bytes, 4-byte aligned)
    push_le32(out, uint32_t(tris.size() * 2));
    for (uint16_t idx : tris) push_le16(out, idx);
    while (out.size() % 4) out.push_back(0);
    // m_VertexData: channel 0 = float3 position (stream 0), channel 4 = all-zero float2 UV (stream 1)
    push_le32(out, uint32_t(verts.size()));
    if (!verts.empty()) {
        push_le32(out, 5);  // 5 channels (0..4)
        // ch 0: stream 0, offset 0, format 0 (float32), dim 3
        out.insert(out.end(), {0, 0, 0, 3});
        // ch 1..3: unused
        for (int c = 1; c <= 3; ++c) out.insert(out.end(), {0, 0, 0, 0});
        // ch 4: stream 1, offset 0, format 0 (float32), dim 2 (empty/zero UV stream as in SpriteAtlas sprites)
        out.insert(out.end(), {1, 0, 0, 2});
        Bytes vbuf;
        for (const Vector3& p : verts) {
            push_f32(vbuf, p.x);
            push_f32(vbuf, p.y);
            push_f32(vbuf, p.z);
        }
        while (vbuf.size() % 16) vbuf.push_back(0);
        vbuf.resize(vbuf.size() + verts.size() * 8, 0);  // zero UV stream
        push_le32(out, uint32_t(vbuf.size()));
        out.insert(out.end(), vbuf.begin(), vbuf.end());
        while (out.size() % 4) out.push_back(0);
    } else {
        push_le32(out, 0);  // 0 channels
        push_le32(out, 0);  // 0 data bytes
    }
    return out;
}

Bytes atlas() {
    Bytes out;
    push_le32(out, 8);  // 3 existing resolution entries + 5 packingRotation entries (rot 0..4)
    auto entry = [&](uint32_t last, int64_t id, int texture, uint32_t sr, Rect tr, Vector4 uvt) {
        key(out, last, id);
        ref(out, 0, texture);
        ref(out, 0, 2);
        push_le32(out, 1);
        ref(out, 1, 1);
        push_unity_str(out, "_Normal");
        push_rect(out, tr);
        push_le32(out, sr);
        push_vec4(out, uvt);
    };
    entry(5, local_id, 2, 3 | (4 << 2), {0, 0, 32, 64}, {100, 16, 100, 32});
    entry(4, local_id + (1LL << 32), 2, 3 | (4 << 2), {0, 0, 32, 64}, {100, 16, 100, 32});
    entry(4, local_id, 1, 3 | (4 << 2), {0, 0, 32, 64}, {100, 16, 100, 32});
    // 5 tight-packed asymmetric sprites on 512x256 texture (path_id 3 in atlas.assets), rot = 0..4.
    // Sprite rect = 100x200, ppu = 100, pivot = (0.2, 0.75) -> pivot_px = (20, 150).
    // Trimmed opaque region in sprite pixel space = [10..70] x [20..180] (trim_w=60, trim_h=160).
    // Atlas placement at tr.xy = (120.5, 40.25); unrotated uvTransform = (100, 130.5, 100, 170.25).
    for (uint32_t rot = 0; rot <= 4; ++rot) {
        const Rect tr = (rot == 4) ? Rect{120.5f, 40.25f, 160.0f, 60.0f} : Rect{120.5f, 40.25f, 60.0f, 160.0f};
        entry(4, local_id + 100 + int64_t(rot), 3, 1u | (rot << 2), tr, {100.0f, 130.5f, 100.0f, 170.25f});
    }
    return out;
}
}  // namespace

RADICAL_TEST_MAIN() {
    test::TempDir tmp("radical_sprite_atlas_");
    auto root = tmp.path();
    Bytes tex;
    push_le32(tex, 64);
    push_le32(tex, 32);
    Bytes atlas_tex;
    push_le32(atlas_tex, 512);
    push_le32(atlas_tex, 256);

    // Asymmetric non-center-pivot tight mesh vertices (pixel space [10..70] x [20..180], pivot=(20,150), ppu=100):
    const std::vector<Vector2> px_verts = {
        {10.0f, 20.0f},   // BL -> local (-0.1, -1.3)
        {10.0f, 180.0f},  // TL -> local (-0.1, +0.3)
        {70.0f, 180.0f},  // TR -> local (+0.5, +0.3)
        {70.0f, 20.0f},   // BR -> local (+0.5, -1.3)
        {25.0f, 140.0f},  // interior -> local (+0.05, -0.1)
    };
    std::vector<Vector3> local_verts;
    for (const Vector2& p : px_verts) local_verts.push_back({(p.x - 20.0f) / 100.0f, (p.y - 150.0f) / 100.0f, 0.0f});
    const std::vector<uint16_t> tris = {0, 1, 2, 0, 2, 3, 0, 4, 2};

    std::vector<ObjSpec> sprite_objs = {
        {1, 28, tex}, {2, 28, tex}, {11, 213, sprite(1)}, {12, 213, sprite(0)},
        {13, 213, sprite(0, local_id + 1)}, {14, 213, sprite(0, local_id, 1)}, {15, 213, sprite(0)},
    };
    for (int rot = 0; rot <= 4; ++rot) {
        sprite_objs.push_back({20 + rot, 213,
                               sprite(0, local_id + 100 + rot, 10, {0, 0, 100, 200}, 100.0f, {0.2f, 0.75f},
                                      local_verts, tris)});
        // Matching sprite with empty vertex data to exercise load_sprite -> build_fallback_quad with pack_rot.
        sprite_objs.push_back({30 + rot, 213,
                               sprite(0, local_id + 100 + rot, 10, {0, 0, 100, 200}, 100.0f, {0.2f, 0.75f})});
    }

    write_file(root / "6000.3.23f1.bin", schema());
    write_file(root / "globalgamemanagers", build_serialized_file({}));
    write_file(root / "sprites.assets", build_serialized_file(sprite_objs, {"atlas.assets"}));
    write_file(root / "atlas.assets", build_serialized_file({
        {1, 28, tex}, {2, 28, tex}, {3, 28, atlas_tex}, {10, atlas_id, atlas()},
    }, {"secondary.assets"}));
    write_file(root / "secondary.assets", build_serialized_file({{1, 28, tex}}));
    expect(assets::open(root.string(), root.string()), "open synthetic data");
    auto& db = assets::db();
    auto* file = db.file("sprites.assets");
    auto load = [&](int path) { return fast_object_cast<render::Sprite>(assets::load(db.find(file, path))); };
    auto* direct = load(11);
    expect(direct && direct->texture && direct->texture->source.file == file && !direct->is_packed() &&
               !db.external_if_open(file, 1), "direct texture takes precedence without opening the atlas");
    auto* packed = load(12);
    auto* page = db.file("atlas.assets");
    expect(packed && packed->texture && packed->texture->source.file == page && packed->texture->source.path_id == 1 &&
               packed->is_packed() && packed->packing_rotation() == 4, "exact GUID and signed 64-bit ID select page");
    expect(packed && packed->alpha_texture && packed->alpha_texture->source.file == page &&
               packed->alpha_texture->source.path_id == 2, "split alpha uses atlas file");
    expect(packed && packed->secondary_textures.size() == 1 && packed->secondary_textures[0].name == "_Normal" &&
               packed->secondary_textures[0].texture->source.file == db.file("secondary.assets"),
           "secondary texture follows the atlas external table");
    for (int path : {13, 14}) {
        auto* missing = load(path);
        expect(missing && !missing->texture && !missing->is_packed() && missing->alpha_texture &&
                   missing->alpha_texture->source.file == file, "missing key or wrong atlas class retains sprite data");
    }

    // Verify load_sprite tight-mesh UV reconstruction and override_geometry parity for pack_rot 0..4.
    for (int rot = 0; rot <= 4; ++rot) {
        auto* sp = load(20 + rot);
        expect(sp && sp->texture && sp->texture->width == 512 && sp->texture->height == 256 &&
                   sp->packing_rotation() == rot && sp->uvs.size() == px_verts.size(),
               "tight atlas sprite loads with expected rotation and vertex count");
        if (!sp) continue;
        const Rect& tr = sp->texture_rect;
        const float u_lo = tr.x / 512.0f, u_hi = (tr.x + tr.width) / 512.0f;
        const float v_lo = tr.y / 256.0f, v_hi = (tr.y + tr.height) / 256.0f;
        const std::vector<Vector2> loaded_uvs = sp->uvs;
        for (size_t i = 0; i < px_verts.size(); ++i) {
            const float du = px_verts[i].x - 10.0f;
            const float dv = px_verts[i].y - 20.0f;
            float eu = 120.5f + du, ev = 40.25f + dv;
            if (rot == 1) eu = 120.5f + 60.0f - du;
            else if (rot == 2) ev = 40.25f + 160.0f - dv;
            else if (rot == 3) { eu = 120.5f + 60.0f - du; ev = 40.25f + 160.0f - dv; }
            else if (rot == 4) { eu = 120.5f + dv; ev = 40.25f + 60.0f - du; }
            expect(nearf(loaded_uvs[i].x, eu / 512.0f) && nearf(loaded_uvs[i].y, ev / 256.0f),
                   "load_sprite reconstructs exact rotated UV around texture_rect");
            expect(loaded_uvs[i].x >= u_lo - 1e-6f && loaded_uvs[i].x <= u_hi + 1e-6f &&
                       loaded_uvs[i].y >= v_lo - 1e-6f && loaded_uvs[i].y <= v_hi + 1e-6f,
                   "load_sprite UV stays strictly within texture_rect");
        }
        expect(sp->override_geometry(px_verts.data(), px_verts.size(), tris.data(), tris.size()),
               "override_geometry succeeds on loaded rotated atlas sprite");
        for (size_t i = 0; i < px_verts.size(); ++i) {
            expect(nearf(sp->uvs[i].x, loaded_uvs[i].x, 1e-6f) && nearf(sp->uvs[i].y, loaded_uvs[i].y, 1e-6f),
                   "override_geometry matches load_sprite UVs identically");
        }

        // Fallback quad loaded from empty vertex data also respects packing_rotation().
        auto* fb = load(30 + rot);
        expect(fb && fb->uvs.size() == 4, "fallback quad sprite loads 4 UVs");
        if (fb) {
            const Vector2 exp_fb[5][4] = {
                {{u_lo, v_lo}, {u_lo, v_hi}, {u_hi, v_hi}, {u_hi, v_lo}},
                {{u_hi, v_lo}, {u_hi, v_hi}, {u_lo, v_hi}, {u_lo, v_lo}},
                {{u_lo, v_hi}, {u_lo, v_lo}, {u_hi, v_lo}, {u_hi, v_hi}},
                {{u_hi, v_hi}, {u_hi, v_lo}, {u_lo, v_lo}, {u_lo, v_hi}},
                {{u_lo, v_hi}, {u_hi, v_hi}, {u_hi, v_lo}, {u_lo, v_lo}},
            };
            for (size_t c = 0; c < 4; ++c) {
                expect(nearf(fb->uvs[c].x, exp_fb[rot][c].x) && nearf(fb->uvs[c].y, exp_fb[rot][c].y),
                       "load_sprite fallback quad applies packing_rotation");
            }
        }
    }

    const size_t cached = db.memory_stats().cached_objects;
    db.release_object_table(page);
    expect(db.memory_stats().cached_objects + 1 == cached, "file table release evicts the decoded atlas");
    expect(page && page->ensure_object_table(), "reload atlas object table");
    auto* again = load(15);
    expect(again && packed && again->texture == packed->texture && db.memory_stats().cached_objects == cached,
           "another sprite reloads atlas data after eviction");
    return test::summary("sprite_atlas");
}

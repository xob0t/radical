// Unit tests for the CPU-transform SpriteRenderer dynamic batcher (runtime/render/sprite.cpp):
// - matching sprites share the same SpriteBatchKey;
// - main/alpha texture changes produce distinct batch keys (breaking a batch);
// - SpriteMask interaction (VisibleInsideMask / VisibleOutsideMask) rejects batching (ok == false);
// - non-axis-aligned transforms and non-empty MaterialPropertyBlocks reject batching;
// - single-axis flip (flipX XOR flipY) swaps triangle winding indices (i0, i2, i1) and negates the flipped axis,
//   while dual-axis flip (flipX && flipY) keeps the original winding and negates both axes.
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <tuple>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/dxbc_scan.h"
#include "render/geometry_pool.h"
#include "render/lighting.h"
#include "render/line.h"
#include "render/material.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "scripting/icalls.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;

Sprite* make_quad_sprite(Texture2D* tex, Texture2D* alpha_tex = nullptr) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->alpha_texture = alpha_tex;
    sp->positions = {
        {-1.0f, -2.0f, 0.0f},
        { 1.0f, -2.0f, 0.0f},
        { 1.0f,  2.0f, 0.0f},
        {-1.0f,  2.0f, 0.0f},
    };
    sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    return sp;
}

SpriteRenderer* make_sprite_renderer(GameObject* go, Sprite* sp, Material* mat) {
    auto* sr = new SpriteRenderer();
    go->add_component(sr);
    sr->sprite = sp;
    sr->set_shared_material(0, mat);
    sr->enabled = true;
    return sr;
}

struct CountingBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

// Two-slot fixed-address allocator for ring-size buffers so a test can deterministically trigger
// ABA pointer reuse (bufA -> bufB -> bufA) in the same frame.
struct RecycledRingBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;

    static void* operator new(size_t sz) {
        if (sz <= sizeof(slot_storage_[0])) {
            for (int i = 0; i < 2; ++i) {
                if (!slot_in_use_[i]) {
                    slot_in_use_[i] = true;
                    return slot_storage_[i];
                }
            }
        }
        return ::operator new(sz);
    }
    static void operator delete(void* p) noexcept {
        for (int i = 0; i < 2; ++i) {
            if (p == slot_storage_[i]) {
                slot_in_use_[i] = false;
                return;
            }
        }
        ::operator delete(p);
    }

private:
    alignas(std::max_align_t) static inline unsigned char slot_storage_[2][256];
    static inline bool slot_in_use_[2] = {false, false};
};

struct CountingDevice final : gfx::Device {
    int write_buffer_calls = 0;
    int create_buffer_calls = 0;
    size_t max_created_dedicated_vb = 0;
    int draw_calls = 0;
    uint64_t last_ps_cb0_version = 0;
    int fail_create_buffer_at = 0;
    int fail_write_buffer_at = 0;
    bool fences_complete = true;
    bool supports_grabs = false;
    bool recycle_large_vertex_ring = false;
    std::vector<uint8_t> last_vs_cb0;
    std::vector<uint8_t> last_ps_cb0;
    gfx::Texture* last_ps_tex[4] = {};
    std::vector<gfx::Texture*> drawn_ps_tex0;
    gfx::PipelineState last_state{};
    gfx::VertexStream last_stream1{};
    int last_stream_count = 0;
    int last_attrib_count = 0;
    uint8_t last_present_semantics = 0;
    std::vector<gfx::VertexAttrib> last_attribs;
    uint32_t last_stream0_stride = 0;
    gfx::Buffer* last_stream0_buf = nullptr;
    uint32_t last_stream0_offset = 0;
    gfx::Buffer* last_ib = nullptr;
    uint32_t last_first_index = 0;
    uint32_t last_index_count = 0;
    std::vector<gfx::ProgramInput> next_vs_inputs;

    bool grabs() const override { return supports_grabs; }

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        if (gfx::take_injected_texture_failure()) return nullptr;
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        if (fail_create_buffer_at > 0 && --fail_create_buffer_at == 0) return nullptr;
        ++create_buffer_calls;
        if (kind == gfx::BufferKind::Vertex && usage == gfx::BufferUsage::Static && size > (256u << 10) &&
            size < (1u << 20)) {
            if (size > max_created_dedicated_vb) max_created_dedicated_vb = size;
        }
        const size_t aligned = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        if (recycle_large_vertex_ring && kind == gfx::BufferKind::Vertex && aligned >= (1u << 20)) {
            auto b = std::make_unique<RecycledRingBuffer>();
            b->kind = kind;
            b->usage = usage;
            b->size = aligned;
            b->data.assign(b->size, 0);
            if (data && size) std::memcpy(b->data.data(), data, size);
            return b;
        }
        auto b = std::make_unique<CountingBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = aligned;
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        if (auto* r = dynamic_cast<RecycledRingBuffer*>(buf)) {
            std::memcpy(r->data.data(), data, size);
            return true;
        }
        auto* b = static_cast<CountingBuffer*>(buf);
        std::memcpy(b->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (fail_write_buffer_at > 0 && --fail_write_buffer_at == 0) return false;
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        ++write_buffer_calls;
        if (auto* r = dynamic_cast<RecycledRingBuffer*>(buf)) {
            std::memcpy(r->data.data() + offset, data, size);
            return true;
        }
        auto* b = static_cast<CountingBuffer*>(buf);
        std::memcpy(b->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return fences_complete; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        if (stage == gfx::Stage::Vertex && !next_vs_inputs.empty()) p->inputs = next_vs_inputs;
        return p;
    }
    uint64_t mock_stencil_discard_epoch = 0;
    int discard_stencil_after_draw = -1;
    bool discard_on_every_stencil_write = false;
    bool reject_stencil_clear_draws = false;
    int stencil_clear_draws = 0;
    int stencil_test_draws = 0;
    uint8_t stencil_clear_write_mask_or = 0;
    gfx::Program* reject_ps_once = nullptr;
    gfx::Program* reject_clear_ps = nullptr;
    std::vector<gfx::Program*> stencil_clear_ps;
    uint64_t stencil_discard_epoch() const override { return mock_stencil_discard_epoch; }
    bool draw_checked(const gfx::DrawCall& c) override {
        if (reject_ps_once && c.ps == reject_ps_once) {
            reject_ps_once = nullptr;
            return false;
        }
        if (reject_stencil_clear_draws && c.state.stencil.enabled && c.state.stencil.front.pass == 1) {
            return false;
        }
        if (reject_clear_ps && c.ps == reject_clear_ps && c.state.stencil.enabled && c.state.stencil.front.pass == 1) {
            return false;
        }
        draw(c);
        return true;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (slot == 0 && data && size) {
            const auto* bytes = static_cast<const uint8_t*>(data);
            if (stage == gfx::Stage::Vertex) last_vs_cb0.assign(bytes, bytes + size);
            else if (stage == gfx::Stage::Fragment) {
                last_ps_cb0_version = 0;
                last_ps_cb0.assign(bytes, bytes + size);
            }
        }
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size,
                                 uint64_t version) override {
        set_constants(stage, slot, data, size);
        if (stage == gfx::Stage::Fragment && slot == 0) last_ps_cb0_version = version;
    }
    void set_texture(gfx::Stage stage, int slot, gfx::Texture* tex) override {
        if (stage == gfx::Stage::Fragment && slot >= 0 && slot < 4) last_ps_tex[slot] = tex;
    }
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        ++draw_calls;
        last_ib = c.index_buffer;
        last_first_index = c.first_index;
        last_index_count = c.index_count;
        last_state = c.state;
        last_stream1 = c.stream_count > 1 ? c.streams[1] : gfx::VertexStream{};
        last_stream_count = c.stream_count;
        last_attrib_count = c.attrib_count;
        last_present_semantics = c.present_semantics;
        last_attribs.assign(c.attribs, c.attribs + std::max(0, c.attrib_count));
        last_stream0_stride = c.stream_count > 0 ? c.streams[0].stride : 0;
        last_stream0_buf = c.stream_count > 0 ? c.streams[0].buffer : nullptr;
        last_stream0_offset = c.stream_count > 0 ? c.streams[0].offset : 0;
        last_index_count = c.index_count;
        drawn_ps_tex0.push_back(last_ps_tex[0]);
        if (c.state.stencil.enabled) {
            if (c.state.stencil.write_mask != 0 && c.state.stencil.front.pass == 1) {
                ++stencil_clear_draws;
                stencil_clear_write_mask_or |= c.state.stencil.write_mask;
                stencil_clear_ps.push_back(c.ps);
            } else if (c.state.stencil.write_mask == 0) {
                ++stencil_test_draws;
            }
        }
        if (discard_stencil_after_draw > 0 && draw_calls == discard_stencil_after_draw) {
            ++mock_stencil_discard_epoch;
        } else if (discard_on_every_stencil_write && c.state.stencil.enabled && c.state.stencil.write_mask != 0 &&
                   c.state.stencil.front.pass == 2) {
            ++mock_stencil_discard_epoch;
        }
    }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

bool keys_match(const SpriteBatchKey& a, const SpriteBatchKey& b) {
    return a.ok && b.ok && a.mat == b.mat && a.main_tex == b.main_tex && a.alpha_tex == b.alpha_tex;
}

Texture2D* make_1x1_rgba_texture(uint8_t r) {
    auto* t = new Texture2D();
    t->width = 1;
    t->height = 1;
    t->texture_format = 4;  // RGBA32
    t->pixels = {r, 255, 255, 255};
    t->dirty = true;
    return t;
}

bool read_last_vs_world_xy(const CountingDevice& dev, float& out_x, float& out_y) {
    if (dev.last_vs_cb0.size() < 64) return false;
    float m[16] = {};
    std::memcpy(m, dev.last_vs_cb0.data(), 64);
    out_x = m[12];
    out_y = m[13];
    return true;
}

}  // namespace

RADICAL_TEST_MAIN() {
    auto* tex_a = make_1x1_rgba_texture(10);
    auto* tex_b = make_1x1_rgba_texture(20);
    auto* alpha_a = make_1x1_rgba_texture(30);

    auto* shader = new Shader();
    shader->data = std::make_shared<ShaderData>();
    auto* mat_a = new Material();
    mat_a->shader = shader;
    auto* mat_b = new Material();
    mat_b->shader = shader;

    auto* sp_a1 = make_quad_sprite(tex_a);
    auto* sp_a2 = make_quad_sprite(tex_a);
    auto* sp_b = make_quad_sprite(tex_b);
    auto* sp_alpha = make_quad_sprite(tex_a, alpha_a);

    auto* go1 = new GameObject();
    auto* go2 = new GameObject();
    auto* sr1 = make_sprite_renderer(go1, sp_a1, mat_a);
    auto* sr2 = make_sprite_renderer(go2, sp_a2, mat_a);

    const Matrix4 id = Matrix4::identity();

    // 1. Compatible consecutive sprites produce matching batch keys.
    {
        const SpriteBatchKey k1 = sprite_batch_key(sr1, id);
        const SpriteBatchKey k2 = sprite_batch_key(sr2, id);
        expect(k1.ok && k2.ok, "compatible plain sprites are batchable");
        expect(keys_match(k1, k2), "same material and texture share the same SpriteBatchKey");
    }

    // 2. Break on texture change (main_tex and alpha_tex) and material change.
    {
        sr2->sprite = sp_b;
        const SpriteBatchKey k1 = sprite_batch_key(sr1, id);
        const SpriteBatchKey k2 = sprite_batch_key(sr2, id);
        expect(k1.ok && k2.ok && k1.main_tex == tex_a && k2.main_tex == tex_b,
               "different main texture resolves distinct main_tex pointers");
        expect(!keys_match(k1, k2), "batch breaks on main texture change");

        sr2->sprite = sp_alpha;
        const SpriteBatchKey k_alpha = sprite_batch_key(sr2, id);
        expect(k_alpha.ok && k_alpha.alpha_tex == alpha_a && !keys_match(k1, k_alpha),
               "batch breaks on external alpha texture change");

        sr2->sprite = sp_a2;
        sr2->set_shared_material(0, mat_b);
        const SpriteBatchKey k_mat = sprite_batch_key(sr2, id);
        expect(k_mat.ok && !keys_match(k1, k_mat), "batch breaks on material change");
        sr2->set_shared_material(0, mat_a);
    }

    // 3. Break on SpriteMask interaction (VisibleInsideMask = 1, VisibleOutsideMask = 2).
    {
        sr2->mask_interaction = 1;
        expect(!sprite_batch_key(sr2, id).ok, "VisibleInsideMask (mask_interaction=1) breaks sprite batching");
        sr2->mask_interaction = 2;
        expect(!sprite_batch_key(sr2, id).ok, "VisibleOutsideMask (mask_interaction=2) breaks sprite batching");
        sr2->mask_interaction = 0;
        expect(sprite_batch_key(sr2, id).ok, "mask_interaction=0 restores batchability");
    }

    // 4. Rotated affine transforms, perspective/non-finite rejection, extended toggle, and MaterialPropertyBlock.
    {
        Matrix4 rot = Matrix4::identity();
        rot.at(0, 0) = 0.0f;
        rot.at(0, 1) = -1.0f;
        rot.at(1, 0) = 1.0f;
        rot.at(1, 1) = 0.0f;
        expect(sprite_batch_key(sr2, rot).ok, "rotated affine matrix accepted when extended sprite batching is on");

        Matrix4 persp = Matrix4::identity();
        persp.at(3, 0) = 0.1f;
        expect(!sprite_batch_key(sr2, persp).ok, "perspective matrix (bottom row != 0 0 0 1) rejects sprite batching");

        Matrix4 nonfin = Matrix4::identity();
        nonfin.at(0, 1) = std::numeric_limits<float>::quiet_NaN();
        expect(!sprite_batch_key(sr2, nonfin).ok, "non-finite off-diagonal matrix rejects sprite batching");

        set_sprite_extended_batch_for_test(0);
        expect(!sprite_batch_key(sr2, rot).ok, "rotated matrix rejected when RADICAL_SPRITE_BATCH_EXTENDED=0");
        expect(sprite_batch_key(sr2, id).ok, "axis-aligned matrix still accepted when RADICAL_SPRITE_BATCH_EXTENDED=0");
        set_sprite_extended_batch_for_test(-1);

        sr2->edit_property_block().set_float(property_id("_Custom"), 1.0f);
        expect(!sprite_batch_key(sr2, id).ok, "non-empty MaterialPropertyBlock rejects sprite batching");
        sr2->clear_property_block();
        expect(sprite_batch_key(sr2, id).ok, "cleared MaterialPropertyBlock restores batchability");
    }

    // 5. Index swap for single-axis flip (flipX XOR flipY) and vertex transform / base offset accumulation.
    {
        std::vector<Vector3> pos;
        std::vector<Vector2> uv;
        std::vector<Color> col;
        std::vector<uint16_t> idx;

        Matrix4 xform = Matrix4::identity();
        xform.at(0, 0) = 2.0f;
        xform.at(1, 1) = 3.0f;
        xform.at(0, 3) = 10.0f;
        xform.at(1, 3) = 20.0f;

        // Sprite 0: unflipped (base = 0) -> winding preserved (0, 1, 2, 0, 2, 3).
        sr1->flip_x = false;
        sr1->flip_y = false;
        const Color saved_tint = sr1->color;
        sr1->color = {0.49f / 255, 1.5f / 255, 2.51f / 255, 2};
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append unflipped sprite succeeds");
        expect(col.size() == 4 && col.front().a == 1 && col.back().a == 1 && sr1->color.a == 2,
               "batch assembly bounds vertex alpha without changing renderer alpha");
        expect(col.size() == 4 && col[0].r == 0 && col[0].g == 2.0f / 255 && col[0].b == 3.0f / 255,
               "sprite vertex channels round to the nearest byte with ties up");
        sr1->color = saved_tint;
        expect_eq(pos.size(), size_t(4), "unflipped sprite appends 4 vertices");
        expect_near(pos[0].x, 8.0f, 1e-6f, "unflipped v0.x = -1 * 2 + 10 = 8");
        expect_near(pos[0].y, 14.0f, 1e-6f, "unflipped v0.y = -2 * 3 + 20 = 14");
        const std::vector<uint16_t> want_unflipped = {0, 1, 2, 0, 2, 3};
        expect(idx == want_unflipped, "unflipped sprite keeps original triangle winding (0,1,2, 0,2,3)");

        // Sprite 1: flipX only (base = 4) -> X negated AND winding swapped (4,6,5, 4,7,6).
        sr1->flip_x = true;
        sr1->flip_y = false;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append flipX sprite succeeds");
        expect_near(pos[4].x, 12.0f, 1e-6f, "flipX v0.x = +1 * 2 + 10 = 12");
        expect_near(pos[4].y, 14.0f, 1e-6f, "flipX v0.y unchanged = 14");
        const std::vector<uint16_t> got_fx(idx.begin() + 6, idx.begin() + 12);
        const std::vector<uint16_t> want_fx = {4, 6, 5, 4, 7, 6};
        expect(got_fx == want_fx, "single-axis flipX swaps triangle winding (i0, i2, i1)");

        // Sprite 2: flipY only (base = 8) -> Y negated AND winding swapped (8,10,9, 8,11,10).
        sr1->flip_x = false;
        sr1->flip_y = true;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append flipY sprite succeeds");
        expect_near(pos[8].x, 8.0f, 1e-6f, "flipY v0.x unchanged = 8");
        expect_near(pos[8].y, 26.0f, 1e-6f, "flipY v0.y = +2 * 3 + 20 = 26");
        const std::vector<uint16_t> got_fy(idx.begin() + 12, idx.begin() + 18);
        const std::vector<uint16_t> want_fy = {8, 10, 9, 8, 11, 10};
        expect(got_fy == want_fy, "single-axis flipY swaps triangle winding (i0, i2, i1)");

        // Sprite 3: both flipX && flipY (base = 12) -> both negated, winding NOT swapped (12,13,14, 12,14,15).
        sr1->flip_x = true;
        sr1->flip_y = true;
        expect(append_sprite_to_batch(sr1, xform, pos, uv, col, idx), "append flipX+flipY sprite succeeds");
        expect_near(pos[12].x, 12.0f, 1e-6f, "flipX+flipY v0.x = 12");
        expect_near(pos[12].y, 26.0f, 1e-6f, "flipX+flipY v0.y = 26");
        const std::vector<uint16_t> got_fxy(idx.begin() + 18, idx.begin() + 24);
        const std::vector<uint16_t> want_fxy = {12, 13, 14, 12, 14, 15};
        expect(got_fxy == want_fxy, "dual-axis flipX+flipY preserves triangle winding (i0, i1, i2)");
    }

    // 6. Static Sprite GPU geometry cache, constant color ring dedup, and Material keyword versioning.
    {
        CountingDevice dev;
        set_device_for_test(&dev);

        auto* sp = make_quad_sprite(tex_a);
        const size_t vspans0 = geometry::stats(gfx::BufferKind::Vertex).spans;
        const size_t ispans0 = geometry::stats(gfx::BufferKind::Index).spans;
        gfx::Buffer *vb1 = nullptr, *ib1 = nullptr;
        uint32_t voff1 = 0, ioff1 = 0;
        const int writes0 = dev.write_buffer_calls;
        expect(sp->ensure_gpu_geometry(vb1, voff1, ib1, ioff1) && vb1 && ib1,
               "Sprite::ensure_gpu_geometry allocates static VB+IB in geometry_pool");
        expect_eq(dev.write_buffer_calls, writes0 + 2, "initial ensure_gpu_geometry performs 2 buffer writes (VB+IB)");
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 1, "VB span count increments by 1");
        expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ispans0 + 1, "IB span count increments by 1");

        gfx::Buffer *vb2 = nullptr, *ib2 = nullptr;
        uint32_t voff2 = 0, ioff2 = 0;
        expect(sp->ensure_gpu_geometry(vb2, voff2, ib2, ioff2), "repeat ensure_gpu_geometry hits cache");
        expect(vb1 == vb2 && voff1 == voff2 && ib1 == ib2 && ioff1 == ioff2,
               "repeat ensure_gpu_geometry returns identical buffer and offset");
        expect_eq(dev.write_buffer_calls, writes0 + 2, "repeat ensure_gpu_geometry performs 0 buffer writes");
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0 + 1, "repeat call allocates no extra VB span");

        sp->rect = {0, 0, 16, 16};
        sp->build_fallback_quad();
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0,
                  "build_fallback_quad releases cached Sprite VB span");
        expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ispans0,
                  "build_fallback_quad releases cached Sprite IB span");

        expect(sp->ensure_gpu_geometry(vb2, voff2, ib2, ioff2), "re-upload after geometry rebuild succeeds");
        sp->on_retire();
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, vspans0, "on_retire releases Sprite VB span");
        expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ispans0, "on_retire releases Sprite IB span");

        gfx::Buffer *cb1 = nullptr, *cb2 = nullptr, *cb3 = nullptr;
        uint32_t coff1 = 0, coff2 = 0, coff3 = 0;
        const Color red{1.0f, 0.25f, 0.0f, 0.5f};
        const Color blue{0.0f, 0.25f, 1.0f, 0.5f};
        const int cw0 = dev.write_buffer_calls;
        expect(upload_transient_constant_color(red, cb1, coff1) && cb1, "upload_transient_constant_color succeeds");
        expect_eq(dev.write_buffer_calls, cw0 + 1, "first constant color writes once");
        expect(upload_transient_constant_color(red, cb2, coff2), "repeat color upload succeeds");
        expect(cb1 == cb2 && coff1 == coff2, "identical constant color reuses same ring slot in-frame");
        expect_eq(dev.write_buffer_calls, cw0 + 1, "identical constant color performs 0 extra writes");
        expect(upload_transient_constant_color(blue, cb3, coff3), "distinct color upload succeeds");
        expect(coff3 != coff1, "distinct constant color allocates a distinct ring offset");
        expect_eq(dev.write_buffer_calls, cw0 + 2, "distinct constant color writes once");

        const uint64_t kv0 = mat_a->keywords_version;
        mat_a->touch_keywords();
        expect(mat_a->keywords_version == kv0 + 1, "Material::touch_keywords increments keywords_version");

        // 7. Ring buffer generation ABA guard: overflow the 4 MiB vertex ring twice in the same
        // frame so the recycled vertex ring buffer reuses the exact same address, and verify
        // upload_transient_constant_color treats it as a cache miss rather than returning a stale offset.
        {
            dev.recycle_large_vertex_ring = true;
            dev.fences_complete = false;
            std::vector<uint8_t> chunk(size_t(3) << 20, 0x5Au);
            gfx::Buffer* dummy_buf = nullptr;
            uint32_t dummy_off = 0;
            // Force a recycled-address ring buffer to become active first.
            expect(upload_transient_bytes(gfx::BufferKind::Vertex, chunk.data(), chunk.size(), dummy_buf, dummy_off),
                   "initial large ring upload allocates recycled ring slot 0");
            expect(upload_transient_bytes(gfx::BufferKind::Vertex, chunk.data(), chunk.size(), dummy_buf, dummy_off),
                   "second large ring upload moves onto recycled ring slot 1");

            gfx::Buffer* aba_buf0 = nullptr;
            uint32_t aba_off0 = 0;
            const Color green{0.1f, 0.9f, 0.2f, 1.0f};
            const int w0 = dev.write_buffer_calls;
            expect(upload_transient_constant_color(green, aba_buf0, aba_off0) && aba_buf0,
                   "constant color upload on recycled ring succeeds");
            expect_eq(dev.write_buffer_calls, w0 + 1, "constant color writes once on slot 1");

            // Replace vertex ring twice so it wraps slot 1 -> slot 0 -> slot 1 (exact same address!).
            expect(upload_transient_bytes(gfx::BufferKind::Vertex, chunk.data(), chunk.size(), dummy_buf, dummy_off),
                   "ring overflow 1 replaces ring with slot 0");
            expect(upload_transient_bytes(gfx::BufferKind::Vertex, chunk.data(), chunk.size(), dummy_buf, dummy_off),
                   "ring overflow 2 replaces ring with slot 1 (same address as aba_buf0)");
            expect(dummy_buf == aba_buf0, "test setup reproduced exact ABA ring buffer pointer reuse");
            // Advance offset inside the recycled buffer so a fresh write cannot coincide with aba_off0.
            const uint8_t spacer[64] = {};
            expect(upload_transient_bytes(gfx::BufferKind::Vertex, spacer, sizeof(spacer), dummy_buf, dummy_off),
                   "spacer upload advances recycled ring offset");

            gfx::Buffer* aba_buf1 = nullptr;
            uint32_t aba_off1 = 0;
            const int w1 = dev.write_buffer_calls;
            expect(upload_transient_constant_color(green, aba_buf1, aba_off1) && aba_buf1,
                   "constant color upload after ABA ring replacement succeeds");
            expect(aba_buf1 == aba_buf0, "new ring buffer has the exact same pointer as before");
            expect_eq(dev.write_buffer_calls, w1 + 1,
                      "ABA generation mismatch forces a fresh write instead of returning stale offset");
            expect(aba_off1 != aba_off0, "fresh constant color upload lands at a new offset after chunk");

            dev.fences_complete = true;
            dev.recycle_large_vertex_ring = false;
        }

        // 8. Lazy Material::pass_cache_, lazy CanvasRenderer::Data::gpu_cache, and gated VB+IB promotion.
        {
            static_assert(sizeof(CanvasRenderer::Data) <= 192, "CanvasRenderer::Data must stay compact");
            static_assert(sizeof(Material) <= 192, "Material must stay compact");

            auto* ui_shader = new Shader();
            ui_shader->data = std::make_shared<ShaderData>();
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            {
                CBLayout cb0;
                cb0.name = "UnityPerDraw";
                cb0.slot = 0;
                cb0.size = 64;
                CBParam o2w;
                o2w.prop = property_id("unity_ObjectToWorld");
                o2w.name = "unity_ObjectToWorld";
                o2w.offset = 0;
                o2w.type = 0;
                o2w.rows = 4;
                o2w.columns = 4;
                o2w.matrix = true;
                o2w.row_major = false;
                cb0.params.push_back(std::move(o2w));
                vs.cbs.push_back(std::move(cb0));
            }
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            {
                TexBinding main_tb;
                main_tb.prop = property_id("_MainTex");
                main_tb.name = "_MainTex";
                main_tb.slot = 0;
                main_tb.sampler_slot = -1;
                main_tb.dim = 2;
                ps.textures.push_back(std::move(main_tb));

                TexBinding global_tb;
                global_tb.prop = property_id("_GlobalTestTex");
                global_tb.name = "_GlobalTestTex";
                global_tb.slot = 1;
                global_tb.sampler_slot = -1;
                global_tb.dim = 2;
                ps.textures.push_back(std::move(global_tb));
            }
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps));
            sub.passes.push_back(std::move(pass));
            ui_shader->data->subshaders.push_back(std::move(sub));

            auto* ui_mat = new Material();
            ui_mat->shader = ui_shader;
            expect(ui_mat->pass_cache_ == nullptr, "Material::pass_cache_ is null before first draw/query");
            expect(material_allows_geometry_batching(ui_mat, nullptr, false),
                   "synthetic single-pass UI material allows geometry batching");
            expect(ui_mat->pass_cache_ != nullptr, "Material::pass_cache_ allocates lazily on first query");

            auto* ui_mesh = new Mesh();
            const Vector3 verts[4] = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
            const uint32_t inds[6] = {0, 1, 2, 0, 2, 3};
            ui_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
            ui_mesh->set_submesh_count(1);
            ui_mesh->set_indices(0, 0, inds, 6, false, 0);

            auto* canvas_go = new GameObject();
            auto* canvas_rt = new RectTransform();
            canvas_go->add_component(canvas_rt);
            canvas_rt->size_delta = {100, 100};
            auto* canvas = new Canvas();
            canvas_go->add_component(canvas);
            canvas->render_mode = 0;  // ScreenSpaceOverlay

            auto* elem_go = new GameObject();
            auto* elem_rt = new RectTransform();
            elem_go->add_component(elem_rt);
            elem_rt->set_parent(canvas_rt, false);
            auto* cr = new CanvasRenderer();
            elem_go->add_component(cr);
            cr->ensure_data().materials.push_back(ui_mat);
            cr->set_mesh(ui_mesh);
            expect(cr->data() && cr->data()->gpu_cache == nullptr,
                   "CanvasRenderer::Data::gpu_cache is null before first draw");

            const size_t cv0 = geometry::stats(gfx::BufferKind::Vertex).spans;
            const size_t ci0 = geometry::stats(gfx::BufferKind::Index).spans;

            // Animated UI: SetMesh every frame with changing vertices must NOT churn geometry_pool for either VB or IB.
            for (int f = 0; f < 4; ++f) {
                const Vector3 anim_verts[4] = {{float(f + 1), 0, 0}, {10.0f + float(f + 1), 0, 0},
                                               {10.0f + float(f + 1), 10, 0}, {float(f + 1), 10, 0}};
                ui_mesh->set_channel(0, gfx::AttribFormat::Float32, 3,
                                     reinterpret_cast<const uint8_t*>(anim_verts), 4);
                cr->set_mesh(ui_mesh);
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0,
                          "animated SetMesh allocates 0 geometry_pool VB spans");
                expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0,
                          "animated SetMesh allocates 0 geometry_pool IB spans");
            }
            expect(cr->data() && cr->data()->gpu_cache != nullptr,
                   "CanvasRenderer::Data::gpu_cache allocates lazily on single-submesh draw");

            // Static UI: draw 2 (unchanged from last animated frame's draw 1) promotes VB and IB together.
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                      "2nd unchanged canvas draw promotes VB to geometry_pool");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0 + 1,
                      "2nd unchanged canvas draw promotes IB together with VB");

            // Draw 3 (unchanged): pure cache hit with 0 buffer writes and 0 new spans.
            const int cw_hit = dev.write_buffer_calls;
            const int dc_hit = dev.draw_calls;
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(dev.draw_calls, dc_hit + 1, "cached canvas draw still submits draw call");
            expect_eq(dev.write_buffer_calls, cw_hit, "cached canvas draw performs 0 buffer writes");
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1, "cache hit adds 0 VB spans");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0 + 1, "cache hit adds 0 IB spans");

            // Color animation (mesh_version unchanged): releases VB, keeps promoted IB without reallocating.
            cr->set_color({0.5f, 0.5f, 0.5f, 1.0f});
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0,
                      "color change releases cached canvas VB span");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0 + 1,
                      "color change preserves promoted IB span while mesh_version is unchanged");

            // Stabilizing at the new color re-promotes VB and reuses existing IB.
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                      "2nd draw at new color re-promotes VB span");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0 + 1,
                      "re-promoting VB reuses existing IB span");

            // Clear releases both spans and frees GpuCache.
            cr->clear();
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0, "CanvasRenderer::clear releases VB span");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0, "CanvasRenderer::clear releases IB span");
            expect(!cr->data() || cr->data()->gpu_cache == nullptr, "CanvasRenderer::clear frees GpuCache");

            retire_object(elem_go);
            retire_object(canvas_go);
            retire_object(ui_mesh);
            retire_object(ui_mat);
            retire_object(ui_shader);
            flush_graveyard();
        }

        // 9. Static multi-item Canvas batch cache: 2-frame promotion, 0-write replay, and invalidation.
        {
            auto* ui_shader = new Shader();
            ui_shader->data = std::make_shared<ShaderData>();
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            {
                CBLayout cb0;
                cb0.name = "UnityPerDraw";
                cb0.slot = 0;
                cb0.size = 64;
                CBParam o2w;
                o2w.prop = property_id("unity_ObjectToWorld");
                o2w.name = "unity_ObjectToWorld";
                o2w.offset = 0;
                o2w.type = 0;
                o2w.rows = 4;
                o2w.columns = 4;
                o2w.matrix = true;
                o2w.row_major = false;
                cb0.params.push_back(std::move(o2w));
                vs.cbs.push_back(std::move(cb0));
            }
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            {
                TexBinding main_tb;
                main_tb.prop = property_id("_MainTex");
                main_tb.name = "_MainTex";
                main_tb.slot = 0;
                main_tb.sampler_slot = -1;
                main_tb.dim = 2;
                ps.textures.push_back(std::move(main_tb));

                TexBinding global_tb;
                global_tb.prop = property_id("_GlobalTestTex");
                global_tb.name = "_GlobalTestTex";
                global_tb.slot = 1;
                global_tb.sampler_slot = -1;
                global_tb.dim = 2;
                ps.textures.push_back(std::move(global_tb));
            }
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps));
            sub.passes.push_back(std::move(pass));
            ui_shader->data->subshaders.push_back(std::move(sub));

            auto* ui_mat = new Material();
            ui_mat->shader = ui_shader;

            auto* ui_mesh = new Mesh();
            const Vector3 verts[4] = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
            const uint32_t inds[6] = {0, 1, 2, 0, 2, 3};
            ui_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
            ui_mesh->set_submesh_count(1);
            ui_mesh->set_indices(0, 0, inds, 6, false, 0);

            auto* canvas_go = new GameObject();
            auto* canvas_rt = new RectTransform();
            canvas_go->add_component(canvas_rt);
            canvas_rt->size_delta = {100, 100};
            auto* canvas = new Canvas();
            canvas_go->add_component(canvas);
            canvas->render_mode = 0;

            auto* group_go = new GameObject();
            auto* group_rt = new RectTransform();
            group_go->add_component(group_rt);
            group_rt->set_parent(canvas_rt, false);
            auto* cg = new CanvasGroup();
            group_go->add_component(cg);

            auto make_elem = [&](const Vector2& pos, bool active) {
                auto* go = new GameObject();
                auto* rt = new RectTransform();
                go->add_component(rt);
                rt->anchored_position = pos;
                rt->set_parent(group_rt, false);
                auto* cr = new CanvasRenderer();
                go->add_component(cr);
                cr->ensure_data().materials.push_back(ui_mat);
                cr->set_mesh(ui_mesh);
                if (!active) go->set_active_self(false);
                return std::pair<GameObject*, CanvasRenderer*>{go, cr};
            };

            auto [e1_go, cr1] = make_elem({0, 0}, true);
            auto [e2_go, cr2] = make_elem({20, 0}, true);
            auto [e3_go, cr3] = make_elem({40, 0}, false);

            const size_t cv0 = geometry::stats(gfx::BufferKind::Vertex).spans;
            const size_t ci0 = geometry::stats(gfx::BufferKind::Index).spans;

            // Frame 1: builds merged 2-item batch on transient ring (0 geometry_pool spans).
            const int dc0 = dev.draw_calls;
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(dev.draw_calls, dc0 + 1, "2 compatible CanvasRenderers merge into 1 draw call");
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0,
                      "1st merged canvas draw allocates 0 geometry_pool VB spans");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0,
                      "1st merged canvas draw allocates 0 geometry_pool IB spans");

            // Frame 2: unchanged -> promotes merged batch VB + IB into geometry_pool.
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                      "2nd unchanged merged canvas draw promotes VB to geometry_pool");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0 + 1,
                      "2nd unchanged merged canvas draw promotes IB to geometry_pool");

            // Frame 3: unchanged -> 0 buffer writes, still increments batch counters.
            const int w_hit = dev.write_buffer_calls;
            const int dc_hit = dev.draw_calls;
            const uint64_t b0 = render_counters().batches;
            const uint64_t bd0 = render_counters().batched_draws;
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(dev.draw_calls, dc_hit + 1, "cached merged canvas submits 1 draw call");
            expect_eq(dev.write_buffer_calls, w_hit, "cached merged canvas performs 0 buffer writes");
            expect_eq(render_counters().batches, b0 + 1, "cached merged canvas increments batches counter");
            expect_eq(render_counters().batched_draws, bd0 + 2, "cached merged canvas increments batched_draws");

            // Root canvas world position change (ScreenSpaceCamera moving with camera via anchored_position)
            // stays a cache hit and updates the submitted unity_ObjectToWorld matrix constant in place.
            canvas_rt->anchored_position = {123.0f, 45.0f};
            canvas_rt->mark_transform_changed();
            draw_canvas_tree(canvas, false, ~0u);  // flip is_overlay -> rebuilds once for overlay=false
            draw_canvas_tree(canvas, false, ~0u);  // promotes for overlay=false
            {
                float wx = 0.0f, wy = 0.0f;
                expect(read_last_vs_world_xy(dev, wx, wy), "root canvas draw submits unity_ObjectToWorld CB");
                expect_near(wx, 123.0f, 1e-4f, "submitted unity_ObjectToWorld.tx reflects initial anchored_position.x");
                expect_near(wy, 45.0f, 1e-4f, "submitted unity_ObjectToWorld.ty reflects initial anchored_position.y");
            }
            const int w_cam2 = dev.write_buffer_calls;
            canvas_rt->anchored_position = {200.0f, 80.0f};
            canvas_rt->mark_transform_changed();
            draw_canvas_tree(canvas, false, ~0u);
            expect_eq(dev.write_buffer_calls, w_cam2,
                      "moving root canvas anchored_position (camera follow) keeps cached batches with 0 writes");
            {
                float wx = 0.0f, wy = 0.0f;
                expect(read_last_vs_world_xy(dev, wx, wy), "replayed root move still submits unity_ObjectToWorld CB");
                expect_near(wx, 200.0f, 1e-4f, "replayed unity_ObjectToWorld.tx updates to moved anchored_position.x");
                expect_near(wy, 80.0f, 1e-4f, "replayed unity_ObjectToWorld.ty updates to moved anchored_position.y");
            }

            // Helper: verify a mutation invalidates the promoted cache (releases spans on miss) and re-promotes.
            auto check_invalidates = [&](const char* label, auto&& mutate) {
                mutate();
                const int w_before = dev.write_buffer_calls;
                draw_canvas_tree(canvas, false, ~0u);
                expect(dev.write_buffer_calls > w_before, label);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0,
                          "invalidation releases old merged VB span before re-promotion");
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                          "2nd frame after mutation re-promotes merged VB span");
            };

            check_invalidates("child RectTransform move invalidates canvas cache", [&] {
                auto* rt = static_cast<RectTransform*>(e1_go->transform());
                rt->anchored_position.x += 5.0f;
                rt->mark_transform_changed();
            });
            check_invalidates("CanvasGroup alpha change invalidates canvas cache", [&] { cg->alpha = 0.5f; });
            check_invalidates("CanvasRenderer color change invalidates canvas cache",
                              [&] { cr2->set_color({0.25f, 0.75f, 1.0f, 1.0f}); });
            check_invalidates("CanvasRenderer SetMesh invalidates canvas cache", [&] {
                const Vector3 verts_shifted[4] = {{1, 0, 0}, {11, 0, 0}, {11, 10, 0}, {1, 10, 0}};
                ui_mesh->set_channel(0, gfx::AttribFormat::Float32, 3,
                                     reinterpret_cast<const uint8_t*>(verts_shifted), 4);
                cr1->set_mesh(ui_mesh);
            });
            check_invalidates("RectMask2D clipping change invalidates canvas cache", [&] {
                cr1->enable_rect_clipping({0, 0, 50, 50});
                cr2->enable_rect_clipping({0, 0, 50, 50});
                cr3->enable_rect_clipping({0, 0, 50, 50});
            });
            check_invalidates("inactive child SetActive(true) invalidates canvas cache",
                              [&] { e3_go->set_active_self(true); });
            {
                const uint64_t bd_before = render_counters().batched_draws;
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(render_counters().batched_draws, bd_before + 3,
                          "activated 3rd CanvasRenderer joins merged batch (3 batched draws)");
            }
            using SetSiblingIndexFn = void (*)(intptr_t, int32_t);
            auto set_sibling_index = reinterpret_cast<SetSiblingIndexFn>(icalls::registered_for_test(
                "UnityEngine.Transform::SetSiblingIndex_Injected(System.IntPtr,System.Int32)"));
            expect(set_sibling_index != nullptr, "Transform.SetSiblingIndex icall is registered");
            check_invalidates("Transform.SetSiblingIndex invalidates canvas cache", [&] {
                set_sibling_index(reinterpret_cast<intptr_t>(e1_go->transform()), 1);
            });
            expect(group_rt->children[0] == e2_go->transform() && group_rt->children[1] == e1_go->transform(),
                   "Transform.SetSiblingIndex reordered child transforms");
            check_invalidates("Material keyword change invalidates canvas cache", [&] { ui_mat->touch_keywords(); });
            check_invalidates("root RectTransform size_delta change invalidates canvas cache", [&] {
                canvas_rt->size_delta = {200, 100};
                canvas_rt->mark_transform_changed();
            });

            // Texture swap (CanvasRenderer::texture, Material::_MainTex, global texture) and Texture destroy + flush.
            {
                gfx::Texture* const gpu_a = tex_a->gpu();
                gfx::Texture* const gpu_b = tex_b->gpu();
                expect(gpu_a != nullptr && gpu_b != nullptr && gpu_a != gpu_b,
                       "test textures have distinct non-null GPU handles");

                cr1->ensure_data().texture = tex_a;
                cr2->ensure_data().texture = tex_a;
                cr3->ensure_data().texture = tex_a;
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                          "all 3 CRs with tex_a promote 1 merged VB span");
                expect(dev.last_ps_tex[0] == gpu_a, "merged batch binds tex_a to PS slot 0");

                // Children are [e2, e1, e3] after SetSiblingIndex: swapping e2 (index 0) splits into 2 draws
                // (e2 SingleSubmesh with tex_b + [e1, e3] MergedBatch with tex_a).
                cr2->ensure_data().texture = tex_b;
                const int w_swap = dev.write_buffer_calls;
                const int dc_swap = dev.draw_calls;
                draw_canvas_tree(canvas, false, ~0u);
                expect(dev.write_buffer_calls > w_swap, "CanvasRenderer texture swap invalidates canvas cache");
                expect_eq(dev.draw_calls, dc_swap + 2, "texture swap splits merged batch into 2 draw calls");

                cr1->ensure_data().texture = nullptr;
                cr2->ensure_data().texture = nullptr;
                cr3->ensure_data().texture = nullptr;
                const int32_t main_tex_id = property_id("_MainTex");
                ui_mat->props.set_texture(main_tex_id, tex_a);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                          "material _MainTex setup promotes 1 merged VB span");
                expect(dev.last_ps_tex[0] == gpu_a, "Material _MainTex binds tex_a to PS slot 0");
                check_invalidates("Material _MainTex swap invalidates canvas cache",
                                  [&] { ui_mat->props.set_texture(main_tex_id, tex_b); });
                expect(dev.last_ps_tex[0] == gpu_b, "Material _MainTex swap updates PS slot 0 to tex_b");
                ui_mat->props.set_texture(main_tex_id, nullptr);

                // CanvasRenderer texture retirement + graveyard flush must rebind away from freed texture.
                auto* doomed_tex = make_1x1_rgba_texture(40);
                gfx::Texture* const doomed_gpu = doomed_tex->gpu();
                expect(doomed_gpu != nullptr, "doomed_tex has a non-null GPU handle");
                cr1->ensure_data().texture = doomed_tex;
                cr2->ensure_data().texture = doomed_tex;
                cr3->ensure_data().texture = doomed_tex;
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                expect(dev.last_ps_tex[0] == doomed_gpu, "doomed_tex binds to PS slot 0 before retirement");
                check_invalidates("retiring a Texture + graveyard flush invalidates canvas cache", [&] {
                    retire_object(doomed_tex);
                    flush_graveyard();
                });
                expect(dev.last_ps_tex[0] != doomed_gpu,
                       "retired CanvasRenderer texture is no longer bound to PS slot 0 after graveyard flush");

                // Global texture swap and retirement + graveyard flush on PS slot 1 (_GlobalTestTex).
                const int32_t global_tex_id = property_id("_GlobalTestTex");
                auto* gtex_a = make_1x1_rgba_texture(50);
                auto* gtex_b = make_1x1_rgba_texture(60);
                gfx::Texture* const ggpu_a = gtex_a->gpu();
                gfx::Texture* const ggpu_b = gtex_b->gpu();
                expect(ggpu_a != nullptr && ggpu_b != nullptr && ggpu_a != ggpu_b,
                       "global test textures have distinct non-null GPU handles");
                global_properties().set_texture(global_tex_id, gtex_a);
                draw_canvas_tree(canvas, false, ~0u);  // replay updates binding on global_deps change
                expect(dev.last_ps_tex[1] == ggpu_a, "global _GlobalTestTex binds gtex_a to PS slot 1");

                const int w_gswap = dev.write_buffer_calls;
                global_properties().set_texture(global_tex_id, gtex_b);
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(dev.write_buffer_calls, w_gswap,
                          "swapping a global texture keeps promoted canvas geometry cached (0 VB/IB writes)");
                expect(dev.last_ps_tex[1] == ggpu_b,
                       "swapping a global texture updates bound PS slot 1 to gtex_b");

                check_invalidates("retiring a global Texture + graveyard flush invalidates canvas cache", [&] {
                    retire_object(gtex_b);
                    flush_graveyard();
                });
                expect(dev.last_ps_tex[1] != ggpu_b,
                       "retired global texture is no longer bound to PS slot 1 after graveyard flush");
                global_properties().set_texture(global_tex_id, nullptr);
                retire_object(gtex_a);
                flush_graveyard();
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
            }

            // Material replace and Material destroy (isolated child so e1/e2/e3 stay in 1 merged batch).
            {
                auto* alt_mat = new Material();
                alt_mat->shader = ui_shader;
                auto* alt_mat2 = new Material();
                alt_mat2->shader = ui_shader;
                auto [m_go, m_cr] = make_elem({80, 0}, true);
                m_cr->ensure_data().materials[0] = alt_mat;
                m_cr->enable_rect_clipping({0, 0, 50, 50});
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                          "merged batch + alt_mat child promote 2 VB spans");

                m_cr->ensure_data().materials[0] = alt_mat2;
                const int w_rep = dev.write_buffer_calls;
                const int dc_rep = dev.draw_calls;
                draw_canvas_tree(canvas, false, ~0u);
                expect(dev.write_buffer_calls > w_rep, "Material replace invalidates canvas cache");
                expect_eq(dev.draw_calls, dc_rep + 2, "Material replace keeps 2 draw calls");
                draw_canvas_tree(canvas, false, ~0u);  // promote both draws

                retire_object(alt_mat2);
                const int w_del = dev.write_buffer_calls;
                const int dc_del = dev.draw_calls;
                draw_canvas_tree(canvas, false, ~0u);
                expect(dev.write_buffer_calls > w_del, "retiring a Material invalidates canvas cache");
                expect_eq(dev.draw_calls, dc_del + 1, "retired Material CR stops drawing (1 merged draw left)");

                retire_object(m_cr);
                retire_object(m_go);
                retire_object(alt_mat);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                          "cleaning up alt_mat child restores 1 merged VB span");
                flush_graveyard();
            }

            // Nested Canvas enabled / overrideSorting toggles.
            {
                auto* sub_go = new GameObject();
                auto* sub_rt = new RectTransform();
                sub_go->add_component(sub_rt);
                sub_rt->set_parent(group_rt, false);
                auto* sub_canvas = new Canvas();
                sub_go->add_component(sub_canvas);
                sub_canvas->enabled = true;
                sub_canvas->override_sorting = false;

                auto* sub_elem_go = new GameObject();
                auto* sub_elem_rt = new RectTransform();
                sub_elem_go->add_component(sub_elem_rt);
                sub_elem_rt->set_parent(sub_rt, false);
                auto* sub_cr = new CanvasRenderer();
                sub_elem_go->add_component(sub_cr);
                sub_cr->ensure_data().materials.push_back(ui_mat);
                sub_cr->set_mesh(ui_mesh);
                sub_cr->enable_rect_clipping({0, 0, 50, 50});

                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 4,
                              "active non-overriding nested Canvas contributes child to parent batch (4 draws)");
                }
                check_invalidates("nested Canvas enabled=false invalidates canvas cache",
                                  [&] { player::set_behaviour_enabled(sub_canvas, false); });
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 3,
                              "disabled nested Canvas excludes its subtree (3 draws)");
                }
                check_invalidates("nested Canvas enabled=true invalidates canvas cache",
                                  [&] { player::set_behaviour_enabled(sub_canvas, true); });
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 4,
                              "re-enabled nested Canvas restores its subtree (4 draws)");
                }
                check_invalidates("nested Canvas overrideSorting=true invalidates canvas cache",
                                  [&] { sub_canvas->override_sorting = true; });
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 3,
                              "overrideSorting nested Canvas excludes its subtree from parent (3 draws)");
                }
                // Drawing nested Canvas independently builds its valid cache and assigns depth 0; toggling
                // overrideSorting off lets parent take over (depth 3); toggling back on must restore depth 0.
                draw_canvas_tree(sub_canvas, false, ~0u);
                expect_eq(sub_cr->relative_depth(), 0, "overrideSorting=true nested Canvas assigns depth 0");
                expect_eq(sub_cr->absolute_depth(), 0, "overrideSorting=true nested Canvas assigns absolute_depth 0");

                check_invalidates("nested Canvas overrideSorting=false invalidates canvas cache",
                                  [&] { sub_canvas->override_sorting = false; });
                expect_eq(sub_cr->relative_depth(), 3,
                          "overrideSorting=false lets parent Canvas assign depth 3 to nested child");
                expect_eq(sub_cr->absolute_depth(), 3,
                          "overrideSorting=false lets parent Canvas assign absolute_depth 3");
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 4,
                              "clearing overrideSorting returns nested Canvas subtree to parent (4 draws)");
                }
                sub_canvas->override_sorting = true;
                draw_canvas_tree(sub_canvas, false, ~0u);
                expect_eq(sub_cr->relative_depth(), 0,
                          "toggling overrideSorting back on restores nested child relative_depth to 0");
                expect_eq(sub_cr->absolute_depth(), 0,
                          "toggling overrideSorting back on restores nested child absolute_depth to 0");
                // Also verify replay restores depths even if mutated externally while cache stays valid.
                draw_canvas_tree(sub_canvas, false, ~0u);  // promote nested cache
                sub_cr->set_depth(77);
                draw_canvas_tree(sub_canvas, false, ~0u);  // replay hit
                expect_eq(sub_cr->relative_depth(), 0, "cache replay restores cached relative_depth");
                expect_eq(sub_cr->absolute_depth(), 0, "cache replay restores cached absolute_depth");
                sub_canvas->override_sorting = false;
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                retire_object(sub_cr);
                retire_object(sub_canvas);
                retire_object(sub_elem_go);
                retire_object(sub_go);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                flush_graveyard();
            }

            // Component add/remove on an observed object (including an active branch with no CR descendants).
            {
                CanvasGroup* added_cg = nullptr;
                check_invalidates("adding a Component to an observed GameObject invalidates canvas cache", [&] {
                    added_cg = new CanvasGroup();
                    added_cg->alpha = 0.75f;
                    e1_go->add_component(added_cg);
                });
                check_invalidates("removing a Component from an observed GameObject invalidates canvas cache",
                                  [&] { retire_object(added_cg); });

                auto* empty_go = new GameObject();
                auto* empty_rt = new RectTransform();
                empty_go->add_component(empty_rt);
                empty_rt->set_parent(group_rt, false);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);

                CanvasRenderer* empty_cr = nullptr;
                check_invalidates("adding a CanvasRenderer on a pruned observed branch invalidates canvas cache", [&] {
                    empty_cr = new CanvasRenderer();
                    empty_go->add_component(empty_cr);
                    empty_cr->ensure_data().materials.push_back(ui_mat);
                    empty_cr->set_mesh(ui_mesh);
                    empty_cr->enable_rect_clipping({0, 0, 50, 50});
                });
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 4,
                              "added CanvasRenderer on pruned branch joins merged batch (4 draws)");
                }
                check_invalidates("removing a CanvasRenderer from an observed object invalidates canvas cache",
                                  [&] { retire_object(empty_cr); });
                retire_object(empty_go);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                flush_graveyard();
            }

            // set_parent into and out of the canvas.
            {
                auto* ext_go = new GameObject();
                auto* ext_rt = new RectTransform();
                ext_go->add_component(ext_rt);
                auto* ext_cr = new CanvasRenderer();
                ext_go->add_component(ext_cr);
                ext_cr->ensure_data().materials.push_back(ui_mat);
                ext_cr->set_mesh(ui_mesh);
                ext_cr->enable_rect_clipping({0, 0, 50, 50});

                check_invalidates("set_parent into canvas invalidates canvas cache",
                                  [&] { ext_rt->set_parent(group_rt, false); });
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 4,
                              "reparented child into canvas joins merged batch (4 draws)");
                }
                check_invalidates("set_parent out of canvas invalidates canvas cache",
                                  [&] { ext_rt->set_parent(nullptr, false); });
                {
                    const uint64_t bd = render_counters().batched_draws;
                    draw_canvas_tree(canvas, false, ~0u);
                    expect_eq(render_counters().batched_draws, bd + 3,
                              "reparented child out of canvas leaves merged batch (3 draws)");
                }
                retire_object(ext_cr);
                retire_object(ext_go);
                flush_graveyard();
            }

            // player::instantiate under an observed canvas node (both pos/rot direct-link and set_parent paths).
            {
                auto* holder_go = new GameObject();
                auto* holder_rt = new RectTransform();
                holder_go->add_component(holder_rt);
                holder_rt->set_parent(group_rt, false);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);

                auto* prefab_go = new GameObject();
                auto* prefab_rt = new RectTransform();
                prefab_go->add_component(prefab_rt);

                GameObject* clone_pr = nullptr;
                const Vector3 inst_pos{5.0f, 6.0f, 0.0f};
                const Quaternion inst_rot{0.0f, 0.0f, 0.0f, 1.0f};
                const uint64_t gen0 = canvas->structure_gen;
                check_invalidates("player::instantiate(pos, rot, parent) under canvas invalidates canvas cache", [&] {
                    clone_pr = dynamic_cast<GameObject*>(
                        player::instantiate(prefab_go, holder_rt, false, &inst_pos, &inst_rot));
                });
                expect(clone_pr != nullptr && canvas->structure_gen > gen0,
                       "instantiate(pos, rot, parent) under observed UI parent bumps owning canvas structure_gen");

                GameObject* clone_plain = nullptr;
                const uint64_t gen1 = canvas->structure_gen;
                check_invalidates("player::instantiate(parent) under canvas invalidates canvas cache", [&] {
                    clone_plain = dynamic_cast<GameObject*>(player::instantiate(prefab_go, holder_rt, false));
                });
                expect(clone_plain != nullptr && canvas->structure_gen > gen1,
                       "instantiate(parent) under observed UI parent bumps owning canvas structure_gen");

                retire_object(clone_pr);
                retire_object(clone_plain);
                retire_object(prefab_go);
                retire_object(holder_go);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                flush_graveyard();
            }

            // Standalone SingleSubmesh in-place patching: mutating an isolated SingleSubmesh's
            // mesh, color, or leaf RectTransform keeps the sibling MergedBatch promoted in geometry_pool.
            auto* single_mat = new Material();
            single_mat->shader = ui_shader;
            auto [s_go, s_cr] = make_elem({60, 0}, true);
            s_cr->ensure_data().materials[0] = single_mat;
            s_cr->enable_rect_clipping({0, 0, 50, 50});
            draw_canvas_tree(canvas, false, ~0u);  // build (1 merged + 1 standalone single)
            draw_canvas_tree(canvas, false, ~0u);  // promote both merged batch & single_cr GpuCache
            const size_t spans_with_both = geometry::stats(gfx::BufferKind::Vertex).spans;
            expect_eq(spans_with_both, cv0 + 2, "merged batch + standalone SingleSubmesh promote 2 VB spans");
            // 1. Standalone SetMesh: drops only s_cr's VB span, keeps merged batch VB span promoted!
            {
                const Vector3 verts_single[4] = {{2, 0, 0}, {12, 0, 0}, {12, 10, 0}, {2, 10, 0}};
                ui_mesh->set_channel(0, gfx::AttribFormat::Float32, 3,
                                     reinterpret_cast<const uint8_t*>(verts_single), 4);
                s_cr->set_mesh(ui_mesh);
            }
            draw_canvas_tree(canvas, false, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                      "standalone SingleSubmesh SetMesh keeps sibling MergedBatch promoted");
            draw_canvas_tree(canvas, false, ~0u);  // re-promotes s_cr
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                      "standalone SingleSubmesh re-promotes after SetMesh");
            // 2. Standalone color change (non-culled): keeps merged batch promoted.
            s_cr->set_color({0.5f, 0.5f, 1.0f, 1.0f});
            draw_canvas_tree(canvas, false, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                      "standalone SingleSubmesh color change keeps sibling MergedBatch promoted");
            // 3. Standalone leaf RectTransform move: keeps merged batch promoted.
            {
                auto* s_rt = static_cast<RectTransform*>(s_go->transform());
                s_rt->anchored_position.x += 10.0f;
                s_rt->mark_transform_changed();
            }
            draw_canvas_tree(canvas, false, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                      "standalone leaf RectTransform move keeps sibling MergedBatch promoted");
            draw_canvas_tree(canvas, false, ~0u);  // re-promotes s_cr

            // 3b. Standalone SetMesh with non-Float32 (Float16) or truncated position channel must NOT use
            // in-place patching (which would read past the channel buffer as Float32): must invalidate and skip.
            {
                auto* f16_mesh = new Mesh();
                const uint16_t f16_verts[12] = {0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0};  // 24 bytes (Float16x3 * 4)
                f16_mesh->set_channel(0, gfx::AttribFormat::Float16, 3,
                                      reinterpret_cast<const uint8_t*>(f16_verts), 4);
                f16_mesh->set_submesh_count(1);
                f16_mesh->set_indices(0, 0, inds, 6, false, 0);

                s_cr->set_mesh(f16_mesh);
                const int w_f16 = dev.write_buffer_calls;
                const int dc_f16 = dev.draw_calls;
                draw_canvas_tree(canvas, false, ~0u);
                expect(dev.write_buffer_calls > w_f16,
                       "standalone SetMesh with Float16 positions invalidates cache instead of in-place patch");
                expect_eq(dev.draw_calls, dc_f16 + 1,
                          "standalone Float16 position mesh is skipped cleanly on walk (only sibling batch draws)");

                // Restore valid mesh and re-promote, then test truncated Float32 position channel.
                s_cr->set_mesh(ui_mesh);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                          "restoring valid standalone mesh re-promotes both spans");

                s_cr->ensure_data().mesh_data.channels[0].data.resize(12);  // < 4 * 12 bytes
                s_cr->ensure_data().mesh_version++;
                const int dc_trunc = dev.draw_calls;
                draw_canvas_tree(canvas, false, ~0u);
                expect_eq(dev.draw_calls, dc_trunc + 1,
                          "standalone truncated Float32 position channel invalidates and skips cleanly");

                s_cr->set_mesh(ui_mesh);
                draw_canvas_tree(canvas, false, ~0u);
                draw_canvas_tree(canvas, false, ~0u);
                retire_object(f16_mesh);
                flush_graveyard();
            }

            // 4. CachedDrawBinding global property dependency tracking: unrelated global writes stay cached,
            // while a read global property (unity_GUIZTestMode) invalidates the binding.
            {
                const int32_t ztest_prop = property_id("unity_GUIZTestMode");
                const int32_t other_prop = property_id("_UnrelatedGlobalPropTest");
                ui_shader->data->subshaders[0].passes[0].state.ztest.prop = ztest_prop;
                global_properties().set_float(ztest_prop, 8.0f);
                CachedDrawBinding binding;
                gfx::DrawCall dc{};
                dc.index_count = 6;
                PropertySheet ov;
                submit_draw_call_cached(binding, ui_mat, &ov, nullptr, Matrix4::identity(), false, dc);
                expect(cached_draw_binding_ready(binding, ui_mat, nullptr, false),
                       "CachedDrawBinding is ready after initial populate");
                global_properties().set_float(other_prop, 42.0f);
                expect(cached_draw_binding_ready(binding, ui_mat, nullptr, false),
                       "unrelated global_properties() write keeps CachedDrawBinding ready");
                global_properties().set_float(ztest_prop, 4.0f);
                expect(!cached_draw_binding_ready(binding, ui_mat, nullptr, false),
                       "modifying a shader-read global property invalidates CachedDrawBinding");
                ui_shader->data->subshaders[0].passes[0].state.ztest.prop = -1;
            }
            retire_object(s_cr);
            retire_object(s_go);
            retire_object(single_mat);

            // Retiring Canvas releases all geometry_pool spans cleanly.
            retire_object(canvas);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0,
                      "Canvas::on_retire releases merged batch VB span");
            expect_eq(geometry::stats(gfx::BufferKind::Index).spans, ci0,
                      "Canvas::on_retire releases merged batch IB span");

            retire_object(cr1);
            retire_object(cr2);
            retire_object(cr3);
            retire_object(e1_go);
            retire_object(e2_go);
            retire_object(e3_go);
            retire_object(group_go);
            retire_object(canvas_go);
            retire_object(ui_mesh);
            retire_object(ui_mat);
            retire_object(ui_shader);
            flush_graveyard();
        }

        // 10. Transient upload failure during CanvasDrawCache build (build_incomplete) and Mask push/pop replay.
        {
            auto* ui_shader = new Shader();
            ui_shader->data = std::make_shared<ShaderData>();
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            {
                CBLayout cb0;
                cb0.name = "UnityPerDraw";
                cb0.slot = 0;
                cb0.size = 64;
                CBParam o2w;
                o2w.prop = property_id("unity_ObjectToWorld");
                o2w.name = "unity_ObjectToWorld";
                o2w.offset = 0;
                o2w.type = 0;
                o2w.rows = 4;
                o2w.columns = 4;
                o2w.matrix = true;
                o2w.row_major = false;
                cb0.params.push_back(std::move(o2w));
                vs.cbs.push_back(std::move(cb0));
            }
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            {
                TexBinding main_tb;
                main_tb.prop = property_id("_MainTex");
                main_tb.name = "_MainTex";
                main_tb.slot = 0;
                main_tb.sampler_slot = -1;
                main_tb.dim = 2;
                ps.textures.push_back(std::move(main_tb));

                TexBinding global_tb;
                global_tb.prop = property_id("_GlobalTestTex");
                global_tb.name = "_GlobalTestTex";
                global_tb.slot = 1;
                global_tb.sampler_slot = -1;
                global_tb.dim = 2;
                ps.textures.push_back(std::move(global_tb));
            }
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps));
            sub.passes.push_back(std::move(pass));
            ui_shader->data->subshaders.push_back(std::move(sub));

            auto* mat1 = new Material();
            mat1->shader = ui_shader;
            auto* mat2 = new Material();
            mat2->shader = ui_shader;
            auto* mask_pop_mat = new Material();
            mask_pop_mat->shader = ui_shader;

            auto* tri_mesh = new Mesh();
            const Vector3 verts[4] = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
            const uint32_t inds[6] = {0, 1, 2, 0, 2, 3};
            tri_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
            tri_mesh->set_submesh_count(1);
            tri_mesh->set_indices(0, 0, inds, 6, false, 0);

            auto* raw_mesh = new Mesh();
            const uint32_t line_inds[2] = {0, 1};
            raw_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
            raw_mesh->set_submesh_count(1);
            raw_mesh->set_indices(0, 3, line_inds, 2, false, 0);  // topology=Lines -> RawTransient path

            auto* multi_mesh = new Mesh();
            multi_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
            multi_mesh->set_submesh_count(2);
            multi_mesh->set_indices(0, 0, inds, 6, false, 0);
            multi_mesh->set_indices(1, 0, inds, 6, false, 0);

            auto make_canvas = []() {
                auto* go = new GameObject();
                auto* rt = new RectTransform();
                go->add_component(rt);
                rt->size_delta = {100, 100};
                auto* c = new Canvas();
                go->add_component(c);
                c->render_mode = 0;
                return std::tuple<GameObject*, RectTransform*, Canvas*>{go, rt, c};
            };
            auto add_cr = [](RectTransform* parent, Material* mat, Mesh* mesh) {
                auto* go = new GameObject();
                auto* rt = new RectTransform();
                go->add_component(rt);
                rt->set_parent(parent, false);
                auto* cr = new CanvasRenderer();
                go->add_component(cr);
                cr->ensure_data().materials.push_back(mat);
                cr->set_mesh(mesh);
                return std::tuple<GameObject*, RectTransform*, CanvasRenderer*>{go, rt, cr};
            };

            const size_t cv0 = geometry::stats(gfx::BufferKind::Vertex).spans;

            // 10a. Partial upload failure during build (MergedBatch succeeds, trailing SingleSubmesh fails):
            // cache must NOT be marked valid; next frame must rebuild and draw all draws.
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [b1_go, b1_rt, b1_cr] = add_cr(c_rt, mat1, tri_mesh);
                auto [b2_go, b2_rt, b2_cr] = add_cr(c_rt, mat1, tri_mesh);
                auto [s1_go, s1_rt, s1_cr] = add_cr(c_rt, mat2, tri_mesh);
                (void)b1_rt; (void)b1_cr; (void)b2_rt; (void)b2_cr; (void)s1_rt; (void)s1_cr;

                // Write 1 & 2 = MergedBatch VB+IB (succeed), Write 3 = SingleSubmesh VB (fails).
                dev.fail_write_buffer_at = 3;
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0 + 1, "failed upload during build drops only that frame's draw");

                // Next frame: incomplete cache was cleared, so it rebuilds and submits both draws.
                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1 + 2, "next frame after build upload failure rebuilds and draws all");

                // Frame 3 promotes both, Frame 4 replays with 0 writes and still submits both draws.
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                          "rebuilt canvas promotes both VB spans on following unchanged frame");
                const int w_hit = dev.write_buffer_calls;
                const int dc_hit = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.write_buffer_calls, w_hit, "recovered canvas replays with 0 writes");
                expect_eq(dev.draw_calls, dc_hit + 2, "recovered canvas replays all draws");

                retire_object(s1_cr);
                retire_object(b2_cr);
                retire_object(b1_cr);
                retire_object(canvas);
                retire_object(s1_go);
                retire_object(b2_go);
                retire_object(b1_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10b. Repeated transient upload failures on MergedBatch do NOT count toward miss_streak cooldown,
            // including when the upload failure occurs on the 3rd miss right after 2 real invalidations.
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [b1_go, b1_rt, b1_cr] = add_cr(c_rt, mat1, tri_mesh);
                auto [b2_go, b2_rt, b2_cr] = add_cr(c_rt, mat1, tri_mesh);
                (void)b2_rt;

                for (int f = 0; f < 4; ++f) {
                    dev.fail_write_buffer_at = 1;
                    const int dc = dev.draw_calls;
                    draw_canvas_tree(canvas, true, ~0u);
                    expect_eq(dev.draw_calls, dc, "failed MergedBatch VB upload submits 0 draws");
                }
                // Next clean frame must build immediately (no miss_streak cooldown), and frame after promotes!
                const int dc_ok = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc_ok + 1, "first clean frame after upload failures builds and draws");
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                          "build_incomplete failures did not trigger miss_streak cooldown (promotes immediately)");

                // 3rd-miss edge case: 2 real invalidations (miss_streak = 2), then a 3rd invalidation whose
                // transient upload fails must NOT enter cooldown. Mutate root size_delta (not leaf b1_rt,
                // which now updates MergedBatch in place without invalidating the canvas).
                c_rt->size_delta.x += 1.0f;
                c_rt->mark_transform_changed();
                draw_canvas_tree(canvas, true, ~0u);  // miss 1 -> miss_streak = 1, valid = true
                c_rt->size_delta.x += 1.0f;
                c_rt->mark_transform_changed();
                draw_canvas_tree(canvas, true, ~0u);  // miss 2 -> miss_streak = 2, valid = true
                c_rt->size_delta.x += 1.0f;
                c_rt->mark_transform_changed();
                dev.fail_write_buffer_at = 1;
                const int dc_fail3 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);  // 3rd miss with upload failure -> must NOT enter cooldown
                expect_eq(dev.draw_calls, dc_fail3, "3rd miss with failed upload submits 0 draws");

                // Static from here: next frame must build immediately, and the frame after must promote!
                const int dc_rec = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc_rec + 1, "frame after failed 3rd miss builds cleanly");
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                          "upload failure on 3rd miss did not enter cooldown (promotes on next unchanged frame)");

                retire_object(b2_cr);
                retire_object(b1_cr);
                retire_object(canvas);
                retire_object(b2_go);
                retire_object(b1_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10c. Multi-submesh RawTransient index upload failure during build marks cache incomplete.
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [m_go, m_rt, m_cr] = add_cr(c_rt, mat1, multi_mesh);
                (void)m_rt;
                m_cr->ensure_data().materials.push_back(mat2);

                // Write 1 = shared VB, Write 2 = submesh 0 IB (fails), Write 3 = submesh 1 IB (succeeds).
                dev.fail_write_buffer_at = 2;
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0 + 1, "multi-submesh index upload failure drops only failing submesh");

                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1 + 2, "multi-submesh rebuilds next frame and draws both submeshes");

                retire_object(m_cr);
                retire_object(canvas);
                retire_object(m_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10d. Mask push upload failure during build (leaves cache incomplete so next frame draws push+child+pop)
            // and during replay on SingleSubmesh fallback (must skip pop when push fails).
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [m_go, m_rt, m_cr] = add_cr(c_rt, mat1, tri_mesh);
                m_cr->set_has_pop_instruction(true);
                m_cr->ensure_data().pop_materials.push_back(mask_pop_mat);
                auto [ch_go, ch_rt, ch_cr] = add_cr(m_rt, mat2, tri_mesh);
                (void)ch_rt;

                // Build-time Mask push failure: push fails -> child draws -> pop skipped; cache cleared.
                dev.fail_write_buffer_at = 1;
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0 + 1,
                          "Mask push upload failure during build skips pop and draws only child");

                // Next frame: rebuilds cleanly; fail write #1 (m_cr's geometry_pool IB alloc on same_state) so push
                // falls back to transient upload and succeeds, leaving m_cr unpromoted to exercise replay fallback.
                dev.fail_write_buffer_at = 1;
                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1 + 3,
                          "next frame after Mask push build failure rebuilds and draws push + child + pop");

                // Replay-time SingleSubmesh Mask push failure: push fails -> child draws -> pop MUST be skipped!
                dev.fail_write_buffer_at = 1;
                const int dc2 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc2 + 1,
                          "replay_canvas_cache skips Mask pop when SingleSubmesh push upload fails");

                // Next replay frame succeeds normally (push + child + pop = 3 draws).
                const int dc3 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc3 + 3, "subsequent replay draws full Mask push + child + pop");

                retire_object(ch_cr);
                retire_object(m_cr);
                retire_object(canvas);
                retire_object(ch_go);
                retire_object(m_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10e2. Multi-submesh Mask replay uploads the shared vertex buffer ONCE per pass and skips the whole
            // pass (plus pop) if that upload fails, matching the uncached walk (0 draws instead of 3).
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [m_go, m_rt, m_cr] = add_cr(c_rt, mat1, multi_mesh);
                (void)m_rt;
                m_cr->ensure_data().materials.push_back(mat2);
                m_cr->set_has_pop_instruction(true);
                m_cr->ensure_data().pop_materials.push_back(mask_pop_mat);
                m_cr->ensure_data().pop_materials.push_back(mask_pop_mat);

                // Frame 1: clean build (2 push submeshes + 2 pop submeshes = 4 draws).
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0 + 4,
                          "multi-submesh Mask initial build draws 2 push + 2 pop submeshes");

                // Frame 2 (replay): fail write #1 (shared push VB) -> skips BOTH push submeshes AND BOTH pop submeshes!
                dev.fail_write_buffer_at = 1;
                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1,
                          "multi-submesh Mask replay draws 0 when shared push VB upload fails (matches uncached walk)");

                // Frame 3 (replay): clean replay uploads shared VB once per pass (2 VBs + 4 IBs = 6 writes, 4 draws).
                const int w2 = dev.write_buffer_calls;
                const int dc2 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc2 + 4, "multi-submesh Mask replay recovers all 4 draws");
                expect_eq(dev.write_buffer_calls, w2 + 6,
                          "multi-submesh Mask replay uploads shared VB once per pass (2 VBs + 4 IBs = 6 writes)");

                // Frame 4 (replay): fail write #4 (shared pop VB after 1 push VB + 2 push IBs) -> skips BOTH pop draws.
                dev.fail_write_buffer_at = 4;
                const int dc3 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc3 + 2,
                          "multi-submesh Mask replay skips entire pop pass when shared pop VB upload fails");

                retire_object(m_cr);
                retire_object(canvas);
                retire_object(m_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10e. Replay-time RawTransient Mask push failure (ui.cpp:1353 path): must skip Mask pop.
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [m_go, m_rt, m_cr] = add_cr(c_rt, mat1, raw_mesh);
                m_cr->set_has_pop_instruction(true);
                m_cr->ensure_data().pop_materials.push_back(mask_pop_mat);
                auto [ch_go, ch_rt, ch_cr] = add_cr(m_rt, mat2, tri_mesh);
                (void)ch_rt;

                // Frame 1: clean build (push + child + pop = 3 draws).
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0 + 3, "RawTransient Mask initial build draws push + child + pop");

                // Frame 2 (replay): fail write #1 (Mask push RawTransient VB upload) -> pop must be skipped!
                dev.fail_write_buffer_at = 1;
                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1 + 1,
                          "replay_canvas_cache skips Mask pop when RawTransient push upload fails");

                // Frame 3 (replay): succeeds cleanly -> push + child + pop = 3 draws.
                const int dc2 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc2 + 3, "RawTransient Mask replay recovers on next frame");

                retire_object(ch_cr);
                retire_object(m_cr);
                retire_object(canvas);
                retire_object(ch_go);
                retire_object(m_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10e2. Multi-submesh Mask replay uploads the shared vertex buffer ONCE per pass and skips the whole
            // pass (plus pop) if that upload fails, matching the uncached walk (0 draws instead of 3).
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [m_go, m_rt, m_cr] = add_cr(c_rt, mat1, multi_mesh);
                (void)m_rt;
                m_cr->ensure_data().materials.push_back(mat2);
                m_cr->set_has_pop_instruction(true);
                m_cr->ensure_data().pop_materials.push_back(mask_pop_mat);
                m_cr->ensure_data().pop_materials.push_back(mask_pop_mat);

                // Frame 1: clean build (2 push submeshes + 2 pop submeshes = 4 draws).
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0 + 4,
                          "multi-submesh Mask initial build draws 2 push + 2 pop submeshes");

                // Frame 2 (replay): fail write #1 (shared push VB) -> skips BOTH push submeshes AND BOTH pop submeshes!
                dev.fail_write_buffer_at = 1;
                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1,
                          "multi-submesh Mask replay draws 0 when shared push VB upload fails (matches uncached walk)");

                // Frame 3 (replay): clean replay uploads shared VB once per pass (2 VBs + 4 IBs = 6 writes, 4 draws).
                const int w2 = dev.write_buffer_calls;
                const int dc2 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc2 + 4, "multi-submesh Mask replay recovers all 4 draws");
                expect_eq(dev.write_buffer_calls, w2 + 6,
                          "multi-submesh Mask replay uploads shared VB once per pass (2 VBs + 4 IBs = 6 writes)");

                // Frame 4 (replay): fail write #4 (shared pop VB after 1 push VB + 2 push IBs) -> skips BOTH pop draws.
                dev.fail_write_buffer_at = 4;
                const int dc3 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc3 + 2,
                          "multi-submesh Mask replay skips entire pop pass when shared pop VB upload fails");

                retire_object(m_cr);
                retire_object(canvas);
                retire_object(m_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 10f. create_buffer failure during transient ring overflow also marks build_incomplete.
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [b1_go, b1_rt, b1_cr] = add_cr(c_rt, mat1, tri_mesh);
                auto [b2_go, b2_rt, b2_cr] = add_cr(c_rt, mat1, tri_mesh);
                (void)b1_rt; (void)b2_rt;

                // Fill the 4 MiB vertex ring to within 64 bytes while fences are incomplete so the next
                // 224-byte MergedBatch upload must allocate a new ring via create_buffer().
                dev.fences_complete = false;
                std::vector<uint8_t> fill(size_t(3) << 20, 0x5Au);
                gfx::Buffer* tmp_buf = nullptr;
                uint32_t tmp_off = 0;
                expect(upload_transient_bytes(gfx::BufferKind::Vertex, fill.data(), fill.size(), tmp_buf, tmp_off),
                       "ring fill chunk succeeds");
                const size_t used = size_t(tmp_off) + fill.size();
                constexpr size_t kRingCap = size_t(4) << 20;
                if (used + 64 < kRingCap) {
                    const size_t pad = (kRingCap - used - 64) & ~size_t(15);
                    if (pad > 0) {
                        std::vector<uint8_t> tail(pad, 0x5Au);
                        expect(upload_transient_bytes(gfx::BufferKind::Vertex, tail.data(), tail.size(), tmp_buf,
                                                      tmp_off),
                               "ring tail fill leaves < 80 bytes free");
                    }
                }

                dev.fail_create_buffer_at = 1;
                const int dc0 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc0, "create_buffer failure during build drops draw");

                dev.fences_complete = true;
                const int dc1 = dev.draw_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, dc1 + 1,
                          "next frame after create_buffer build failure rebuilds and draws");

                retire_object(b2_cr);
                retire_object(b1_cr);
                retire_object(canvas);
                retire_object(b2_go);
                retire_object(b1_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 11a. In-place MergedBatch member updates (mesh_version, color, leaf RectTransform) do NOT
            // invalidate sibling SingleSubmesh spans or trigger miss_streak cooldown, and re-promote once calm.
            {
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [b1_go, b1_rt, b1_cr] = add_cr(c_rt, mat1, tri_mesh);
                auto [b2_go, b2_rt, b2_cr] = add_cr(c_rt, mat1, tri_mesh);
                auto [s1_go, s1_rt, s1_cr] = add_cr(c_rt, mat2, tri_mesh);
                (void)b2_rt;
                (void)s1_rt;

                // Frame 1 builds, Frame 2 promotes both the MergedBatch (b1+b2) and SingleSubmesh (s1).
                draw_canvas_tree(canvas, true, ~0u);
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                          "11a: MergedBatch + sibling SingleSubmesh promote 2 VB spans");

                // Mutate b1 for 5 consecutive frames (mesh, color, leaf transform): s1 stays promoted
                // (spans stays >= cv0 + 1), canvas never enters cooldown, and only the MergedBatch uploads.
                for (int f = 0; f < 5; ++f) {
                    if (f % 3 == 0) {
                        const Vector3 shifted[4] = {{float(f + 1), 0, 0}, {10.0f + float(f + 1), 0, 0},
                                                    {10.0f + float(f + 1), 10, 0}, {float(f + 1), 10, 0}};
                        tri_mesh->set_channel(0, gfx::AttribFormat::Float32, 3,
                                              reinterpret_cast<const uint8_t*>(shifted), 4);
                        b1_cr->set_mesh(tri_mesh);
                    } else if (f % 3 == 1) {
                        b1_cr->set_color({1.0f, 0.5f, 0.25f * float(f), 1.0f});
                    } else {
                        b1_rt->anchored_position.x += 2.0f;
                        b1_rt->mark_transform_changed();
                    }
                    const int w_before = dev.write_buffer_calls;
                    const int dc_before = dev.draw_calls;
                    draw_canvas_tree(canvas, true, ~0u);
                    expect_eq(dev.draw_calls, dc_before + 2, "11a: in-place MergedBatch update still draws both");
                    expect_eq(dev.write_buffer_calls, w_before + 2,
                              "11a: only dirty MergedBatch uploads VB+IB (sibling SingleSubmesh untouched)");
                    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 1,
                              "11a: sibling SingleSubmesh VB span stays promoted while MergedBatch animates");
                }

                // Once calm: next frame re-promotes the MergedBatch span, frame after replays with 0 writes.
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                          "11a: calm MergedBatch re-promotes immediately without cooldown");
                const int w_calm = dev.write_buffer_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.write_buffer_calls, w_calm, "11a: re-promoted canvas replays with 0 buffer writes");

                retire_object(s1_cr);
                retire_object(b2_cr);
                retire_object(b1_cr);
                retire_object(canvas);
                retire_object(s1_go);
                retire_object(b2_go);
                retire_object(b1_go);
                retire_object(c_go);
                flush_graveyard();
            }

            // 11b. Per-root-canvas structure generation isolates SetActive/component edits to the owning canvas.
            {
                auto [a_go, a_rt, canvas_a] = make_canvas();
                auto [a1_go, a1_rt, a1_cr] = add_cr(a_rt, mat1, tri_mesh);
                auto [a2_go, a2_rt, a2_cr] = add_cr(a_rt, mat1, tri_mesh);
                (void)a1_rt;
                (void)a2_rt;

                auto [b_go, b_rt, canvas_b] = make_canvas();
                auto [b1_go, b1_rt, b1_cr] = add_cr(b_rt, mat1, tri_mesh);
                auto [b2_go, b2_rt, b2_cr] = add_cr(b_rt, mat1, tri_mesh);
                (void)b1_rt;
                (void)b2_rt;

                draw_canvas_tree(canvas_a, true, ~0u);
                draw_canvas_tree(canvas_a, true, ~0u);
                draw_canvas_tree(canvas_b, true, ~0u);
                draw_canvas_tree(canvas_b, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, cv0 + 2,
                          "11b: both independent canvases promote 1 VB span each");

                // Toggle SetActive on a child of canvas A: only A invalidates; B replays with 0 writes!
                a2_go->set_active_self(false);
                const int w_b = dev.write_buffer_calls;
                draw_canvas_tree(canvas_b, true, ~0u);
                expect_eq(dev.write_buffer_calls, w_b,
                          "11b: SetActive inside canvas A does not invalidate unrelated canvas B");
                const int w_a = dev.write_buffer_calls;
                draw_canvas_tree(canvas_a, true, ~0u);
                expect(dev.write_buffer_calls > w_a, "11b: SetActive inside canvas A invalidates canvas A");

                retire_object(b2_cr);
                retire_object(b1_cr);
                retire_object(canvas_b);
                retire_object(b2_go);
                retire_object(b1_go);
                retire_object(b_go);
                retire_object(a2_cr);
                retire_object(a1_cr);
                retire_object(canvas_a);
                retire_object(a2_go);
                retire_object(a1_go);
                retire_object(a_go);
                flush_graveyard();
            }

            // 11c. CachedDrawBinding updates _Time and _WorldSpaceCameraPos incrementally without stale values.
            {
                auto* dyn_shader = new Shader();
                dyn_shader->data = std::make_shared<ShaderData>();
                SubShader dsub;
                ShaderPass dpass;
                dpass.type = 0;
                ProgramVariant dvs;
                dvs.materialized = true;
                dvs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                {
                    CBLayout cb0;
                    cb0.name = "UnityPerDraw";
                    cb0.slot = 0;
                    cb0.size = 96;
                    CBParam o2w;
                    o2w.prop = property_id("unity_ObjectToWorld");
                    o2w.name = "unity_ObjectToWorld";
                    o2w.offset = 0;
                    o2w.type = 0;
                    o2w.rows = 4;
                    o2w.columns = 4;
                    o2w.matrix = true;
                    cb0.params.push_back(std::move(o2w));

                    CBParam tm;
                    tm.prop = property_id("_Time");
                    tm.name = "_Time";
                    tm.offset = 64;
                    tm.type = 0;
                    tm.rows = 4;
                    tm.columns = 1;
                    cb0.params.push_back(std::move(tm));

                    CBParam cp;
                    cp.prop = property_id("_WorldSpaceCameraPos");
                    cp.name = "_WorldSpaceCameraPos";
                    cp.offset = 80;
                    cp.type = 0;
                    cp.rows = 4;
                    cp.columns = 1;
                    cb0.params.push_back(std::move(cp));

                    dvs.cbs.push_back(std::move(cb0));
                }
                ProgramVariant dps;
                dps.materialized = true;
                dps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                dpass.vs.variants.push_back(std::move(dvs));
                dpass.ps.variants.push_back(std::move(dps));
                dsub.passes.push_back(std::move(dpass));
                dyn_shader->data->subshaders.push_back(std::move(dsub));

                auto* dmat = new Material();
                dmat->shader = dyn_shader;
                auto [c_go, c_rt, canvas] = make_canvas();
                auto [s_go, s_rt, s_cr] = add_cr(c_rt, dmat, tri_mesh);
                (void)s_rt;

                const double saved_time = player::state.time;
                const double saved_load_time = player::state.level_load_time;
                player::state.level_load_time = 0.0;
                player::state.time = 2.0;

                draw_canvas_tree(canvas, true, ~0u);  // build
                draw_canvas_tree(canvas, true, ~0u);  // promote + build CachedDrawBinding
                expect(dev.last_vs_cb0.size() >= 96, "11c: VS CB0 captured 96 bytes");
                float t_y = 0.0f, cam_w = 0.0f;
                std::memcpy(&t_y, dev.last_vs_cb0.data() + 68, 4);
                std::memcpy(&cam_w, dev.last_vs_cb0.data() + 92, 4);
                expect_near(t_y, 2.0f, 1e-4f, "11c: initial _Time.y == 2.0");
                expect_near(cam_w, 1.0f, 1e-4f, "11c: overlay _WorldSpaceCameraPos.w == 1.0");

                player::state.time = 5.5;
                draw_canvas_tree(canvas, true, ~0u);  // cached replay updates _Time incrementally
                std::memcpy(&t_y, dev.last_vs_cb0.data() + 68, 4);
                expect_near(t_y, 5.5f, 1e-4f, "11c: cached replay updates _Time.y to 5.5");

                // A custom reflected view keeps its eye fixed even if the camera Transform moves.
                GameObject camera_go;
                Transform camera_transform;
                Camera camera;
                camera_go.add_component(&camera_transform);
                camera_go.add_component(&camera);
                Camera* saved_camera = detail::g_current;
                detail::g_current = &camera;
                camera.has_custom_world_to_camera = true;
                camera.custom_world_to_camera = Matrix4::identity();
                camera.custom_world_to_camera.m[5] = -1.0f;
                camera.custom_world_to_camera.m[12] = -2.0f;
                camera.custom_world_to_camera.m[13] = 3.0f;
                camera.custom_world_to_camera.m[14] = 4.0f;
                auto check_eye = [&](float x, float y, float z) {
                    draw_canvas_tree(canvas, true, ~0u);
                    float eye[3];
                    std::memcpy(eye, dev.last_vs_cb0.data() + 80, sizeof(eye));
                    expect_near(eye[0], x, 1e-4f, "11c: cached camera x");
                    expect_near(eye[1], y, 1e-4f, "11c: cached camera y");
                    expect_near(eye[2], z, 1e-4f, "11c: cached camera z");
                };
                check_eye(2, 3, -4);
                camera_transform.set_local_position({7, 8, 9});
                check_eye(2, 3, -4);
                camera.has_custom_world_to_camera = false;
                camera_transform.set_local_position({4, 5, 6});
                check_eye(4, 5, 6);
                detail::g_current = saved_camera;

                player::state.time = saved_time;
                player::state.level_load_time = saved_load_time;

                retire_object(s_cr);
                retire_object(canvas);
                retire_object(s_go);
                retire_object(c_go);
                retire_object(dmat);
                retire_object(dyn_shader);
                flush_graveyard();
            }

            retire_object(multi_mesh);
            retire_object(raw_mesh);
            retire_object(tri_mesh);
            retire_object(mask_pop_mat);
            retire_object(mat2);
            retire_object(mat1);
            retire_object(ui_shader);
            flush_graveyard();
        }

        // 10. PropertySheet::layout_version/find_index and PassDrawPlan / submit_plain_sprite_draw:
        // verifies in-place float updates, camera matrix updates, dynamic PassState updates,
        // sprite texture swaps, and global property invalidation produce exact CB/texture/state output.
        {
            PropertySheet ps;
            const int32_t p_wind = property_id("_TestPlanWind");
            const int32_t p_color = property_id("_TestPlanColor");
            const int32_t p_blend = property_id("_TestPlanSrcBlend");
            const int32_t p_global = property_id("_TestPlanGlobal");
            const uint64_t lv0 = ps.layout_version();
            ps.set_float(p_wind, 0.25f);
            const uint64_t lv1 = ps.layout_version();
            expect(lv1 > lv0, "insert bumps PropertySheet::layout_version");
            const size_t wind_idx = ps.find_index(p_wind);
            expect(wind_idx != SIZE_MAX, "find_index locates inserted property");
            ps.set_float(p_wind, 0.75f);
            expect_eq(ps.layout_version(), lv1, "in-place float update preserves layout_version");
            expect_eq(ps.find_index(p_wind), wind_idx, "in-place float update preserves find_index");
            const float vec_val[4] = {1.0f, 2.0f, 3.0f, 4.0f};
            ps.set_vector(p_wind, vec_val);
            expect(ps.layout_version() > lv1, "type switch (Float -> Vector) bumps layout_version");
            const uint64_t lv2 = ps.layout_version();
            expect(ps.erase(p_wind), "erase returns true for existing property");
            expect(ps.layout_version() > lv2, "erase bumps layout_version");
            expect_eq(ps.find_index(p_wind), SIZE_MAX, "find_index returns SIZE_MAX after erase");

            auto* sh = new Shader();
            sh->data = std::make_shared<ShaderData>();
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            pass.state.src.prop = p_blend;
            pass.state.src.value = 5.0f;  // SrcAlpha default
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            {
                CBLayout cb0;
                cb0.name = "UnityPerDraw";
                cb0.slot = 0;
                cb0.size = 160;
                CBParam o2w;
                o2w.prop = property_id("unity_ObjectToWorld");
                o2w.name = "unity_ObjectToWorld";
                o2w.offset = 0;
                o2w.rows = 4;
                o2w.columns = 4;
                o2w.matrix = true;
                cb0.params.push_back(o2w);
                CBParam vp;
                vp.prop = property_id("unity_MatrixVP");
                vp.name = "unity_MatrixVP";
                vp.offset = 64;
                vp.rows = 4;
                vp.columns = 4;
                vp.matrix = true;
                vp.row_major = true;
                cb0.params.push_back(vp);
                CBParam rc;
                rc.prop = property_id("_RendererColor");
                rc.name = "_RendererColor";
                rc.offset = 128;
                rc.rows = 4;
                rc.columns = 1;
                cb0.params.push_back(rc);
                CBParam ea;
                ea.prop = property_id("_EnableExternalAlpha");
                ea.name = "_EnableExternalAlpha";
                ea.offset = 144;
                ea.rows = 1;
                ea.columns = 1;
                cb0.params.push_back(ea);
                vs.cbs.push_back(std::move(cb0));
            }
            ProgramVariant fsv;
            fsv.materialized = true;
            fsv.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            {
                CBLayout cb0;
                cb0.name = "$Globals";
                cb0.slot = 0;
                cb0.size = 48;
                CBParam wind_p;
                wind_p.prop = p_wind;
                wind_p.name = "_TestPlanWind";
                wind_p.offset = 0;
                wind_p.rows = 1;
                cb0.params.push_back(wind_p);
                CBParam col_p;
                col_p.prop = p_color;
                col_p.name = "_TestPlanColor";
                col_p.offset = 16;
                col_p.rows = 4;
                cb0.params.push_back(col_p);
                CBParam gl_p;
                gl_p.prop = p_global;
                gl_p.name = "_TestPlanGlobal";
                gl_p.offset = 32;
                gl_p.rows = 1;
                cb0.params.push_back(gl_p);
                fsv.cbs.push_back(std::move(cb0));
                TexBinding tb;
                tb.prop = property_id("_MainTex");
                tb.name = "_MainTex";
                tb.slot = 0;
                tb.sampler_slot = 0;
                fsv.textures.push_back(tb);
            }
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(fsv));
            sub.passes.push_back(std::move(pass));
            sh->data->subshaders.push_back(std::move(sub));

            auto* mat = new Material();
            mat->shader = sh;
            mat->props.set_float(p_wind, 0.5f);
            const float c1[4] = {0.2f, 0.4f, 0.6f, 0.8f};
            mat->props.set_vector(p_color, c1);
            mat->props.set_float(p_blend, 5.0f);

            Texture2D* texA = make_1x1_rgba_texture(10);
            Texture2D* texB = make_1x1_rgba_texture(20);
            gfx::DrawCall call;
            call.index_count = 6;
            call.topology = gfx::Topology::Triangles;

            auto read_f = [](const std::vector<uint8_t>& buf, size_t off) -> float {
                float v = 0.0f;
                if (off + 4 <= buf.size()) std::memcpy(&v, buf.data() + off, 4);
                return v;
            };

            set_render_matrices(Matrix4::identity(), Matrix4::identity(), Matrix4::identity());
            Matrix4 w1 = Matrix4::identity();
            w1.m[12] = 3.0f;
            w1.m[13] = 4.0f;
            expect(submit_plain_sprite_draw(mat, texA, w1, call), "first submit_plain_sprite_draw succeeds");
            float wx = 0.0f, wy = 0.0f;
            expect(read_last_vs_world_xy(dev, wx, wy), "VS CB0 has world matrix");
            expect_near(wx, 3.0f, 1e-5f, "VS world.x matches first draw");
            expect_near(wy, 4.0f, 1e-5f, "VS world.y matches first draw");
            expect_near(read_f(dev.last_vs_cb0, 128), 1.0f, 1e-5f, "plain sprite _RendererColor.r is 1");
            expect_near(read_f(dev.last_vs_cb0, 144), 0.0f, 1e-5f, "plain sprite _EnableExternalAlpha is 0");
            expect_near(read_f(dev.last_ps_cb0, 0), 0.5f, 1e-5f, "PS _TestPlanWind matches initial value");
            expect_near(read_f(dev.last_ps_cb0, 20), 0.4f, 1e-5f, "PS _TestPlanColor.g matches initial value");
            expect_near(read_f(dev.last_ps_cb0, 32), 0.0f, 1e-5f, "PS unset _TestPlanGlobal is 0");
            expect(dev.last_ps_tex[0] == texA->gpu(), "PS _MainTex bound to texA");
            expect_eq(int(dev.last_state.blend.src), 5, "dynamic PassState src blend initial value");

            // In-place material float + blend state change + different world & texture + camera move:
            mat->props.set_float(p_wind, 1.75f);
            mat->props.set_float(p_blend, 1.0f);  // One
            Matrix4 view2 = Matrix4::identity();
            view2.m[12] = 7.0f;
            set_render_matrices(view2, Matrix4::identity(), Matrix4::identity());
            Matrix4 w2 = Matrix4::identity();
            w2.m[12] = -2.0f;
            w2.m[13] = 9.0f;
            expect(submit_plain_sprite_draw(mat, texB, w2, call), "second submit_plain_sprite_draw succeeds");
            expect(read_last_vs_world_xy(dev, wx, wy), "VS CB0 has updated world matrix");
            expect_near(wx, -2.0f, 1e-5f, "VS world.x updated on cache hit");
            expect_near(wy, 9.0f, 1e-5f, "VS world.y updated on cache hit");
            // Row-major VP: row 0 col 3 (offset 64 + 3*4 = 76) holds view2.m[12] = 7.0f.
            expect_near(read_f(dev.last_vs_cb0, 76), 7.0f, 1e-5f, "row-major unity_MatrixVP updated when camera moved");
            expect_near(read_f(dev.last_ps_cb0, 0), 1.75f, 1e-5f, "PS _TestPlanWind updated in place");
            expect(dev.last_ps_tex[0] == texB->gpu(), "PS _MainTex switched to texB");
            expect_eq(int(dev.last_state.blend.src), 1, "dynamic PassState src blend updated to 1");

            // Adding a global property that was previously unset invalidates and picks up the new value.
            global_properties().set_float(p_global, 42.0f);
            expect(submit_plain_sprite_draw(mat, texB, w2, call), "third submit_plain_sprite_draw picks up new global");
            expect_near(read_f(dev.last_ps_cb0, 32), 42.0f, 1e-5f, "PS _TestPlanGlobal picked up after global set");
            global_properties().erase(p_global);

            retire_object(texB);
            retire_object(texA);
            retire_object(mat);
            retire_object(sh);
            flush_graveyard();
        }

        // 11. PassDrawPlan review regression tests (from pr359_repro):
        //     - shortened material array clears vacated elements
        //     - VS texture bind materializes lazy texture before PS _TexelSize reads it
        //     - non-texture sprite overrides (_Flip) shadow material textures & derived _TexelSize
        //     - unused shader fallback is not allocated eagerly and failed fallback is not cached
        //     - global texture snapshot uses instance_id + ST bits (no dangling Texture* on retire)
        {
            struct LazySampleTexture final : Texture {
                LazySampleTexture() : Texture(ClassID::Texture, DeferRegister{}) {}
                gfx::Texture* gpu() override {
                    loaded = true;
                    return &device_texture;
                }
                void sampled_size(int& w, int& h) const override { w = h = loaded ? 2048 : 4096; }
                bool loaded = false;
                gfx::Texture device_texture;
            };
            auto cb_float = [](const std::vector<uint8_t>& bytes, size_t offset) -> float {
                float result = 0.0f;
                if (offset + sizeof(result) <= bytes.size())
                    std::memcpy(&result, bytes.data() + offset, sizeof(result));
                return result;
            };
            auto float4_cb = [](const char* name, int count = 0) -> CBLayout {
                CBParam cp;
                cp.prop = property_id(name);
                cp.name = name;
                cp.rows = 4;
                cp.array_size = count;
                CBLayout result;
                result.slot = 0;
                result.size = 16 * std::max(count, 1);
                result.params.push_back(cp);
                return result;
            };
            auto single_pass = [&](CountingDevice& d) -> ShaderPass {
                ShaderPass pass;
                auto add_stage = [&](StageProgram& stage, gfx::Stage kind) {
                    ProgramVariant variant;
                    variant.materialized = true;
                    variant.program = std::shared_ptr<gfx::Program>(d.create_program(kind, nullptr, 0, nullptr));
                    stage.variants.push_back(std::move(variant));
                };
                add_stage(pass.vs, gfx::Stage::Vertex);
                add_stage(pass.ps, gfx::Stage::Fragment);
                return pass;
            };
            auto set_pass = [](Shader& shader, ShaderPass pass) {
                shader.data = std::make_shared<ShaderData>();
                SubShader sub;
                sub.passes.push_back(std::move(pass));
                shader.data->subshaders.push_back(std::move(sub));
            };
            auto tex_binding = [](const char* name) -> TexBinding {
                TexBinding tex;
                tex.prop = property_id(name);
                tex.name = name;
                tex.slot = 0;
                return tex;
            };

            gfx::DrawCall call;
            call.index_count = 3;
            const Matrix4 identity = Matrix4::identity();

            // 11a. Shortened material array must clear vacated elements to zero.
            {
                auto* shader = new Shader();
                ShaderPass pass = single_pass(dev);
                pass.ps.variants[0].cbs.push_back(float4_cb("_Weights", 2));
                set_pass(*shader, std::move(pass));
                auto* mat = new Material();
                mat->shader = shader;
                const float initial[] = {1, 2, 3, 4, 5, 6, 7, 8};
                const float shortened[] = {9, 10, 11, 12};
                const int32_t weights = property_id("_Weights");
                mat->props.set_array(weights, initial, 8);
                submit_draw_call(mat, nullptr, nullptr, identity, true, call);
                expect_near(cb_float(dev.last_ps_cb0, 16), 5.0f, 1e-5f, "11a: initial array element");
                mat->props.set_array(weights, shortened, 4);
                submit_draw_call(mat, nullptr, nullptr, identity, true, call);
                expect_near(cb_float(dev.last_ps_cb0, 16), 0.0f, 1e-5f,
                            "11a: shortened array clears its old second element");
                retire_object(mat);
                retire_object(shader);
                flush_graveyard();
            }

            // 11b. Stage-by-stage execution: VS texture bind materializes lazy texture before PS _TexelSize.
            {
                auto* shader = new Shader();
                ShaderPass pass = single_pass(dev);
                pass.vs.variants[0].cbs.push_back(float4_cb("_MainTex_TexelSize"));
                pass.vs.variants[0].textures.push_back(tex_binding("_MainTex"));
                pass.ps.variants[0].cbs.push_back(float4_cb("_MainTex_TexelSize"));
                set_pass(*shader, std::move(pass));
                auto* mat = new Material();
                mat->shader = shader;
                LazySampleTexture lazy;
                submit_plain_sprite_draw(mat, &lazy, identity, call);
                expect_near(cb_float(dev.last_vs_cb0, 8), 4096.0f, 1e-5f,
                            "11b: VS texel size before first texture bind");
                expect_near(cb_float(dev.last_ps_cb0, 8), 2048.0f, 1e-5f,
                            "11b: PS texel size after VS texture bind materialized it");
                retire_object(mat);
                retire_object(shader);
                flush_graveyard();
            }

            // 11c. Sprite vector override (_Flip) shadows material texture & derived _Flip_TexelSize.
            {
                auto* shader = new Shader();
                ShaderPass pass = single_pass(dev);
                pass.ps.variants[0].cbs.push_back(float4_cb("_Flip_TexelSize"));
                pass.ps.variants[0].textures.push_back(tex_binding("_Flip"));
                set_pass(*shader, std::move(pass));
                auto* mat = new Material();
                mat->shader = shader;
                Texture2D* tex = make_1x1_rgba_texture(33);
                mat->props.set_texture(property_id("_Flip"), tex);
                submit_plain_sprite_draw(mat, tex, identity, call);
                expect_near(cb_float(dev.last_ps_cb0, 8), 4.0f, 1e-5f,
                            "11c: sprite vector override shadows _Flip as a texture");
                expect(dev.last_ps_tex[0] != tex->gpu(),
                       "11c: sprite vector override forces the _Flip texture fallback");
                retire_object(tex);
                retire_object(mat);
                retire_object(shader);
                flush_graveyard();
            }

            // 11d. Unused fallback is not allocated eagerly, and a failed fallback allocation is not cached.
            {
                auto* shader = new Shader();
                ShaderPass pass = single_pass(dev);
                pass.ps.variants[0].textures.push_back(tex_binding("_FallbackProbe"));
                set_pass(*shader, std::move(pass));
                ShaderProperty property;
                property.prop = property_id("_FallbackProbe");
                property.default_texture = "red";
                shader->data->properties.push_back(property);
                auto* mat = new Material();
                mat->shader = shader;
                Texture2D* tex = make_1x1_rgba_texture(33);
                gfx::Texture* uploaded = tex->gpu();
                mat->props.set_texture(property.prop, tex);
                gfx::inject_texture_failures(1);
                submit_draw_call(mat, nullptr, nullptr, identity, true, call);
                expect(dev.last_ps_tex[0] == uploaded, "11d: explicit texture binds during memory pressure");
                gfx::inject_texture_failures(0);
                mat->props.set_texture(property.prop, nullptr);
                submit_draw_call(mat, nullptr, nullptr, identity, true, call);
                expect(dev.last_ps_tex[0] != nullptr,
                       "11d: previously unused fallback allocates cleanly after memory recovers");
                retire_object(tex);
                retire_object(mat);
                retire_object(shader);
                flush_graveyard();
            }

            // 11e. Global texture snapshot uses instance_id + ST bits (safe across retirement + replacement).
            {
                const int32_t p_gtex = property_id("_TestPlanGlobalTex");
                auto* shader = new Shader();
                ShaderPass pass = single_pass(dev);
                pass.ps.variants[0].textures.push_back(tex_binding("_TestPlanGlobalTex"));
                set_pass(*shader, std::move(pass));
                auto* mat = new Material();
                mat->shader = shader;
                Texture2D* t1 = make_1x1_rgba_texture(44);
                Texture2D* t2 = make_1x1_rgba_texture(55);
                global_properties().set_texture(p_gtex, t1);
                submit_draw_call(mat, nullptr, nullptr, identity, true, call);
                expect(dev.last_ps_tex[0] == t1->gpu(), "11e: global texture t1 bound initially");
                // Retire t1 and replace global property with t2; plan validation must not dereference dead t1.
                global_properties().set_texture(p_gtex, t2);
                retire_object(t1);
                flush_graveyard();
                submit_draw_call(mat, nullptr, nullptr, identity, true, call);
                expect(dev.last_ps_tex[0] == t2->gpu(), "11e: global texture t2 bound cleanly after t1 retired");
                global_properties().erase(p_gtex);
                retire_object(t2);
                retire_object(mat);
                retire_object(shader);
                flush_graveyard();
            }

            // 12. cull_and_sort: ActiveRendererTable, TransformWorldCache, SpriteRenderer::CullCache,
            // packed sort keys, incremental prev_perm sort, ties, sorting_fudge, and out-of-range fallback.
            {
                auto* sh = new Shader();
                ShaderPass pass = single_pass(dev);
                CBLayout per_draw;
                per_draw.name = "UnityPerDraw";
                per_draw.slot = 0;
                per_draw.size = 64;
                CBParam world;
                world.name = "unity_ObjectToWorld";
                world.prop = property_id("unity_ObjectToWorld");
                world.rows = world.columns = 4;
                world.matrix = true;
                per_draw.params.push_back(world);
                pass.vs.variants[0].cbs.push_back(std::move(per_draw));
                pass.ps.variants[0].textures.push_back(tex_binding("_MainTex"));
                set_pass(*sh, std::move(pass));

                Texture2D* tx0 = make_1x1_rgba_texture(1);
                Texture2D* tx1 = make_1x1_rgba_texture(2);
                Texture2D* tx2 = make_1x1_rgba_texture(3);
                Texture2D* tx3 = make_1x1_rgba_texture(4);
                Texture2D* tx4 = make_1x1_rgba_texture(5);
                Texture2D* tx5 = make_1x1_rgba_texture(6);
                gfx::Texture* g0 = tx0->gpu();
                gfx::Texture* g1 = tx1->gpu();
                gfx::Texture* g2 = tx2->gpu();
                gfx::Texture* g3 = tx3->gpu();
                gfx::Texture* g4 = tx4->gpu();
                gfx::Texture* g5 = tx5->gpu();

                auto make_mat = [&](int queue, Texture2D* t) {
                    auto* m = new Material();
                    m->shader = sh;
                    m->render_queue = queue;
                    m->props.set_texture(property_id("_MainTex"), t);
                    return m;
                };
                Material* mat_op0 = make_mat(2000, tx0);
                Material* mat_op1 = make_mat(2000, tx1);
                Material* mat_tr2 = make_mat(3000, tx2);
                Material* mat_tr3 = make_mat(3000, tx3);
                Material* mat_tr4 = make_mat(3000, tx4);
                Material* mat_tr5 = make_mat(3000, tx5);

                auto make_named_go = [](const char* name) {
                    auto* go = new GameObject();
                    go->name = name;
                    return go;
                };

                auto* cam_go = make_named_go("cull_cam");
                auto* cam_tr = new Transform();
                cam_tr->local_position = {0, 0, -10};
                cam_go->add_component(cam_tr);
                auto* cam = new Camera();
                cam->orthographic = true;
                cam->orthographic_size = 5.0f;
                cam->near_clip = 0.1f;
                cam->far_clip = 100.0f;
                cam->culling_mask = 1u << 0;  // layer 0 only
                cam_go->add_component(cam);
                set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());

                auto make_sp_obj = [&](const char* name, Sprite* sp, Material* mat, Vector3 pos, int sort_order,
                                       Transform* parent = nullptr) {
                    auto* go = make_named_go(name);
                    auto* tr = new Transform();
                    tr->local_position = pos;
                    go->add_component(tr);
                    if (parent) tr->set_parent(parent, false);
                    auto* sr = make_sprite_renderer(go, sp, mat);
                    sr->sorting_order = sort_order;
                    return std::tuple<GameObject*, Transform*, SpriteRenderer*>{go, tr, sr};
                };

                Sprite* sp0 = make_quad_sprite(tx0); sp0->recompute_bounds();
                Sprite* sp1 = make_quad_sprite(tx1); sp1->recompute_bounds();
                Sprite* sp2 = make_quad_sprite(tx2); sp2->recompute_bounds();
                Sprite* sp3 = make_quad_sprite(tx3); sp3->recompute_bounds();
                Sprite* sp4 = make_quad_sprite(tx4); sp4->recompute_bounds();

                // 12a. ActiveRendererTable tracks MeshRenderer activity and layer changes.
                auto* mesh_go = make_named_go("cull_mesh");
                mesh_go->set_active_self(false);
                auto* mesh_tr = new Transform();
                mesh_go->add_component(mesh_tr);
                auto* mf = new MeshFilter();
                auto* tri = new Mesh();
                {
                    const Vector3 p[3] = {{-1, -1, 0}, {1, -1, 0}, {0, 1, 0}};
                    const uint32_t ix[3] = {0, 1, 2};
                    tri->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(p), 3, true);
                    tri->set_indices(0, 0, ix, 3, false, 0);
                }
                mf->shared_mesh = tri;
                mesh_go->add_component(mf);
                auto* mr = new MeshRenderer();
                mr->set_shared_material(0, mat_op0);
                mesh_go->add_component(mr);

                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 1);
                expect(dev.drawn_ps_tex0.empty(), "12a: inactive MeshRenderer is not drawn");

                mesh_go->set_active_self(true);
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 2);
                expect_eq(dev.drawn_ps_tex0.size(), size_t(1), "12a: activated MeshRenderer draws");
                expect(dev.drawn_ps_tex0[0] == g0, "12a: activated MeshRenderer binds expected texture");

                mesh_go->layer = 2;
                bump_layer_generation();
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 3);
                expect(dev.drawn_ps_tex0.empty(), "12a: layer-changed MeshRenderer excluded by camera mask");
                mesh_go->set_active_self(false);

                // 12b. TransformWorldCache + SpriteRenderer::CullCache invalidation on direct parent move & bounds edit.
                auto* parent_go = make_named_go("cull_parent");
                auto* parent_tr = new Transform();
                parent_tr->local_position = {0, 0, 0};
                parent_go->add_component(parent_tr);
                auto [cg, ct, csr] = make_sp_obj("cull_child", sp2, mat_tr2, {0, 0, 0}, 0, parent_tr);

                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 4);
                expect_eq(dev.drawn_ps_tex0.size(), size_t(1), "12b: child sprite inside frustum draws");
                parent_tr->set_local_position({50, 0, 0});
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 5);
                expect(dev.drawn_ps_tex0.empty(), "12b: direct parent transform move invalidates cached world AABB");
                parent_tr->set_local_position({0, 0, 0});
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 6);
                expect_eq(dev.drawn_ps_tex0.size(), size_t(1), "12b: moving parent back draws child again");
                csr->set_custom_bounds({80, 0, 0}, {1, 1, 1});
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 7);
                expect(dev.drawn_ps_tex0.empty(), "12b: set_custom_bounds invalidates cached world AABB");
                csr->reset_custom_bounds();
                cg->set_active_self(false);

                // 12c. Packed sort keys + incremental prev_perm sort + insertion sort + ties + out-of-range + fudge.
                auto [o0g, o0t, o0r] = make_sp_obj("op_near", sp0, mat_op0, {0, 0, 1.0f}, 10);
                auto [o1g, o1t, o1r] = make_sp_obj("op_far", sp1, mat_op1, {0, 0, 5.0f}, -10);
                auto [t2g, t2t, t2r] = make_sp_obj("tr_far", sp2, mat_tr2, {0, 0, 4.0f}, 0);
                auto [t3g, t3t, t3r] = make_sp_obj("tr_tie_a", sp3, mat_tr3, {0, 0, 0.0f}, 0);
                auto [t4g, t4t, t4r] = make_sp_obj("tr_tie_b", sp4, mat_tr4, {0, 0, 0.0f}, 0);

                const std::vector<gfx::Texture*> want1 = {g0, g1, g2, g3, g4};
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 8);
                expect(dev.drawn_ps_tex0 == want1, "12c: initial packed sort order (opaque ASC, transparent order/dist/tie)");

                // Second identical frame exercises prev_perm 0-inversion replay.
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 9);
                expect(dev.drawn_ps_tex0 == want1, "12c: unchanged frame prev_perm replay preserves exact draw order");

                // Swap t2 after t4 via sorting_order (few inversions -> insertion sort fast path).
                t2r->sorting_order = 5;
                const std::vector<gfx::Texture*> want2 = {g0, g1, g3, g4, g2};
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 10);
                expect(dev.drawn_ps_tex0 == want2, "12c: nearly-sorted insertion-sort path updates draw order exactly");

                // Out-of-range sorting_order (>32767 / <-32768) triggers cmp_full fallback accurately.
                t2r->sorting_order = -50000;
                t4r->sorting_order = 50000;
                const std::vector<gfx::Texture*> want3 = {g0, g1, g2, g3, g4};
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 11);
                expect(dev.drawn_ps_tex0 == want3, "12c: out-of-range sorting_order falls back to exact cmp_full order");

                // Particle sorting_fudge: lower sorting_fudge draws later (in front) among transparent renderers.
                t2r->sorting_order = 0;
                t4r->sorting_order = 0;
                auto* ps_go = make_named_go("cull_ps");
                auto* ps_tr = new Transform();
                ps_tr->local_position = {0, 0, 2.0f};  // dist = 12
                ps_go->add_component(ps_tr);
                auto* ps_sys = new particles::ParticleSystem();
                auto* ps_ren = new particles::ParticleSystemRenderer();
                ps_go->add_component(ps_sys);
                ps_go->add_component(ps_ren);
                ps_sys->edit().main.simulation_space = 1;
                ps_ren->set_shared_material(0, mat_tr5);
                ps_ren->sorting_order = 0;
                ps_ren->sorting_fudge = -5.0f;  // effective dist = 12 - 5 = 7 (< 10) -> draws after t3/t4
                {
                    particles::Particle p{};
                    p.position = {0, 0, 2.0f};
                    p.start_size = {1, 1, 1};
                    p.start_color = 0xffffffffu;
                    p.start_lifetime = 5.0f;
                    p.lifetime = 4.0f;
                    ps_sys->particles.push_back(p);
                    particles::sync_nonempty(ps_sys);
                }
                const std::vector<gfx::Texture*> want4 = {g0, g1, g2, g3, g4, g5};
                dev.drawn_ps_tex0.clear();
                render_camera_scene_components(cam, 12);
                expect(dev.drawn_ps_tex0 == want4, "12c: particle sorting_fudge shifts transparent draw order cleanly");

                // 12d. Only the last two submeshes belong to this renderer. The first is far offscreen.
                cam->culling_mask = 1u << 2;
                mesh_go->set_active_self(true);
                mesh_tr->local_position = {200, 0, 0};
                const Vector3 positions[] = {{99, -1, 0}, {101, -1, 0}, {100, 1, 0}, {-3, -1, 0}, {-1, -1, 0},
                                             {-2, 1, 0}, {1, -1, 0}, {3, -1, 0}, {2, 1, 0}};
                const uint32_t indices[] = {0, 1, 2, 2, 1, 0};
                tri->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(positions), 9);
                tri->set_indices(0, 0, indices, 3, true, 0);
                tri->set_indices(1, 0, indices, 3, true, 3);
                tri->set_indices(2, 0, indices, 6, true, 6);
                mr->set_shared_material(1, mat_op1);
                mr->first_submesh = 1;
                mr->batch_count = 2;
                auto draw_mesh = [&](int frame) {
                    dev.drawn_ps_tex0.clear();
                    dev.last_vs_cb0.clear();
                    render_camera_scene_components(cam, frame);
                };
                draw_mesh(13);
                expect(dev.drawn_ps_tex0 == std::vector<gfx::Texture*>{g0, g1} && dev.last_index_count == 6,
                       "12d: selected submeshes 1,2 draw with material slots 0,1");
                float wx = 0, wy = 0;
                expect(read_last_vs_world_xy(dev, wx, wy) && wx == 0, "12d: null root draws in world space");
                Vector3 center, extents;
                mr->compute_world_bounds(center, extents);
                expect(center.x == 0 && extents.x == 3, "12d: union includes only the member's two submeshes");

                auto* root_go = make_named_go("batch_root");
                auto* root = new Transform();
                root_go->add_component(root);
                mr->batch_root_id = root->instance_id;
                root->set_local_position({-100, 0, 0});
                draw_mesh(14);
                expect(dev.drawn_ps_tex0.empty(), "12d: unrelated visible submesh cannot keep a member in view");
                root->set_local_position({1, 0, 0});
                draw_mesh(15);
                expect(dev.drawn_ps_tex0.size() == 2 && read_last_vs_world_xy(dev, wx, wy) && wx == 1,
                       "12d: moving the batch root updates both culling and the submitted matrix");
                mr->first_submesh = 2;
                draw_mesh(16);
                expect(dev.drawn_ps_tex0.empty(), "12d: out-of-range batch does not draw the combined mesh");
                mr->batch_count = 0;
                mesh_tr->set_local_position({-2, 0, 0});
                draw_mesh(17);
                expect(dev.drawn_ps_tex0 == std::vector<gfx::Texture*>{g0, g1, g0} &&
                           read_last_vs_world_xy(dev, wx, wy) && wx == -2,
                       "12d: ordinary renderer keeps its transform, all submeshes and material fallback");
                mr->batch_count = 1;
                tri->set_indices(2, 0, indices, 3, false, 0);
                draw_mesh(18);
                expect(dev.drawn_ps_tex0.empty(), "12d: changing indices refreshes cached member bounds");

                for (GameObject* g : {ps_go, o0g, o1g, t2g, t3g, t4g, cg, parent_go, mesh_go, root_go, cam_go}) {
                    for (Component* c : g->components) retire_object(c);
                    retire_object(g);
                }
                for (Object* o : std::vector<Object*>{tri, sp0, sp1, sp2, sp3, sp4, mat_op0, mat_op1, mat_tr2, mat_tr3,
                                                      mat_tr4, mat_tr5, tx0, tx1, tx2, tx3, tx4, tx5, sh})
                    retire_object(o);
                flush_graveyard();
            }
        }

        // 12. Extended sprite batching: canonical_object_transform_with_flip DXBC scan, flip_is_identity gating,
        // and rotated affine vertex transform.
        {
            struct DxbcAsm {
                std::vector<uint32_t> code;
                static uint32_t swz(int x, int y, int z, int w) { return uint32_t(x | (y << 2) | (z << 4) | (w << 6)); }
                static std::vector<uint32_t> dst(uint32_t type, uint32_t reg, uint32_t mask = 0xf) {
                    return {2u | (0u << 2) | (mask << 4) | (type << 12) | (1u << 20), reg};
                }
                static std::vector<uint32_t> src(uint32_t type, uint32_t reg, uint32_t s = 0xE4) {
                    return {2u | (1u << 2) | (s << 4) | (type << 12) | (1u << 20), reg};
                }
                static std::vector<uint32_t> cb(uint32_t slot, uint32_t reg, uint32_t s = 0xE4) {
                    return {2u | (1u << 2) | (s << 4) | (8u << 12) | (2u << 20), slot, reg};
                }
                void op(uint32_t opcode, std::initializer_list<std::vector<uint32_t>> operands) {
                    std::vector<uint32_t> body;
                    for (auto& o : operands) body.insert(body.end(), o.begin(), o.end());
                    code.push_back(opcode | (uint32_t(body.size() + 1) << 24));
                    code.insert(code.end(), body.begin(), body.end());
                }
                std::vector<uint8_t> dxbc() const {
                    std::vector<uint32_t> shdr = {(1u << 16) | (4u << 4), uint32_t(code.size() + 3)};
                    shdr.insert(shdr.end(), code.begin(), code.end());
                    shdr.push_back(62u | (1u << 24));  // ret
                    uint32_t chunk = uint32_t(shdr.size() * 4), total = 36 + 8 + chunk;
                    std::vector<uint8_t> out(total, 0);
                    std::memcpy(out.data(), "DXBC", 4);
                    uint32_t hdr[4] = {1, total, 1, 36};
                    std::memcpy(&out[20], hdr, 16);
                    std::memcpy(&out[36], "SHDR", 4);
                    std::memcpy(&out[40], &chunk, 4);
                    std::memcpy(&out[44], shdr.data(), chunk);
                    return out;
                }
            };
            constexpr uint32_t kAdd = 0, kIf = 31, kEndIf = 21, kMad = 50, kMov = 54, kMul = 56;
            const uint32_t rep_x = DxbcAsm::swz(0, 0, 0, 0);
            const uint32_t rep_y = DxbcAsm::swz(1, 1, 1, 1);
            const uint32_t rep_z = DxbcAsm::swz(2, 2, 2, 2);

            // 12a. Standard UnityFlipSprite(IN.vertex, _Flip) + UnityObjectToClipPos (Sprites/Default pattern).
            {
                DxbcAsm a;
                a.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0)),
                            DxbcAsm::cb(0, 2, DxbcAsm::swz(0, 1, 0, 0))});
                a.op(kMov, {DxbcAsm::dst(2, 1, 0x3), DxbcAsm::src(1, 2, DxbcAsm::swz(0, 1, 0, 0))});  // unrelated
                a.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
                a.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
                a.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 1)});
                a.op(kAdd, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 1), DxbcAsm::cb(1, 3)});
                // Overwrite r0 later (valid reuse after flipped lanes are dead).
                a.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 1), DxbcAsm::cb(0, 0)});
                a.op(kMov, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 1)});
                auto blob = a.dxbc();
                uint8_t ord[3] = {9, 9, 9};
                expect(!canonical_object_transform(blob.data(), blob.size(), 0, 1, 0),
                       "12a: pure canonical_object_transform rejects _Flip-prefixed VS");
                expect(canonical_object_transform_with_flip(blob.data(), blob.size(), 0, 1, 0, 0, 2, 0, ord),
                       "12a: canonical_object_transform_with_flip accepts Sprites/Default _Flip pattern");
                expect(ord[0] == 1 && ord[1] == 0 && ord[2] == 2, "12a: exact evaluation order (y, x, z) extracted");
            }

            // 12b. FXC accumulator temp reuse (mul r1, r0.y, m1 -> mad r0, m0, r0.x, r1 -> mad r0 -> add r0) + .zw flip.
            {
                DxbcAsm a;
                a.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::cb(0, 2, DxbcAsm::swz(2, 3, 2, 2)),
                            DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0))});
                a.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
                a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
                a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
                a.op(kAdd, {DxbcAsm::dst(0, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
                a.op(kMov, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0)});
                auto blob = a.dxbc();
                expect(canonical_object_transform_with_flip(blob.data(), blob.size(), 0, 1, 0, 0, 2, 2),
                       "12b: accepts .zw _Flip packing and accumulator temp reuse (r1 -> r0)");
            }

            // 12c. Rejections: leaked flipped temp, clobbered flipped temp, swapped flip lanes, control flow.
            {
                // Leaked flipped r0.x read after matrix transform
                DxbcAsm leak;
                leak.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0)),
                               DxbcAsm::cb(0, 2, DxbcAsm::swz(0, 1, 0, 0))});
                leak.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
                leak.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
                leak.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 1)});
                leak.op(kAdd, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 1), DxbcAsm::cb(1, 3)});
                leak.op(kMov, {DxbcAsm::dst(2, 1), DxbcAsm::src(0, 0, rep_x)});
                auto b_leak = leak.dxbc();
                expect(!canonical_object_transform_with_flip(b_leak.data(), b_leak.size(), 0, 1, 0, 0, 2, 0),
                       "12c: rejects leaked flipped temp read after matrix transform");

                // Clobbered r0.y before matrix transform
                DxbcAsm clob;
                clob.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0)),
                               DxbcAsm::cb(0, 2, DxbcAsm::swz(0, 1, 0, 0))});
                clob.op(kMov, {DxbcAsm::dst(0, 0, 0x2), DxbcAsm::src(1, 2, rep_y)});
                clob.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
                clob.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
                clob.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 1)});
                clob.op(kAdd, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 1), DxbcAsm::cb(1, 3)});
                auto b_clob = clob.dxbc();
                expect(!canonical_object_transform_with_flip(b_clob.data(), b_clob.size(), 0, 1, 0, 0, 2, 0),
                       "12c: rejects clobbered flipped temp between flip mul and matrix");

                // Swapped flip swizzle (v.x * flip.y)
                DxbcAsm swap_f;
                swap_f.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0)),
                                 DxbcAsm::cb(0, 2, DxbcAsm::swz(1, 0, 0, 0))});
                swap_f.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
                swap_f.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
                swap_f.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 1)});
                swap_f.op(kAdd, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 1), DxbcAsm::cb(1, 3)});
                auto b_swap = swap_f.dxbc();
                expect(!canonical_object_transform_with_flip(b_swap.data(), b_swap.size(), 0, 1, 0, 0, 2, 0),
                       "12c: rejects mismatched _Flip component swizzle");

                // Control flow present
                DxbcAsm br;
                br.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0)),
                             DxbcAsm::cb(0, 2, DxbcAsm::swz(0, 1, 0, 0))});
                br.op(kIf, {DxbcAsm::src(0, 2, rep_x)});
                br.op(kEndIf, {});
                br.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
                br.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
                br.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 1)});
                br.op(kAdd, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 1), DxbcAsm::cb(1, 3)});
                auto b_br = br.dxbc();
                expect(!canonical_object_transform_with_flip(b_br.data(), b_br.size(), 0, 1, 0, 0, 2, 0),
                       "12c: rejects shader containing control flow");
            }

            // 12d. material_allows_cpu_transform_batching gates canonical_object_transform_with_flip on flip_is_identity.
            {
                auto* sh = new Shader();
                sh->data = std::make_shared<ShaderData>();
                SubShader sub;
                ShaderPass pass;
                {
                    ProgramVariant vs;
                    vs.materialized = true;
                    vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                    vs.canonical_object_transform = false;
                    vs.canonical_object_transform_with_flip = true;
                    vs.canonical_transform_order[0] = 0;
                    vs.canonical_transform_order[1] = 1;
                    vs.canonical_transform_order[2] = 2;
                    CBLayout cb0;
                    cb0.slot = 0;
                    cb0.size = 64;
                    CBParam o2w;
                    o2w.prop = property_id("unity_ObjectToWorld");
                    o2w.name = "unity_ObjectToWorld";
                    o2w.matrix = true;
                    o2w.rows = 4;
                    o2w.columns = 4;
                    cb0.params.push_back(o2w);
                    vs.cbs.push_back(std::move(cb0));
                    pass.vs.variants.push_back(std::move(vs));
                }
                {
                    ProgramVariant ps;
                    ps.materialized = true;
                    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    pass.ps.variants.push_back(std::move(ps));
                }
                sub.passes.push_back(std::move(pass));
                sh->data->subshaders.push_back(std::move(sub));
                auto* mat = new Material();
                mat->shader = sh;
                expect(!material_allows_cpu_transform_batching(mat, true, false),
                       "12d: _Flip-only shader rejected when flip_is_identity=false (non-sprite path)");
                uint8_t ord[3] = {9, 9, 9};
                expect(material_allows_cpu_transform_batching(mat, true, true, ord),
                       "12d: _Flip-only shader accepted when flip_is_identity=true (plain sprite path)");
                expect(ord[0] == 0 && ord[1] == 1 && ord[2] == 2, "12d: cached transform order returned");
                retire_object(mat);
                retire_object(sh);
                flush_graveyard();
            }

            // 12e. append_sprite_to_batch transforms rotated affine sprite vertices accurately with flipX.
            {
                std::vector<Vector3> pos;
                std::vector<Vector2> uv;
                std::vector<Color> col;
                std::vector<uint16_t> idx;
                // 90 deg CCW rotation + translation (10, 20, 3): (x, y) -> (-y + 10, x + 20)
                Matrix4 rot = Matrix4::identity();
                rot.at(0, 0) = 0.0f;
                rot.at(0, 1) = -1.0f;
                rot.at(0, 3) = 10.0f;
                rot.at(1, 0) = 1.0f;
                rot.at(1, 1) = 0.0f;
                rot.at(1, 3) = 20.0f;
                rot.at(2, 3) = 3.0f;
                sr1->flip_x = true;
                sr1->flip_y = false;
                // sp_a1 v0 = (-1, -2, 0), flip_x -> (+1, -2, 0), rot -> (2 + 10 = 12, 1 + 20 = 21, 3)
                expect(append_sprite_to_batch(sr1, rot, pos, uv, col, idx), "12e: rotated flipped sprite appends");
                expect_eq(pos.size(), size_t(4), "12e: 4 vertices appended");
                expect_near(pos[0].x, 12.0f, 1e-6f, "12e: rotated flipX v0.x == 12");
                expect_near(pos[0].y, 21.0f, 1e-6f, "12e: rotated flipX v0.y == 21");
                expect_near(pos[0].z, 3.0f, 1e-6f, "12e: rotated flipX v0.z == 3");
                const std::vector<uint16_t> want_idx = {0, 2, 1, 0, 3, 2};
                expect(idx == want_idx, "12e: rotated single-axis flipX swaps triangle winding");
                sr1->flip_x = false;
            }

            // 12f. High-vertex sprites above kMaxSpriteBatchVertices stay on cached geometry_pool VB/IB.
            {
                auto make_poly_sprite = [&](size_t nverts) {
                    auto* sp = new Sprite();
                    sp->texture = tex_a;
                    sp->positions.resize(nverts, {0.0f, 0.0f, 0.0f});
                    sp->uvs.resize(nverts, {0.0f, 0.0f});
                    for (size_t k = 0; k < nverts; ++k) sp->positions[k] = {float(k), 1.0f, 0.0f};
                    sp->indices = {0, 1, 2};
                    return sp;
                };
                Sprite* sp_at_cap = make_poly_sprite(kMaxSpriteBatchVertices);
                Sprite* sp_over_cap = make_poly_sprite(kMaxSpriteBatchVertices + 1);
                Sprite* saved_sp = sr1->sprite;

                sr1->draw_mode = 0;
                sr1->sprite = sp_at_cap;
                expect(sprite_batch_key(sr1, id).ok, "12f: sprite at kMaxSpriteBatchVertices is batchable");
                std::vector<Vector3> pos;
                std::vector<Vector2> uv;
                std::vector<Color> col;
                std::vector<uint16_t> idx;
                expect(append_sprite_to_batch(sr1, id, pos, uv, col, idx),
                       "12f: append_sprite_to_batch accepts kMaxSpriteBatchVertices");
                expect_eq(pos.size(), kMaxSpriteBatchVertices, "12f: all cap vertices appended");

                sr1->sprite = sp_over_cap;
                expect(!sprite_batch_key(sr1, id).ok,
                       "12f: sprite above kMaxSpriteBatchVertices rejects CPU-transform batching");
                expect(!append_sprite_to_batch(sr1, id, pos, uv, col, idx),
                       "12f: append_sprite_to_batch rejects sprite above kMaxSpriteBatchVertices");
                expect_eq(pos.size(), kMaxSpriteBatchVertices, "12f: rejected sprite leaves batch untouched");

                // Large tiled sprite (draw_mode == 2) exceeding kMaxSpriteBatchVertices also rejects batch append.
                sr1->sprite = sp_a1;
                sr1->draw_mode = 2;
                sr1->size = {20.0f, 20.0f};
                sr1->tile_mode = 0;
                sp_a1->rect = {0, 0, 16, 16};
                sp_a1->pixels_per_unit = 16.0f;
                expect(!append_sprite_to_batch(sr1, id, pos, uv, col, idx),
                       "12f: tiled sprite expanding past kMaxSpriteBatchVertices rejects batch append");
                expect_eq(pos.size(), kMaxSpriteBatchVertices, "12f: rejected tiled sprite leaves batch untouched");

                sr1->draw_mode = 0;
                sr1->sprite = saved_sp;
                retire_object(sp_at_cap);
                retire_object(sp_over_cap);
                flush_graveyard();
            }
        }

        // 13. UI canvas perf optimizations: non-leaf transform in-place propagation, targeted forget_*_in_ui,
        // Mesh::clear(true) in-place blob reuse, CachedDrawBinding tex_state_gen + GlobalDep slot cache,
        // and Canvas::update_rect_transform fast-skip.
        {
            auto* ui_shader = new Shader();
            ui_shader->data = std::make_shared<ShaderData>();
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            {
                TexBinding main_tb;
                main_tb.prop = property_id("_MainTex");
                main_tb.name = "_MainTex";
                main_tb.slot = 0;
                main_tb.sampler_slot = -1;
                main_tb.dim = 2;
                ps.textures.push_back(std::move(main_tb));

                CBLayout cb0;
                cb0.slot = 0;
                cb0.size = 16;
                CBParam ts;
                ts.name = "_MainTex_TexelSize";
                ts.prop = property_id("_MainTex_TexelSize");
                ts.offset = 0;
                ts.rows = 4;
                ts.columns = 1;
                cb0.params.push_back(std::move(ts));
                ps.cbs.push_back(std::move(cb0));
            }
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps));
            sub.passes.push_back(std::move(pass));
            ui_shader->data->subshaders.push_back(std::move(sub));

            auto* mat_static = new Material();
            mat_static->shader = ui_shader;
            auto* mat_anim = new Material();
            mat_anim->shader = ui_shader;

            auto* mesh = new Mesh();
            const Vector3 verts[4] = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
            const Vector2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
            const uint32_t inds[6] = {0, 1, 2, 0, 2, 3};
            mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
            mesh->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uvs), 4);
            mesh->set_submesh_count(1);
            mesh->set_indices(0, 0, inds, 6, false, 0);

            auto* canvas_go = new GameObject();
            auto* canvas_rt = new RectTransform();
            canvas_go->add_component(canvas_rt);
            canvas_rt->size_delta = {200, 200};
            auto* canvas = new Canvas();
            canvas_go->add_component(canvas);
            canvas->render_mode = 0;

            // Static sibling (merged batch of 2) that must stay promoted while an animated non-leaf container moves.
            auto make_cr = [&](Transform* parent, Material* m, Vector2 pos) {
                auto* go = new GameObject();
                auto* rt = new RectTransform();
                go->add_component(rt);
                rt->anchored_position = pos;
                rt->set_parent(parent, false);
                auto* cr = new CanvasRenderer();
                go->add_component(cr);
                cr->ensure_data().materials.push_back(m);
                cr->set_mesh(mesh);
                return std::pair<GameObject*, CanvasRenderer*>{go, cr};
            };
            auto [s1_go, s1_cr] = make_cr(canvas_rt, mat_static, {0, 0});
            auto [s2_go, s2_cr] = make_cr(canvas_rt, mat_static, {20, 0});

            // Non-leaf container with a child SingleSubmesh graphic under it.
            auto* container_go = new GameObject();
            auto* container_rt = new RectTransform();
            container_go->add_component(container_rt);
            container_rt->size_delta = {100, 40};
            container_rt->set_parent(canvas_rt, false);
            auto [child_go, child_cr] = make_cr(container_rt, mat_anim, {5, 5});

            const size_t base_vspans = geometry::stats(gfx::BufferKind::Vertex).spans;
            draw_canvas_tree(canvas, true, ~0u);
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 2,
                      "13a: static merged batch + child under non-leaf container promote 2 VB spans");

            // 13a. Move the non-leaf container for 5 consecutive frames: cache must patch descendant in place
            // without invalidating the static sibling's promoted VB span or entering cooldown.
            for (int f = 0; f < 5; ++f) {
                container_rt->anchored_position.x += 4.0f;
                container_rt->size_delta.x += 2.0f;
                container_rt->mark_transform_changed();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 1,
                          "13a: moving non-leaf container keeps sibling merged batch VB span promoted");
            }
            // Stopping motion for 2 frames re-promotes the child's VB span cleanly.
            draw_canvas_tree(canvas, true, ~0u);
            expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 2,
                      "13a: child under non-leaf container re-promotes once container stops moving");

            // 13b. Targeted forget_*_in_ui: retiring unrelated Texture/Material/Mesh must NOT invalidate canvas cache.
            {
                auto* unrelated_tex = make_1x1_rgba_texture(99);
                auto* unrelated_mat = new Material();
                unrelated_mat->shader = ui_shader;
                auto* unrelated_mesh = new Mesh();
                unrelated_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);

                const int w0 = dev.write_buffer_calls;
                retire_object(unrelated_tex);
                retire_object(unrelated_mat);
                retire_object(unrelated_mesh);
                flush_graveyard();

                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 2,
                          "13b: retiring unrelated Texture/Material/Mesh preserves promoted canvas VB spans");
                expect_eq(dev.write_buffer_calls, w0,
                          "13b: retiring unrelated Texture/Material/Mesh incurs 0 buffer writes on canvas replay");
            }

            // 13c. Mesh::clear(true) + set_channel + set_indices reuses uninterned blobs in place.
            {
                auto* dyn = new Mesh();
                dyn->dynamic = true;
                const Vector3 v4[4] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
                const Vector2 u4[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                const uint32_t i6[6] = {0, 1, 2, 0, 2, 3};
                dyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v4), 4);
                dyn->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(u4), 4);
                dyn->set_submesh_count(1);
                dyn->set_indices(0, 0, i6, 6, false, 0);

                const MeshBlob* p0_before = dyn->channel(0);
                const MeshBlob* p4_before = dyn->channel(4);
                const MeshBlob* ib_before = dyn->indices(0);
                expect(p0_before && p4_before && ib_before, "13c: initial dynamic mesh blobs exist");

                // Clear(true) keeps layout & blob capacity in place; refill with same count reuses same pointers.
                dyn->clear(true);
                expect_eq(dyn->vertex_count(), 0, "13c: clear(true) resets vertex_count to 0");
                const Vector3 v4b[4] = {{2, 0, 0}, {3, 0, 0}, {3, 1, 0}, {2, 1, 0}};
                const Vector2 u4b[4] = {{0.5f, 0}, {1, 0}, {1, 1}, {0.5f, 1}};
                const uint32_t i6b[6] = {0, 2, 1, 0, 3, 2};
                dyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v4b), 4);
                dyn->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(u4b), 4);
                dyn->set_indices(0, 0, i6b, 6, false, 0);
                expect(dyn->channel(0) == p0_before, "13c: clear(true) + set_channel(0) reuses blob pointer");
                expect(dyn->channel(4) == p4_before, "13c: clear(true) + set_channel(4) reuses blob pointer");
                expect(dyn->indices(0) == ib_before, "13c: clear(true) + set_indices reuses IB blob pointer");
                Vector3 first_v{};
                std::memcpy(&first_v, dyn->channel(0)->data(), sizeof(Vector3));
                expect_near(first_v.x, 2.0f, 1e-6f, "13c: reused position blob holds updated vertex data");

                // Non-dynamic mesh also transitions to reusable uninterned blobs after its first clear(true) + refill.
                auto* ndyn = new Mesh();
                ndyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v4), 4);
                ndyn->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(u4), 4);
                ndyn->set_submesh_count(1);
                ndyn->set_indices(0, 0, i6, 6, false, 0);
                ndyn->clear(true);
                ndyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v4b), 4);
                ndyn->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(u4b), 4);
                ndyn->set_indices(0, 0, i6b, 6, false, 0);
                const MeshBlob* np0 = ndyn->channel(0);
                const MeshBlob* np4 = ndyn->channel(4);
                const MeshBlob* nib = ndyn->indices(0);
                ndyn->clear(true);
                ndyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v4), 4);
                ndyn->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(u4), 4);
                ndyn->set_indices(0, 0, i6, 6, false, 0);
                expect(ndyn->channel(0) == np0 && ndyn->channel(4) == np4 && ndyn->indices(0) == nib,
                       "13c: non-dynamic mesh reuses uninterned blobs after first clear(true) transition");
                retire_object(ndyn);

                // Growing past capacity reallocates cleanly and holds all new vertices.
                dyn->clear(true);
                const Vector3 v8[8] = {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}, {3, 0, 0},
                                       {4, 0, 0}, {5, 0, 0}, {6, 0, 0}, {7, 0, 0}};
                const Vector2 u8[8] = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {4, 0}, {5, 0}, {6, 0}, {7, 0}};
                const uint32_t i12[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
                dyn->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(v8), 8);
                dyn->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(u8), 8);
                dyn->set_indices(0, 0, i12, 12, false, 0);
                expect_eq(dyn->vertex_count(), 8, "13c: growing past capacity updates vertex_count to 8");
                expect_eq(dyn->indices(0)->count(), uint32_t(12), "13c: growing IB updates index count to 12");
                Vector3 last_v{};
                std::memcpy(&last_v, dyn->channel(0)->data() + 7 * sizeof(Vector3), sizeof(Vector3));
                expect_near(last_v.x, 7.0f, 1e-6f, "13c: grown position blob holds 8th vertex accurately");

                retire_object(dyn);
                flush_graveyard();
            }

            // 13d. CachedDrawBinding tex_state_gen invalidates on texture resize, and GlobalDep slot cache
            // survives global_properties() layout_version bumps.
            {
                const int32_t ztest_prop = property_id("unity_GUIZTestMode");
                ui_shader->data->subshaders[0].passes[0].state.ztest.prop = ztest_prop;
                global_properties().set_float(ztest_prop, 8.0f);

                auto* dyn_tex = make_1x1_rgba_texture(77);
                PropertySheet ov;
                ov.set_texture(property_id("_MainTex"), dyn_tex);
                CachedDrawBinding binding;
                gfx::DrawCall dc{};
                dc.index_count = 6;
                submit_draw_call_cached(binding, mat_static, &ov, nullptr, Matrix4::identity(), false, dc);
                expect(cached_draw_binding_ready(binding, mat_static, nullptr, false),
                       "13d: binding ready after initial populate");

                // Add a brand new global property to force PropertySheet::layout_version() increment.
                global_properties().set_float(property_id("_LayoutVersionBumpTestProp13d"), 1.0f);
                expect(cached_draw_binding_ready(binding, mat_static, nullptr, false),
                       "13d: unrelated global property addition keeps binding ready across layout_version bump");

                // Mutate the tracked global property after the layout_version bump: must invalidate.
                global_properties().set_float(ztest_prop, 4.0f);
                expect(!cached_draw_binding_ready(binding, mat_static, nullptr, false),
                       "13d: tracked global property mutation invalidates binding after layout_version bump");

                // Re-populate binding, then resize dyn_tex via reinitialize: tex_state_gen must trigger re-check.
                submit_draw_call_cached(binding, mat_static, &ov, nullptr, Matrix4::identity(), false, dc);
                expect(cached_draw_binding_ready(binding, mat_static, nullptr, false),
                       "13d: binding ready before texture reinitialize");
                dyn_tex->reinitialize(8, 4, false, 0xffffffffu);
                expect(!cached_draw_binding_ready(binding, mat_static, nullptr, false),
                       "13d: Texture2D::reinitialize bumps tex_state_gen and invalidates _MainTex_TexelSize binding");

                // RenderTexture resized via descriptor + Release/Create must bump tex_state_gen and refresh _TexelSize.
                auto* rt = new RenderTexture();
                RenderTextureDescriptor desc;
                desc.width = 64;
                desc.height = 32;
                desc.gformat = 8;
                rt->apply_descriptor(desc);
                rt->create();

                auto read_ps_f = [&](size_t off) -> float {
                    float v = 0.0f;
                    if (dev.last_ps_cb0.size() >= off + 4) std::memcpy(&v, dev.last_ps_cb0.data() + off, 4);
                    return v;
                };

                PropertySheet rt_ov;
                rt_ov.set_texture(property_id("_MainTex"), rt);
                CachedDrawBinding rt_binding;
                submit_draw_call_cached(rt_binding, mat_static, &rt_ov, nullptr, Matrix4::identity(), false, dc);
                expect(cached_draw_binding_ready(rt_binding, mat_static, nullptr, false),
                       "13d: RT binding ready after initial populate");
                expect_near(read_ps_f(0), 1.0f / 64.0f, 1e-6f, "13d: initial RT _MainTex_TexelSize.x == 1/64");
                expect_near(read_ps_f(4), 1.0f / 32.0f, 1e-6f, "13d: initial RT _MainTex_TexelSize.y == 1/32");
                expect_near(read_ps_f(8), 64.0f, 1e-6f, "13d: initial RT _MainTex_TexelSize.z == 64");
                expect_near(read_ps_f(12), 32.0f, 1e-6f, "13d: initial RT _MainTex_TexelSize.w == 32");

                // Applying a descriptor with unchanged dimensions must not spuriously bump texture_state_generation().
                const uint64_t gen_same = texture_state_generation();
                desc.flags = 4u;  // toggle srgb only
                rt->apply_descriptor(desc);
                expect_eq(texture_state_generation(), gen_same,
                          "13d: same-size apply_descriptor does not bump texture_state_generation");
                expect(cached_draw_binding_ready(rt_binding, mat_static, nullptr, false),
                       "13d: same-size apply_descriptor keeps RT binding ready");

                // Resizing width + height via descriptor followed by Release/Create must invalidate and update _TexelSize.
                desc.width = 128;
                desc.height = 16;
                rt->apply_descriptor(desc);
                rt->released = true;
                mark_render_texture_released();
                rt->create();
                expect(!cached_draw_binding_ready(rt_binding, mat_static, nullptr, false),
                       "13d: resizing RT via apply_descriptor invalidates CachedDrawBinding");
                submit_draw_call_cached(rt_binding, mat_static, &rt_ov, nullptr, Matrix4::identity(), false, dc);
                expect_near(read_ps_f(0), 1.0f / 128.0f, 1e-6f, "13d: resized RT _MainTex_TexelSize.x == 1/128");
                expect_near(read_ps_f(4), 1.0f / 16.0f, 1e-6f, "13d: resized RT _MainTex_TexelSize.y == 1/16");
                expect_near(read_ps_f(8), 128.0f, 1e-6f, "13d: resized RT _MainTex_TexelSize.z == 128");
                expect_near(read_ps_f(12), 16.0f, 1e-6f, "13d: resized RT _MainTex_TexelSize.w == 16");

                // Height-only resize via descriptor must also invalidate and refresh _TexelSize.
                desc.height = 64;
                rt->apply_descriptor(desc);
                rt->released = true;
                mark_render_texture_released();
                rt->create();
                expect(!cached_draw_binding_ready(rt_binding, mat_static, nullptr, false),
                       "13d: height-only RT descriptor resize invalidates CachedDrawBinding");
                submit_draw_call_cached(rt_binding, mat_static, &rt_ov, nullptr, Matrix4::identity(), false, dc);
                expect_near(read_ps_f(4), 1.0f / 64.0f, 1e-6f, "13d: height-resized RT _MainTex_TexelSize.y == 1/64");
                expect_near(read_ps_f(12), 64.0f, 1e-6f, "13d: height-resized RT _MainTex_TexelSize.w == 64");

                ui_shader->data->subshaders[0].passes[0].state.ztest.prop = -1;
                retire_object(rt);
                retire_object(dyn_tex);
                flush_graveyard();
            }

            // 13e. Canvas::update_rect_transform fast-skip detects size_delta edits, scale_factor,
            // and ScreenSpaceCamera movement while making unchanged calls clean no-ops.
            {
                auto* u_go = new GameObject();
                auto* u_rt = new RectTransform();
                u_go->add_component(u_rt);
                auto* u_cv = new Canvas();
                u_go->add_component(u_cv);
                u_cv->render_mode = 0;
                u_cv->scale_factor = 1.0f;

                u_cv->update_rect_transform(false);
                const uint64_t ver1 = u_rt->transform_version;
                const Vector2 sd1 = u_rt->size_delta;
                u_cv->update_rect_transform(false);
                expect_eq(u_rt->transform_version, ver1, "13e: unchanged update_rect_transform is a no-op");

                // RectTransform size_delta mutation (via mark_transform_changed) must be repaired by update_rect_transform.
                u_rt->size_delta = {12.0f, 34.0f};
                u_rt->mark_transform_changed();
                u_cv->update_rect_transform(false);
                expect_near(u_rt->size_delta.x, sd1.x, 1e-4f, "13e: size_delta edit is repaired");
                expect_near(u_rt->size_delta.y, sd1.y, 1e-4f, "13e: size_delta.y edit is repaired");

                // Scale factor change must update size_delta & local_scale.
                u_cv->scale_factor = 2.0f;
                u_cv->update_rect_transform(false);
                expect_near(u_rt->size_delta.x, sd1.x * 0.5f, 1e-3f, "13e: scale_factor=2 halves driven width");
                expect_near(u_rt->local_scale.x, 2.0f, 1e-4f, "13e: scale_factor=2 updates local_scale");

                // ScreenSpaceCamera mode: moving camera via set_position updates canvas world position.
                auto* cam_go = new GameObject();
                auto* cam_t = new Transform();
                cam_go->add_component(cam_t);
                auto* cam = new Camera();
                cam_go->add_component(cam);
                cam->orthographic = true;
                cam->orthographic_size = 5.0f;
                u_cv->render_mode = 1;
                u_cv->world_camera = cam;
                u_cv->plane_distance = 10.0f;
                cam_t->set_position({1.0f, 2.0f, 0.0f});
                u_cv->update_rect_transform(false);
                expect_near(u_rt->position().x, 1.0f, 1e-4f, "13e: camera canvas aligns to initial camera x");
                cam_t->set_position({7.0f, 9.0f, 0.0f});
                u_cv->update_rect_transform(false);
                expect_near(u_rt->position().x, 7.0f, 1e-4f, "13e: camera move invalidates fast-skip and updates x");
                expect_near(u_rt->position().y, 9.0f, 1e-4f, "13e: camera move updates canvas y");

                retire_object(cam);
                retire_object(cam_go);
                retire_object(u_cv);
                retire_object(u_go);
                flush_graveyard();
            }

            retire_object(canvas);
            retire_object(s1_cr);
            retire_object(s2_cr);
            retire_object(child_cr);
            retire_object(child_go);
            retire_object(container_go);
            retire_object(s1_go);
            retire_object(s2_go);
            retire_object(canvas_go);
            retire_object(mesh);
            retire_object(mat_static);
            retire_object(mat_anim);
            retire_object(ui_shader);
            flush_graveyard();
        }

        // 14. Static GPU sprite batch cache + compact 20-byte white/uniform-color sprite batching:
        // - high-vertex (>64) axis-aligned static runs stay individual during warmup, promote to a single
        //   cached geometry_pool draw after 4 stable frames with zero per-frame write_buffer uploads;
        // - moving a sprite or changing its color immediately invalidates the cached batch;
        // - rotated high-vertex (>64) sprites stay unbatched to preserve bit-exact GPU FMA output;
        // - dynamic and static white/uniform-color batches use 20-byte SpritePosUv layout (1 stream white,
        //   2 streams uniform tint) while mixed-color batches use 36-byte SpriteBatchVert;
        // - set_sprite_static_batch_for_test(0) disables static promotion cleanly.
        {
            clear_static_sprite_batches();
            set_sprite_static_batch_for_test(1);
            set_sprite_extended_batch_for_test(1);

            auto* sh14 = new Shader();
            sh14->data = std::make_shared<ShaderData>();
            SubShader sub14;
            ShaderPass pass14;
            pass14.type = 0;
            ProgramVariant vs14, ps14;
            vs14.canonical_object_transform = true;
            vs14.canonical_object_transform_with_flip = true;
            vs14.canonical_transform_order[0] = 1;
            vs14.canonical_transform_order[1] = 0;
            vs14.canonical_transform_order[2] = 2;
            vs14.materialized = true;
            vs14.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            ps14.materialized = true;
            ps14.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            {
                CBLayout cb;
                cb.slot = 0;
                cb.size = 128;
                CBParam p_o2w;
                p_o2w.name = "unity_ObjectToWorld";
                p_o2w.prop = property_id("unity_ObjectToWorld");
                p_o2w.offset = 0;
                p_o2w.rows = 4;
                p_o2w.columns = 4;
                cb.params.push_back(p_o2w);
                CBParam p_mvp;
                p_mvp.name = "UNITY_MATRIX_MVP";
                p_mvp.prop = property_id("UNITY_MATRIX_MVP");
                p_mvp.offset = 64;
                p_mvp.rows = 4;
                p_mvp.columns = 4;
                cb.params.push_back(p_mvp);
                vs14.cbs.push_back(cb);
            }
            {
                TexBinding tb;
                tb.name = "_MainTex";
                tb.prop = property_id("_MainTex");
                tb.slot = 0;
                tb.sampler_slot = 0;
                tb.dim = 2;
                ps14.textures.push_back(tb);
            }
            pass14.vs.variants.push_back(std::move(vs14));
            pass14.ps.variants.push_back(std::move(ps14));
            sub14.passes.push_back(pass14);
            sh14->data->subshaders.push_back(sub14);

            auto* mat14 = new Material();
            mat14->shader = sh14;
            mat14->render_queue = 3000;

            auto* tex14 = make_1x1_rgba_texture(99);
            auto make_poly_sp14 = [&](size_t nverts) {
                auto* sp = new Sprite();
                sp->texture = tex14;
                sp->positions.resize(nverts, {0.0f, 0.0f, 0.0f});
                sp->uvs.resize(nverts, {0.0f, 0.0f});
                for (size_t k = 0; k < nverts; ++k) sp->positions[k] = {float(k) * 0.01f, 0.5f, 0.0f};
                sp->indices = {0, 1, 2, 0, 2, 3};
                sp->recompute_bounds();
                return sp;
            };
            Sprite* sp_hi = make_poly_sp14(100);  // > kMaxSpriteBatchVertices (64)
            Sprite* sp_lo = make_quad_sprite(tex14);
            sp_lo->recompute_bounds();

            auto* cam_go14 = new GameObject();
            cam_go14->layer = 19;
            auto* cam_t14 = new Transform();
            cam_go14->add_component(cam_t14);
            cam_t14->local_position = {0.0f, 0.0f, -10.0f};
            auto* cam14 = new Camera();
            cam_go14->add_component(cam14);
            cam14->orthographic = true;
            cam14->orthographic_size = 50.0f;
            cam14->culling_mask = 1u << 19;

            auto make_sr14 = [&](Sprite* sp, float x, Color col, int order) -> std::pair<GameObject*, SpriteRenderer*> {
                auto* go = new GameObject();
                go->layer = 19;
                auto* t = new Transform();
                go->add_component(t);
                t->local_position = {x, 0.0f, 0.0f};
                auto* sr = make_sprite_renderer(go, sp, mat14);
                sr->color = col;
                sr->sorting_order = order;
                return {go, sr};
            };

            // 14a. High-vertex axis-aligned static run promotes on frame 4 into 1 draw with 0 write_buffer calls on hit.
            auto [g_h1, sr_h1] = make_sr14(sp_hi, 0.0f, {1, 1, 1, 1}, 1);
            auto [g_h2, sr_h2] = make_sr14(sp_hi, 2.0f, {1, 1, 1, 1}, 2);
            auto [g_h3, sr_h3] = make_sr14(sp_hi, 4.0f, {1, 1, 1, 1}, 3);

            int saved_fc = player::state.frame_count;
            auto render_frame = [&](int f) {
                player::state.frame_count = f;
                dev.draw_calls = 0;
                dev.write_buffer_calls = 0;
                render_camera_scene_components(cam14);
            };

            // Frames 100..102: warmup (3 individual draws each).
            render_frame(100);
            expect_eq(dev.draw_calls, 3, "14a: frame 1 of high-vertex static run stays 3 individual draws");
            render_frame(101);
            expect_eq(dev.draw_calls, 3, "14a: frame 2 of high-vertex static run stays 3 individual draws");
            render_frame(102);
            expect_eq(dev.draw_calls, 3, "14a: frame 3 of high-vertex static run stays 3 individual draws");

            // Frame 103 (4th distinct frame): promotes to 1 static geometry_pool draw with 20B white layout
            // using unified 2-stream PosUv + stride-0 persistent white color buffer.
            render_frame(103);
            expect_eq(dev.draw_calls, 1, "14a: frame 4 promotes high-vertex static run to 1 draw");
            expect_eq(dev.last_stream_count, 2, "14a: white static batch uses unified 2 streams (PosUv + const white)");
            expect_eq(dev.last_stream1.stride, uint32_t(0), "14a: white static batch stream 1 stride is 0");
            gfx::Buffer* white_buf14 = nullptr;
            uint32_t white_off14 = 0;
            expect(constant_white_color_buffer(white_buf14, white_off14) && white_buf14 != nullptr,
                   "14a: persistent white color buffer is cached in geometry_pool");
            expect(dev.last_stream1.buffer == white_buf14 && dev.last_stream1.offset == white_off14,
                   "14a: white static batch binds persistent white color buffer at its pooled offset");
            expect_eq(dev.last_stream0_stride, uint32_t(20), "14a: white static batch uses 20-byte SpritePosUv stride");
            expect_eq(dev.last_index_count, uint32_t(18), "14a: merged batch draws all 18 indices");

            // Frame 104: cache hit -> 1 draw, ZERO write_buffer calls!
            render_frame(104);
            expect_eq(dev.draw_calls, 1, "14a: frame 5 hits cached static batch (1 draw)");
            expect_eq(dev.write_buffer_calls, 0, "14a: white static batch hit performs zero buffer writes");

            // Mutating transform of one sprite invalidates cache immediately on frame 105.
            g_h2->transform()->set_local_position({5.0f, 0.0f, 0.0f});
            render_frame(105);
            expect_eq(dev.draw_calls, 3, "14a: moving a member invalidates cached static batch immediately");

            // Stabilizing for 3 more frames re-promotes on frame 108.
            render_frame(106);
            render_frame(107);
            render_frame(108);
            expect_eq(dev.draw_calls, 1, "14a: moved static run re-promotes after 4 stable frames");

            // Uniform non-white tint invalidates and promotes with 20-byte VB + stride-0 color stream.
            const Color tint{3.0f, -0.5f, 102.25f / 255.0f, 50.5f / 255.0f};
            auto check_tint = [&](gfx::Buffer* buffer, size_t offset, const char* label) {
                auto* vb = dynamic_cast<CountingBuffer*>(buffer);
                Color c{};
                if (vb && offset + sizeof(c) <= vb->data.size())
                    std::memcpy(&c, vb->data.data() + offset, sizeof(c));
                expect(c.r == 1 && c.g == 0 && c.b == 102.0f / 255 && c.a == 51.0f / 255, label);
            };
            sr_h1->color = sr_h2->color = sr_h3->color = tint;
            render_frame(109);
            expect_eq(dev.draw_calls, 3, "14a: color change invalidates cached static batch");
            check_tint(dev.last_stream1.buffer, dev.last_stream1.offset, "14a: individual sprite vertex tint");
            expect(sr_h3->color.r == tint.r && sr_h3->color.g == tint.g, "14a: renderer retains unclamped color");
            render_frame(110);
            render_frame(111);
            render_frame(112);
            expect_eq(dev.draw_calls, 1, "14a: uniform-tinted high-vertex run promotes to 1 draw");
            expect_eq(dev.last_stream_count, 2, "14a: uniform-tinted static batch uses 2 streams (PosUv + const Color)");
            expect_eq(dev.last_stream0_stride, uint32_t(20), "14a: uniform-tinted static batch uses 20-byte PosUv stride");
            check_tint(dev.last_stream1.buffer, dev.last_stream1.offset, "14a: cached uniform sprite vertex tint");

            // Disabling static sprite batching via test toggle keeps high-vertex sprites individual.
            set_sprite_static_batch_for_test(0);
            render_frame(113);
            expect_eq(dev.draw_calls, 3, "14a: static batch toggle off keeps high-vertex sprites at 3 draws");
            set_sprite_static_batch_for_test(1);

            // 14b. Rotated high-vertex (>64) sprites stay unbatched (exact GPU FMA parity).
            set_renderer_enabled(sr_h1, false);
            set_renderer_enabled(sr_h2, false);
            set_renderer_enabled(sr_h3, false);

            auto [g_r1, sr_r1] = make_sr14(sp_hi, 0.0f, {1, 1, 1, 1}, 10);
            auto [g_r2, sr_r2] = make_sr14(sp_hi, 2.0f, {1, 1, 1, 1}, 11);
            const Quaternion q45{0.0f, 0.0f, 0.38268343f, 0.92387953f};
            g_r1->transform()->local_rotation = q45;
            g_r2->transform()->local_rotation = q45;
            for (int f = 119; f <= 124; ++f) {
                render_frame(f);
                expect_eq(dev.draw_calls, 2, "14b: rotated high-vertex sprites stay unbatched");
            }

            sr_r1->sprite = sr_r2->sprite = sp_lo;
            render_frame(125);
            expect_eq(dev.draw_calls, 1, "14b: the same rotated matrices can batch small sprites");
            sr_r1->sprite = sr_r2->sprite = sp_hi;
            for (int f = 126; f <= 129; ++f) {
                render_frame(f);
                expect_eq(dev.draw_calls, 2, "14b: a cached affine result cannot promote dense sprites");
            }
            set_renderer_enabled(sr_r1, false);
            set_renderer_enabled(sr_r2, false);

            // 14c. Compact dynamic batching: white (20B, unified 2 streams), uniform tint (20B, 2 streams), mixed (36B, 1 stream).
            auto [g_d1, sr_d1] = make_sr14(sp_lo, 0.0f, {1, 1, 1, 1}, 20);
            auto [g_d2, sr_d2] = make_sr14(sp_lo, 3.0f, {1, 1, 1, 1}, 21);
            set_sprite_static_batch_for_test(0);

            render_frame(130);
            expect_eq(dev.draw_calls, 1, "14c: white dynamic quad run batches into 1 draw");
            expect_eq(dev.last_stream_count, 2, "14c: white dynamic batch uses unified 2 streams (PosUv + const white)");
            expect_eq(dev.last_stream1.stride, uint32_t(0), "14c: white dynamic batch stream 1 stride is 0");
            expect(dev.last_stream1.buffer == white_buf14 && dev.last_stream1.offset == white_off14,
                   "14c: white dynamic batch binds persistent white buffer at its pooled offset");
            expect_eq(dev.last_stream0_stride, uint32_t(20), "14c: white dynamic batch uses 20-byte SpritePosUv stride");

            sr_d1->color = sr_d2->color = tint;
            render_frame(131);
            expect_eq(dev.draw_calls, 1, "14c: uniform-tinted dynamic quad run batches into 1 draw");
            expect_eq(dev.last_stream_count, 2, "14c: uniform-tinted dynamic batch uses 2 streams");
            expect_eq(dev.last_stream0_stride, uint32_t(20), "14c: uniform-tinted dynamic batch uses 20-byte PosUv stride");
            check_tint(dev.last_stream1.buffer, dev.last_stream1.offset, "14c: uniform dynamic sprite vertex tint");

            sr_d2->color = {0.9f, 0.1f, 0.2f, 1.0f};
            render_frame(132);
            expect_eq(dev.draw_calls, 1, "14c: mixed-color dynamic quad run batches into 1 draw");
            expect_eq(dev.last_stream_count, 1, "14c: mixed-color dynamic batch uses 1 stream");
            expect_eq(dev.last_stream0_stride, uint32_t(36), "14c: mixed-color dynamic batch uses 36-byte SpriteBatchVert stride");
            check_tint(dev.last_stream0_buf, dev.last_stream0_offset + 20, "14c: mixed dynamic sprite vertex tint");

            set_renderer_enabled(sr_d2, false);
            sr_d1->draw_mode = 1;
            sr_d1->size = {1, 1};
            render_frame(133);
            expect_eq(dev.draw_calls, 1, "14c: individual sliced sprite draws");
            check_tint(dev.last_stream0_buf, dev.last_stream0_offset + 20, "14c: sliced sprite vertex tint");
            sr_d1->draw_mode = 0;
            set_renderer_enabled(sr_d2, true);

            // 14d. Low-vertex static batch promotes on frame 2 and evicts cleanly on forget_sprite_in_renderers.
            set_sprite_static_batch_for_test(1);
            sr_d1->color = sr_d2->color = {1, 1, 1, 1};
            render_frame(140);
            expect_eq(dev.draw_calls, 1, "14d: frame 1 low-vertex static run dynamically batches (1 draw)");
            expect(dev.write_buffer_calls > 0, "14d: frame 1 writes transient ring buffers");
            render_frame(141);
            expect_eq(dev.draw_calls, 1, "14d: frame 2 promotes low-vertex static run to geometry_pool (1 draw)");
            render_frame(142);
            expect_eq(dev.draw_calls, 1, "14d: frame 3 hits cached low-vertex static batch (1 draw)");
            expect_eq(dev.write_buffer_calls, 0, "14d: frame 3 cached static batch hit performs zero buffer writes");
            forget_sprite_in_renderers(sp_lo);
            sr_d1->sprite = sp_lo;
            sr_d2->sprite = sp_lo;
            render_frame(143);
            expect(dev.write_buffer_calls > 0, "14d: forget_sprite_in_renderers evicted cached static batch");

            // 14e. Draw a sorted pair directly so even non-finite matrices reach batch eligibility.
            // A parent can move between two camera passes in the same frame.
            {
                using namespace radical::render::detail;
                TransformWorldCache cache;
                std::vector<Drawable> pair{{Drawable::SpriteR, true, sr_d1}, {Drawable::SpriteR, true, sr_d2}};
                auto* parent = g_h1->transform();
                auto* child = g_d1->transform();
                child->set_parent(parent, false);
                auto draw_pair = [&](TransformWorldCache& tc) {
                    tc.begin_pass(true, 143);
                    pair[0].world_idx = tc.resolve_idx(child);
                    pair[1].world_idx = tc.resolve_idx(g_d2->transform());
                    dev.draw_calls = 0;
                    draw_scene_list(cam14, cam14->culling_mask, pair, tc, {0, 0, 1}, true, false);
                    return dev.draw_calls;
                };
                set_sprite_extended_batch_for_test(0);
                expect_eq(draw_pair(cache), 1, "14e: exact matrices batch with extended batching off");
                parent->local_rotation = q45;
                parent->mark_transform_changed();
                expect_eq(draw_pair(cache), 2, "14e: a rotated parent invalidates the child's exact matrix");
                set_sprite_extended_batch_for_test(1);
                expect_eq(draw_pair(cache), 1, "14e: a failed exact test can still pass the affine test");
                set_sprite_extended_batch_for_test(0);
                expect_eq(draw_pair(cache), 2, "14e: a cached affine result does not bypass exact-only batching");
                set_sprite_extended_batch_for_test(1);
                child->set_local_position({std::numeric_limits<float>::infinity(), 0, 0});
                expect_eq(draw_pair(cache), 2, "14e: a non-finite translation breaks the batch");
                child->set_local_position({0, 0, 0});
                parent->local_rotation = {0, 0, 0, 1};
                parent->mark_transform_changed();
                expect_eq(draw_pair(cache), 1, "14e: finite exact matrices batch again");
                child->set_parent(nullptr, false);

                cache.pass_stamp += 257;
                cache.sweep_stale();
                expect_eq(cache.free_slots.size(), size_t(3), "14e: both children and the parent were swept");
                child->local_rotation = q45;
                child->mark_transform_changed();
                set_sprite_extended_batch_for_test(0);
                expect_eq(draw_pair(cache), 2, "14e: reused slots forget their previous exact matrices");
                cache.reset_all();
                child->local_rotation = {0, 0, 0, 1};
                child->mark_transform_changed();
                expect_eq(draw_pair(cache), 1, "14e: a reset forgets previous matrix checks");
                set_sprite_extended_batch_for_test(1);
            }

            player::state.frame_count = saved_fc;
            clear_static_sprite_batches();
            set_sprite_static_batch_for_test(-1);
            set_sprite_extended_batch_for_test(-1);

            for (Object* o : std::initializer_list<Object*>{sr_h1, sr_h2, sr_h3, g_h1, g_h2, g_h3, sr_r1, sr_r2, g_r1,
                                                            g_r2, sr_d1, sr_d2, g_d1, g_d2, cam14, cam_go14, sp_hi,
                                                            sp_lo, mat14, sh14, tex14}) {
                retire_object(o);
            }
            flush_graveyard();
        }

        // 15. TrailRenderer & LineRenderer strip batching.
        {
            auto* sh = new Shader();
            {
                ShaderPass pass;
                auto add_stage = [&](StageProgram& stage, gfx::Stage kind) {
                    ProgramVariant variant;
                    variant.materialized = true;
                    variant.program = std::shared_ptr<gfx::Program>(dev.create_program(kind, nullptr, 0, nullptr));
                    stage.variants.push_back(std::move(variant));
                };
                add_stage(pass.vs, gfx::Stage::Vertex);
                add_stage(pass.ps, gfx::Stage::Fragment);
                TexBinding tb;
                tb.prop = property_id("_MainTex");
                tb.name = "_MainTex";
                tb.slot = 0;
                pass.ps.variants[0].textures.push_back(tb);
                sh->data = std::make_shared<ShaderData>();
                SubShader sub;
                sub.passes.push_back(std::move(pass));
                sh->data->subshaders.push_back(std::move(sub));
            }

            Texture2D* tx0 = make_1x1_rgba_texture(10);
            Texture2D* tx1 = make_1x1_rgba_texture(11);
            auto* mat0 = new Material();
            mat0->shader = sh;
            mat0->render_queue = 3000;
            mat0->props.set_texture(property_id("_MainTex"), tx0);
            auto* mat1 = new Material();
            mat1->shader = sh;
            mat1->render_queue = 3000;
            mat1->props.set_texture(property_id("_MainTex"), tx1);

            auto* cam_go = new GameObject();
            auto* cam_t = new Transform();
            cam_t->local_position = {0, 0, -10};
            cam_go->add_component(cam_t);
            auto* cam = new Camera();
            cam->orthographic = true;
            cam->orthographic_size = 5.0f;
            cam->near_clip = 0.1f;
            cam->far_clip = 100.0f;
            cam->culling_mask = 1u << 0;
            cam_go->add_component(cam);
            set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());

            NativeKeyframe wk{};
            wk.time = 0.0f;
            wk.value = 0.25f;

            auto make_trail = [&](float x, Material* mat, bool with_points) {
                auto* go = new GameObject();
                auto* t = new Transform();
                t->local_position = {x, 0, 0};
                go->add_component(t);
                auto* tr = new TrailRenderer();
                go->add_component(tr);
                tr->set_shared_material(0, mat);
                tr->width_multiplier = 1.0f;
                tr->width_curve.set_keys({wk});
                tr->emitting = false;
                tr->sorting_order = 0;
                if (with_points) tr->points = {{{x, 0, 0}, 0.0f}, {{x, 1, 0}, 0.1f}};
                return std::pair<GameObject*, TrailRenderer*>{go, tr};
            };

            // 15a: 4 matching trails + 1 empty trail in the middle collapse into 1 draw call (4 * 6 = 24 indices).
            auto [tg0, tr0] = make_trail(-2.0f, mat0, true);
            auto [tg1, tr1] = make_trail(-1.0f, mat0, true);
            auto [tg_empty, tr_empty] = make_trail(0.0f, mat0, false);
            auto [tg2, tr2] = make_trail(1.0f, mat0, true);
            auto [tg3, tr3] = make_trail(2.0f, mat0, true);

            dev.draw_calls = 0;
            dev.last_index_count = 0;
            render_camera_scene_components(cam, 100);
            expect_eq(dev.draw_calls, 1, "15a: 4 matching TrailRenderers (+ 1 empty) batch into 1 draw call");
            expect_eq(dev.last_index_count, 24u, "15a: batched TrailRenderers emit all 24 indices");

            // 15b: property block, mask interaction, or different material breaks the batch cleanly.
            tr2->edit_property_block().set_float(property_id("_Custom"), 1.0f);
            dev.draw_calls = 0;
            render_camera_scene_components(cam, 101);
            expect_eq(dev.draw_calls, 3, "15b: MaterialPropertyBlock splits TrailRenderer batch into 3 draws");

            tr2->clear_property_block();
            tr2->set_shared_material(0, mat1);
            dev.draw_calls = 0;
            render_camera_scene_components(cam, 102);
            expect_eq(dev.draw_calls, 3, "15b: distinct material splits TrailRenderer batch into 3 draws");

            for (GameObject* g : {tg0, tg1, tg_empty, tg2, tg3}) {
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }

            // 15c: 3 consecutive LineRenderers sharing a batchable material collapse into 1 draw call (18 indices).
            auto make_line = [&](float x, Material* mat) {
                auto* go = new GameObject();
                auto* t = new Transform();
                t->local_position = {x, 0, 0};
                go->add_component(t);
                auto* lr = new LineRenderer();
                go->add_component(lr);
                lr->set_shared_material(0, mat);
                lr->width_multiplier = 1.0f;
                lr->width_curve.set_keys({wk});
                lr->use_world_space = true;
                lr->positions = {{x, -1, 0}, {x, 1, 0}};
                return std::pair<GameObject*, LineRenderer*>{go, lr};
            };
            auto [lg0, lr0] = make_line(-1.0f, mat0);
            auto [lg1, lr1] = make_line(0.0f, mat0);
            auto [lg2, lr2] = make_line(1.0f, mat0);

            dev.draw_calls = 0;
            dev.last_index_count = 0;
            render_camera_scene_components(cam, 103);
            expect_eq(dev.draw_calls, 1, "15c: 3 matching LineRenderers batch into 1 draw call");
            expect_eq(dev.last_index_count, 18u, "15c: batched LineRenderers emit all 18 indices");

            for (GameObject* g : {lg0, lg1, lg2, cam_go}) {
                for (Component* c : g->components) retire_object(c);
                retire_object(g);
            }
            for (Object* o : std::vector<Object*>{mat0, mat1, tx0, tx1, sh}) retire_object(o);
            flush_graveyard();
        }

        // 16. GrabPass batching on !grabs(), override PassDrawPlan, masked batching, and static chunking/cooldown.
        {
            clear_static_sprite_batches();
            set_sprite_static_batch_for_test(1);
            set_sprite_extended_batch_for_test(1);

            auto make_cam16 = []() {
                auto* go = new GameObject();
                auto* t = new Transform();
                t->local_position = {0, 0, -10};
                go->add_component(t);
                auto* cam = new Camera();
                cam->orthographic = true;
                cam->orthographic_size = 10.0f;
                cam->near_clip = 0.1f;
                cam->far_clip = 100.0f;
                cam->culling_mask = 1u << 0;
                go->add_component(cam);
                set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());
                return std::pair<GameObject*, Camera*>{go, cam};
            };

            auto [cam_go16, cam16] = make_cam16();
            Texture2D* tex16 = make_1x1_rgba_texture(200);
            Texture2D* alpha16 = make_1x1_rgba_texture(128);
            Texture2D* extra16 = new Texture2D();
            extra16->width = 2;
            extra16->height = 4;
            extra16->texture_format = 4;
            extra16->pixels.assign(2 * 4 * 4, 255);
            extra16->dirty = true;

            auto make_canonical_vs16 = [&]() {
                ProgramVariant vs;
                vs.materialized = true;
                vs.canonical_object_transform = true;
                vs.canonical_object_transform_with_flip = true;
                vs.canonical_transform_order[0] = 1;
                vs.canonical_transform_order[1] = 0;
                vs.canonical_transform_order[2] = 2;
                vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                CBLayout cb;
                cb.slot = 0;
                cb.size = 128;
                CBParam p_o2w;
                p_o2w.name = "unity_ObjectToWorld";
                p_o2w.prop = property_id("unity_ObjectToWorld");
                p_o2w.offset = 0;
                p_o2w.rows = 4;
                p_o2w.columns = 4;
                p_o2w.matrix = true;
                cb.params.push_back(p_o2w);
                CBParam p_mvp;
                p_mvp.name = "UNITY_MATRIX_MVP";
                p_mvp.prop = property_id("UNITY_MATRIX_MVP");
                p_mvp.offset = 64;
                p_mvp.rows = 4;
                p_mvp.columns = 4;
                p_mvp.matrix = true;
                cb.params.push_back(p_mvp);
                vs.cbs.push_back(std::move(cb));
                return vs;
            };

            // 16a. GrabPass shader: on !dev.grabs() (Vita/GXM) GrabPass is skipped so PassDrawPlan and
            // CPU-transform batching activate; on dev.grabs() (PC D3D11) sprites stay unbatched.
            {
                auto* sh_grab = new Shader();
                sh_grab->data = std::make_shared<ShaderData>();
                SubShader sub;
                ShaderPass grab_pass;
                grab_pass.type = 2;  // GrabPass
                grab_pass.grab_name = "_GrabTexture";
                sub.passes.push_back(std::move(grab_pass));

                ShaderPass draw_pass;
                draw_pass.type = 0;
                draw_pass.vs.variants.push_back(make_canonical_vs16());
                {
                    ProgramVariant ps;
                    ps.materialized = true;
                    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    TexBinding tb;
                    tb.prop = property_id("_MainTex");
                    tb.name = "_MainTex";
                    tb.slot = 0;
                    ps.textures.push_back(tb);
                    draw_pass.ps.variants.push_back(std::move(ps));
                }
                sub.passes.push_back(std::move(draw_pass));
                sh_grab->data->subshaders.push_back(std::move(sub));

                auto* mat_grab = new Material();
                mat_grab->shader = sh_grab;
                mat_grab->render_queue = 3000;
                Sprite* sp_grab = make_quad_sprite(tex16);
                sp_grab->recompute_bounds();

                auto make_sr16 = [&](float x) {
                    auto* go = new GameObject();
                    auto* t = new Transform();
                    t->local_position = {x, 0, 0};
                    go->add_component(t);
                    auto* sr = make_sprite_renderer(go, sp_grab, mat_grab);
                    sr->sorting_order = 1;
                    return std::pair<GameObject*, SpriteRenderer*>{go, sr};
                };
                auto [g0, sr0] = make_sr16(-3.0f);
                auto [g1, sr1] = make_sr16(0.0f);
                auto [g2, sr2] = make_sr16(3.0f);

                dev.supports_grabs = false;
                dev.draw_calls = 0;
                expect(material_allows_cpu_transform_batching(mat_grab, true, true),
                       "16a: GrabPass material allows CPU-transform batching when !dev.grabs()");
                render_camera_scene_components(cam16, 200);
                expect_eq(dev.draw_calls, 1, "16a: 3 GrabPass sprites batch into 1 draw when !dev.grabs()");

                dev.supports_grabs = true;
                mat_grab->touch_keywords();  // rebuild PassCache under grabs()==true
                clear_static_sprite_batches();
                dev.draw_calls = 0;
                expect(!material_allows_cpu_transform_batching(mat_grab, true, true),
                       "16a: GrabPass material disables CPU-transform batching when dev.grabs()");
                render_camera_scene_components(cam16, 201);
                expect_eq(dev.draw_calls, 3, "16a: 3 GrabPass sprites stay unbatched (3 draws) when dev.grabs()");
                dev.supports_grabs = false;

                for (Object* o : std::initializer_list<Object*>{sr0, sr1, sr2, g0, g1, g2, sp_grab, mat_grab, sh_grab})
                    retire_object(o);
                flush_graveyard();
            }

            // 16b. Override PassDrawPlan: unreferenced secondary texture hits zero-reupload plain plan;
            // active MPB uniform + texture + derived _TexelSize + state override patches cleanly without
            // mutating the material's base PassDrawPlan; split-alpha batching binds _AlphaTex + _EnableExternalAlpha.
            {
                auto* sh_ovr = new Shader();
                sh_ovr->data = std::make_shared<ShaderData>();
                SubShader sub;
                ShaderPass pass;
                pass.state.src = {5.0f, property_id("_SrcBlend")};  // default SrcAlpha (5)
                pass.vs.variants.push_back(make_canonical_vs16());
                {
                    ProgramVariant ps;
                    ps.materialized = true;
                    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    CBLayout cb;
                    cb.slot = 0;
                    cb.size = 64;
                    CBParam p_col;
                    p_col.prop = property_id("_Color");
                    p_col.name = "_Color";
                    p_col.offset = 0;
                    p_col.rows = 4;
                    p_col.columns = 1;
                    p_col.type = 0;
                    cb.params.push_back(p_col);
                    CBParam p_texel;
                    p_texel.prop = property_id("_ExtraTex_TexelSize");
                    p_texel.name = "_ExtraTex_TexelSize";
                    p_texel.offset = 16;
                    p_texel.rows = 4;
                    p_texel.columns = 1;
                    p_texel.type = 0;
                    cb.params.push_back(p_texel);
                    CBParam p_ext_alpha;
                    p_ext_alpha.prop = property_id("_EnableExternalAlpha");
                    p_ext_alpha.name = "_EnableExternalAlpha";
                    p_ext_alpha.offset = 32;
                    p_ext_alpha.rows = 1;
                    p_ext_alpha.columns = 1;
                    p_ext_alpha.type = 0;
                    cb.params.push_back(p_ext_alpha);
                    ps.cbs.push_back(cb);

                    TexBinding tb0;
                    tb0.prop = property_id("_MainTex");
                    tb0.name = "_MainTex";
                    tb0.slot = 0;
                    ps.textures.push_back(tb0);
                    TexBinding tb1;
                    tb1.prop = property_id("_ExtraTex");
                    tb1.name = "_ExtraTex";
                    tb1.slot = 1;
                    ps.textures.push_back(tb1);
                    TexBinding tb2;
                    tb2.prop = property_id("_AlphaTex");
                    tb2.name = "_AlphaTex";
                    tb2.slot = 2;
                    ps.textures.push_back(tb2);
                    pass.ps.variants.push_back(std::move(ps));
                }
                sub.passes.push_back(std::move(pass));
                sh_ovr->data->subshaders.push_back(std::move(sub));

                auto* mat_ovr = new Material();
                mat_ovr->shader = sh_ovr;
                mat_ovr->render_queue = 3000;
                const float base_col[4] = {0.25f, 0.5f, 0.75f, 1.0f};
                mat_ovr->props.set_vector(property_id("_Color"), base_col);
                mat_ovr->props.set_float(property_id("_SrcBlend"), 5.0f);

                Sprite* sp_sec = make_quad_sprite(tex16);
                sp_sec->secondary_textures.push_back({"_UnusedSecondary", extra16});
                sp_sec->recompute_bounds();

                auto* go_sec = new GameObject();
                auto* t_sec = new Transform();
                go_sec->add_component(t_sec);
                auto* sr_sec = make_sprite_renderer(go_sec, sp_sec, mat_ovr);
                sr_sec->sorting_order = 1;

                // First draw warms PassDrawPlan; second draw with unreferenced secondary texture must reuse
                // the same versioned PS CB0 without rebuilding or calling unversioned set_constants.
                dev.last_ps_cb0_version = 0;
                render_camera_scene_components(cam16, 210);
                const uint64_t ver1 = dev.last_ps_cb0_version;
                expect(ver1 != 0, "16b: unreferenced secondary texture uses versioned PassDrawPlan PS CB0");
                render_camera_scene_components(cam16, 211);
                expect_eq(dev.last_ps_cb0_version, ver1,
                          "16b: unreferenced secondary texture preserves identical PS CB0 version across draws");

                // Active MPB overrides _Color, _ExtraTex (dirty 2x4 texture -> _ExtraTex_TexelSize), and _SrcBlend.
                const float ovr_col[4] = {0.9f, 0.1f, 0.2f, 0.8f};
                sr_sec->edit_property_block().set_vector(property_id("_Color"), ovr_col);
                sr_sec->edit_property_block().set_texture(property_id("_ExtraTex"), extra16);
                sr_sec->edit_property_block().set_float(property_id("_SrcBlend"), 1.0f);  // One (1)
                dev.draw_calls = 0;
                render_camera_scene_components(cam16, 212);
                expect_eq(dev.draw_calls, 1, "16b: MPB sprite draws once via override PassDrawPlan");
                expect(dev.last_ps_cb0.size() >= 36, "16b: PS CB0 uploaded");
                float got_col[4] = {}, got_texel[4] = {};
                std::memcpy(got_col, dev.last_ps_cb0.data(), 16);
                std::memcpy(got_texel, dev.last_ps_cb0.data() + 16, 16);
                expect_near(got_col[0], 0.9f, 1e-4f, "16b: MPB _Color.r patched into PS CB0");
                expect_near(got_col[3], 0.8f, 1e-4f, "16b: MPB _Color.a patched into PS CB0");
                expect_near(got_texel[0], 0.5f, 1e-4f, "16b: MPB dirty _ExtraTex_TexelSize.x == 1/2");
                expect_near(got_texel[1], 0.25f, 1e-4f, "16b: MPB dirty _ExtraTex_TexelSize.y == 1/4");
                expect_near(got_texel[2], 2.0f, 1e-4f, "16b: MPB dirty _ExtraTex_TexelSize.z == 2");
                expect_near(got_texel[3], 4.0f, 1e-4f, "16b: MPB dirty _ExtraTex_TexelSize.w == 4");
                expect_eq(int(dev.last_state.blend.src), 1, "16b: MPB state prop _SrcBlend applied");

                // Clearing MPB restores base material _Color and _SrcBlend (base PassDrawPlan was not mutated).
                sr_sec->clear_property_block();
                render_camera_scene_components(cam16, 213);
                std::memcpy(got_col, dev.last_ps_cb0.data(), 16);
                expect_near(got_col[0], 0.25f, 1e-4f, "16b: base material _Color.r preserved after MPB draw");
                expect_eq(int(dev.last_state.blend.src), 5, "16b: base material _SrcBlend preserved after MPB draw");

                // Split-alpha batching through submit_sprite_draw_with_overrides.
                set_renderer_enabled(sr_sec, false);
                Sprite* sp_alpha = make_quad_sprite(tex16, alpha16);
                sp_alpha->recompute_bounds();
                auto* ga0 = new GameObject();
                auto* ta0 = new Transform();
                ta0->local_position = {-2, 0, 0};
                ga0->add_component(ta0);
                auto* sra0 = make_sprite_renderer(ga0, sp_alpha, mat_ovr);
                auto* ga1 = new GameObject();
                auto* ta1 = new Transform();
                ta1->local_position = {2, 0, 0};
                ga1->add_component(ta1);
                auto* sra1 = make_sprite_renderer(ga1, sp_alpha, mat_ovr);

                dev.draw_calls = 0;
                render_camera_scene_components(cam16, 214);
                expect_eq(dev.draw_calls, 1, "16b: 2 split-alpha sprites batch into 1 draw via override PassDrawPlan");
                float ext_alpha = 0.0f;
                std::memcpy(&ext_alpha, dev.last_ps_cb0.data() + 32, 4);
                expect_near(ext_alpha, 1.0f, 1e-4f, "16b: split-alpha batch sets _EnableExternalAlpha == 1");
                expect(dev.last_ps_tex[2] != nullptr, "16b: split-alpha batch binds _AlphaTex on slot 2");

                for (Object* o :
                     std::initializer_list<Object*>{sr_sec, go_sec, sra0, ga0, sra1, ga1, sp_sec, sp_alpha, mat_ovr, sh_ovr})
                    retire_object(o);
                flush_graveyard();
            }

            // 16c. Masked sprite early-skip (invisible VisibleInsideMask does zero draws/uploads) and
            // consecutive masked sprites with identical resolved stencil batch into 1 draw call.
            {
                auto* sh_m = new Shader();
                sh_m->data = std::make_shared<ShaderData>();
                SubShader sub;
                ShaderPass pass;
                pass.vs.variants.push_back(make_canonical_vs16());
                {
                    ProgramVariant ps;
                    ps.materialized = true;
                    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    TexBinding tb;
                    tb.prop = property_id("_MainTex");
                    tb.name = "_MainTex";
                    tb.slot = 0;
                    ps.textures.push_back(tb);
                    pass.ps.variants.push_back(std::move(ps));
                }
                sub.passes.push_back(std::move(pass));
                sh_m->data->subshaders.push_back(std::move(sub));

                auto* mat_m = new Material();
                mat_m->shader = sh_m;
                mat_m->render_queue = 3000;
                Sprite* sp_m = make_quad_sprite(tex16);
                sp_m->recompute_bounds();

                auto make_masked_sr = [&](float x, int32_t interaction, int32_t order, bool flip_x) {
                    auto* go = new GameObject();
                    auto* t = new Transform();
                    t->local_position = {x, 0, 0};
                    go->add_component(t);
                    auto* sr = make_sprite_renderer(go, sp_m, mat_m);
                    sr->mask_interaction = interaction;
                    sr->sorting_order = order;
                    sr->flip_x = flip_x;
                    return std::pair<GameObject*, SpriteRenderer*>{go, sr};
                };

                // No SpriteMask in scene: VisibleInsideMask sprite is invisible -> 0 draws, 0 transient writes even when flipped.
                auto [gm0, srm0] = make_masked_sr(-3.0f, 1, 5, true);
                auto [gm1, srm1] = make_masked_sr(0.0f, 1, 5, false);
                auto [gm2, srm2] = make_masked_sr(3.0f, 1, 5, false);
                dev.draw_calls = 0;
                dev.write_buffer_calls = 0;
                render_camera_scene_components(cam16, 220);
                expect_eq(dev.draw_calls, 0, "16c: invisible VisibleInsideMask sprites emit 0 draws");
                expect_eq(dev.write_buffer_calls, 0, "16c: early mask skip avoids transient buffer uploads");

                // Add a covering SpriteMask: 3 consecutive VisibleInsideMask sprites batch into 1 draw (+1 mask draw).
                auto* mask_go = new GameObject();
                auto* mask_t = new Transform();
                mask_go->add_component(mask_t);
                auto* sm = new SpriteMask();
                mask_go->add_component(sm);
                sm->sprite = sp_m;
                sm->enabled = true;
                sm->is_custom_range_active = false;

                dev.draw_calls = 0;
                dev.last_index_count = 0;
                render_camera_scene_components(cam16, 221);
                // 3 matching VisibleInsideMask sprites batch into 1 draw (draw_sprite_mask has no built-in Sprites/Default shader in unit tests).
                expect_eq(dev.draw_calls, 1, "16c: 3 matching VisibleInsideMask sprites batch into 1 draw");
                expect_eq(dev.last_index_count, 18u, "16c: 3 masked sprites batched into 18 indices");
                expect(dev.last_state.stencil.enabled, "16c: batched masked draw has stencil enabled");
                expect_eq(int(dev.last_state.stencil.front.comp), 6, "16c: VisibleInsideMask uses NotEqual (6)");

                // Reverse creation order within two layers, then compare the full draw with scalar expansion.
                {
                    auto& layers = const_cast<assets::Settings&>(assets::settings()).sorting_layers;
                    auto saved = layers;
                    layers = {{"Back", 42, 0}, {"Front", 17, 1}};
                    srm0->enabled = srm1->enabled = srm2->enabled = false;
                    auto* sp = make_quad_sprite(tex16);
                    sp->rect = sp->texture_rect = {0, 0, 1, 1};
                    sp->pixels_per_unit = 1;
                    sp->recompute_bounds();
                    std::vector<SpriteRenderer*> crowd(256);
                    for (int i = 255; i >= 0; --i) {
                        auto [go, sr] = make_masked_sr(float(i % 16) - 8, 1, i % 128, i & 1);
                        sr->sprite = sp;
                        sr->sorting_layer_id = i < 128 ? 42 : 17;
                        sr->flip_y = (i & 2) != 0;
                        sr->size = {2, 2};
                        sr->draw_mode = i % 8 == 0 ? 1 : i % 8 == 1 ? 2 : 0;
                        sr->color.r = float(i) / 256;
                        if (i % 3 == 0) go->transform()->local_rotation = {0, 0, 0.6f, 0.8f};
                        crowd[i] = sr;
                    }
                    const int saved_frame = player::state.frame_count;
                    int frame_id = 1000;
                    for (int stage = 0; stage < 3; ++stage) {
                        const bool moving = stage != 0;
                        if (stage == 2) {
                            // Invalidate a subset of repeated generated meshes within one draw.
                            crowd[8]->size = {3, 1};
                            for (int i : {9, 17, 25}) {
                                crowd[i]->size = {2.5f, 2};
                                crowd[i]->tile_mode = i == 25 ? 0 : 1;
                                crowd[i]->adaptive_mode_threshold = i == 9 ? 0.25f : 0.75f;
                            }
                        }
                        auto frame = [&] {
                            if (moving) {
                                for (auto* sr : crowd) {
                                    auto* t = sr->game_object->transform();
                                    t->set_local_position({t->local_position.x, float(frame_id % 8) - 4, 0});
                                }
                            }
                            dev.draw_calls = dev.write_buffer_calls = 0;
                            player::state.frame_count = ++frame_id;
                            render_camera_scene_components(cam16, frame_id);
                        };
                        for (int i = 0; i < 5; ++i) frame();
                        bool ok = dev.draw_calls == 1 && dev.last_state.stencil.enabled &&
                                  dev.last_stream0_stride == 36 && dev.last_stream0_buf && dev.last_ib;
                        std::vector<Vector3> pos;
                        std::vector<Vector2> uv;
                        std::vector<Color> col;
                        std::vector<uint16_t> idx;
                        detail::TransformWorldCache cache;
                        cache.begin_pass(true, frame_id);
                        for (auto* sr : crowd) {
                            const auto slot = cache.resolve_idx(sr->game_object->transform());
                            ok &= append_sprite_to_batch(sr, cache.world_at(slot), pos, uv, col, idx);
                        }
                        if (ok) {
                            auto& vb = static_cast<CountingBuffer*>(dev.last_stream0_buf)->data;
                            auto& ib = static_cast<CountingBuffer*>(dev.last_ib)->data;
                            const size_t off = size_t(dev.last_first_index) * 2;
                            ok = dev.last_index_count == idx.size() && off + idx.size() * 2 <= ib.size() &&
                                 !std::memcmp(ib.data() + off, idx.data(), idx.size() * 2) &&
                                 dev.last_stream0_offset + pos.size() * 36 <= vb.size();
                            for (size_t i = 0; ok && i < pos.size(); ++i) {
                                const auto* v = vb.data() + dev.last_stream0_offset + i * 36;
                                ok = !std::memcmp(v, &pos[i], 12) && !std::memcmp(v + 12, &uv[i], 8) &&
                                     !std::memcmp(v + 20, &col[i], 16);
                            }
                        }
                        expect(ok, "256 masked sprites match scalar positions, UVs, tints and winding in layer order");
                        expect((dev.write_buffer_calls > 0) == moving, "only moving crowd uploads after warmup");
                        if (stage < 2 && std::getenv("RADICAL_HOTPATH_BENCH")) {
                            using Clock = std::chrono::steady_clock;
                            const auto start = Clock::now();
                            for (int i = 0; i < 256; ++i) frame();
                            const auto us = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
                            std::printf("BENCH sprites moving=%d %.2f us/frame\n", moving, us / 256);
                        }
                    }
                    clear_static_sprite_batches();
                    for (auto* sr : crowd) {
                        auto* go = sr->game_object;
                        for (auto* c : go->components) retire_object(c);
                        retire_object(go);
                    }
                    retire_object(sp);
                    flush_graveyard();
                    srm0->enabled = srm1->enabled = srm2->enabled = true;
                    player::state.frame_count = saved_frame;
                    layers = std::move(saved);
                }

                // Changing the 3rd sprite to VisibleOutsideMask (2) splits the batch (+1 draw with Equal (3)).
                srm2->mask_interaction = 2;
                dev.draw_calls = 0;
                dev.last_index_count = 0;
                render_camera_scene_components(cam16, 222);
                expect_eq(dev.draw_calls, 2, "16c: mismatched mask interaction splits batch (2 inside + 1 outside)");
                expect_eq(dev.last_index_count, 6u, "16c: trailing VisibleOutsideMask sprite draws 6 indices");
                expect_eq(int(dev.last_state.stencil.front.comp), 3, "16c: VisibleOutsideMask uses Equal (3)");

                // 16c2. Mid-camera stencil_discard_epoch() increment (tile-based GXM non-storing scene split)
                // invalidates both static (<= 4) and dynamic (> 4) SpriteMask caches and forces clean re-materialization.
                {
                    sm->set_shared_material(0, mat_m);  // give mask a drawable shader so mask writes emit GPU draws
                    // Use 2 separate-interaction sprites (inside then outside) so they draw in 2 separate calls.
                    srm0->mask_interaction = 1;
                    srm0->sorting_order = 5;
                    set_renderer_enabled(srm1, false);
                    srm2->mask_interaction = 2;
                    srm2->sorting_order = 6;
                    sm->is_custom_range_active = true;
                    sm->back_sorting_order = 0;
                    sm->front_sorting_order = 10;

                    // Static path (<= 4 ranges): 1 mask draw + 2 sprite draws = 3 without discard;
                    // discarding after draw #2 (sprite 0) forces 1 static mask redraw before sprite 2 -> 4 draws.
                    dev.draw_calls = 0;
                    dev.discard_stencil_after_draw = -1;
                    render_camera_scene_components(cam16, 223);
                    expect_eq(dev.draw_calls, 3, "16c2: static mask path without discard emits 3 draws (1 mask + 2 sprites)");

                    dev.draw_calls = 0;
                    dev.discard_stencil_after_draw = 2;
                    render_camera_scene_components(cam16, 224);
                    dev.discard_stencil_after_draw = -1;
                    expect_eq(dev.draw_calls, 4, "16c2: static mask path re-draws mask after stencil_discard_epoch bump (4 draws)");

                    // Dynamic path (> 4 ranges): add 4 more custom-range masks (5 total ranges).
                    std::vector<Object*> extra_objs;
                    for (int k = 1; k <= 4; ++k) {
                        auto* mgo = new GameObject();
                        mgo->add_component(new Transform());
                        auto* esm = new SpriteMask();
                        mgo->add_component(esm);
                        esm->sprite = sp_m;
                        esm->set_shared_material(0, mat_m);
                        esm->enabled = true;
                        esm->is_custom_range_active = true;
                        esm->back_sorting_order = k * 10;
                        esm->front_sorting_order = k * 10 + 10;
                        extra_objs.push_back(esm);
                        extra_objs.push_back(mgo);
                    }
                    dev.draw_calls = 0;
                    dev.discard_stencil_after_draw = -1;
                    render_camera_scene_components(cam16, 225);
                    expect_eq(dev.draw_calls, 3, "16c2: dynamic mask path without discard emits 3 draws (1 pre-warm + 2 sprites)");

                    dev.draw_calls = 0;
                    dev.discard_stencil_after_draw = 2;
                    render_camera_scene_components(cam16, 226);
                    dev.discard_stencil_after_draw = -1;
                    expect_eq(dev.draw_calls, 4, "16c2: dynamic mask path resets bit cache and re-materializes after stencil_discard_epoch bump (4 draws)");

                    // 16c3. Mid-materialization discard on dynamic (>4 ranges) path:
                    // Range 0 (0,10] + Range 1 (1,10] both cover srm0 (order 5); ranges 2..4 keep dynamic path active.
                    // Discard right after draw #1 (range 0 -> 0x80) causes range 1 to write post-discard into 0x40;
                    // retry must explicitly clear 0x40 (StencilOp::Zero) before resetting and re-materializing.
                    auto* esm1 = static_cast<SpriteMask*>(extra_objs[0]);
                    esm1->back_sorting_order = 1;
                    esm1->front_sorting_order = 10;
                    set_renderer_enabled(srm2, false);

                    dev.draw_calls = 0;
                    dev.stencil_clear_draws = 0;
                    dev.stencil_test_draws = 0;
                    dev.stencil_clear_write_mask_or = 0;
                    dev.discard_stencil_after_draw = 1;
                    render_camera_scene_components(cam16, 227);
                    dev.discard_stencil_after_draw = -1;
                    // Discard fires inside draw #1 (range 0 -> 0x80), so both range 0 (0x80, potentially in new scene)
                    // and range 1 (0x40, post-discard) are conservatively cleared before resetting and retrying.
                    expect_eq(dev.stencil_clear_draws, 2,
                              "16c3: mid-materialization discard clears both post-discard bits before retrying");
                    expect_eq(int(dev.stencil_clear_write_mask_or), 0xc0,
                              "16c3: post-discard cleanup clears bits 0x80 and 0x40");
                    expect_eq(dev.stencil_test_draws, 1,
                              "16c3: masked sprite draws after clean retry completes");

                    // Persistent discard during dynamic materialization: both attempts discard -> fails closed (0 sprite draws).
                    dev.draw_calls = 0;
                    dev.stencil_test_draws = 0;
                    dev.discard_on_every_stencil_write = true;
                    render_camera_scene_components(cam16, 228);
                    dev.discard_on_every_stencil_write = false;
                    expect_eq(dev.stencil_test_draws, 0,
                              "16c3: persistent discard during dynamic materialization fails closed (0 sprite draws)");

                    // 16c5. Backend draw rejection (draw_checked returns false on stencil clears) poisons slots
                    // instead of recycling stale bits; 5th range fails closed rather than drawing with stale stencil.
                    esm1->back_sorting_order = 10;
                    esm1->front_sorting_order = 20;
                    std::vector<Object*> five_objs;
                    for (int k = 0; k < 5; ++k) {
                        auto [g, r] = make_masked_sr(float(k - 2), 1, k * 10 + 5, false);
                        five_objs.push_back(r);
                        five_objs.push_back(g);
                    }
                    set_renderer_enabled(srm0, false);
                    dev.draw_calls = 0;
                    dev.stencil_test_draws = 0;
                    dev.reject_stencil_clear_draws = true;
                    render_camera_scene_components(cam16, 229);
                    dev.reject_stencil_clear_draws = false;
                    expect_eq(dev.stencil_test_draws, 4,
                              "16c5: backend clear rejection poisons all 4 slots so 5th range fails closed (4 sprite draws, not 5)");

                    // 16c6. Fallback mask write records exact writer material (default_sprite_material):
                    // eviction clear MUST use default_sprite_material (NOT downgrade to narrower mat_m), and if
                    // default_sprite_material is rejected on clear, slot 0 MUST be poisoned rather than downgraded.
                    {
                        auto* sh_def = new Shader();
                        sh_def->data = std::make_shared<ShaderData>();
                        SubShader sub_d;
                        ShaderPass pass_d;
                        pass_d.vs.variants.push_back(make_canonical_vs16());
                        gfx::Program* ps_def_raw = nullptr;
                        {
                            ProgramVariant ps;
                            ps.materialized = true;
                            auto prog = std::shared_ptr<gfx::Program>(
                                dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                            ps_def_raw = prog.get();
                            ps.program = std::move(prog);
                            TexBinding tb;
                            tb.prop = property_id("_MainTex");
                            tb.name = "_MainTex";
                            tb.slot = 0;
                            ps.textures.push_back(tb);
                            pass_d.ps.variants.push_back(std::move(ps));
                        }
                        sub_d.passes.push_back(std::move(pass_d));
                        sh_def->data->subshaders.push_back(std::move(sub_d));

                        gfx::Program* ps_mask_raw = sh_m->data->subshaders[0].passes[0].ps.variants[0].program.get();
                        Material* def_mat = default_sprite_material();
                        Shader* saved_def_sh = def_mat->shader;
                        def_mat->shader = sh_def;

                        // Subtest A: first mat_m write (range 0 -> slot 0x80) is rejected -> falls back to def_mat.
                        // When range 4 evicts slot 0x80, eviction clear MUST use ps_def_raw (NOT ps_mask_raw!).
                        dev.draw_calls = 0;
                        dev.stencil_clear_draws = 0;
                        dev.stencil_test_draws = 0;
                        dev.stencil_clear_write_mask_or = 0;
                        dev.stencil_clear_ps.clear();
                        dev.reject_ps_once = ps_mask_raw;
                        dev.reject_clear_ps = nullptr;
                        render_camera_scene_components(cam16, 232);
                        expect_eq(dev.stencil_clear_draws, 1, "16c6a: evicting fallback-written slot 0 emits 1 clear");
                        expect(dev.stencil_clear_ps.size() == 1 && dev.stencil_clear_ps[0] == ps_def_raw,
                               "16c6a: eviction clear uses exact fallback material (default_sprite_material), not alpha-clipped mask material");
                        expect_eq(int(dev.stencil_clear_write_mask_or), 0x80,
                                  "16c6a: evicted LRU slot 0 (0x80) cleanly");
                        expect_eq(dev.stencil_test_draws, 5, "16c6a: all 5 masked sprites draw cleanly");

                        // Subtest B: first mat_m write falls back to def_mat, AND def_mat clears are rejected.
                        // Even though ps_mask_raw would succeed, slot 0 (0x80) MUST NOT downgrade to ps_mask_raw;
                        // it must be poisoned and slot 1 (0x40, written by ps_mask_raw) evicted cleanly instead!
                        dev.draw_calls = 0;
                        dev.stencil_clear_draws = 0;
                        dev.stencil_test_draws = 0;
                        dev.stencil_clear_write_mask_or = 0;
                        dev.stencil_clear_ps.clear();
                        dev.reject_ps_once = ps_mask_raw;
                        dev.reject_clear_ps = ps_def_raw;
                        render_camera_scene_components(cam16, 233);
                        dev.reject_clear_ps = nullptr;
                        expect_eq(dev.stencil_clear_draws, 1,
                                  "16c6b: slot 0 clear failure poisons 0x80 and evicts clean slot 1 (0x40)");
                        expect(dev.stencil_clear_ps.size() == 1 && dev.stencil_clear_ps[0] == ps_mask_raw &&
                                   dev.stencil_clear_write_mask_or == 0x40,
                               "16c6b: slot 0 (0x80) never downgraded to ps_mask_raw; clean slot 1 (0x40) cleared with its own writer");
                        expect_eq(dev.stencil_test_draws, 5,
                                  "16c6b: 5th sprite still renders cleanly using non-poisoned slot 1 (0x40)");

                        def_mat->shader = saved_def_sh;
                        retire_object(sh_def);
                    }
                    for (Object* o : five_objs) retire_object(o);

                    for (Object* o : extra_objs) retire_object(o);
                    set_renderer_enabled(srm0, true);
                    set_renderer_enabled(srm1, false);
                    set_renderer_enabled(srm2, false);

                    // 16c4. Mid-redraw discard on static (<=4 ranges) path: 2 static masks (ranges 0 & 1).
                    auto* m2_go = new GameObject();
                    m2_go->add_component(new Transform());
                    auto* sm2 = new SpriteMask();
                    m2_go->add_component(sm2);
                    sm2->sprite = sp_m;
                    sm2->set_shared_material(0, mat_m);
                    sm2->enabled = true;
                    sm2->is_custom_range_active = true;
                    sm2->back_sorting_order = 1;
                    sm2->front_sorting_order = 10;

                    dev.draw_calls = 0;
                    dev.stencil_clear_draws = 0;
                    dev.stencil_test_draws = 0;
                    dev.stencil_clear_write_mask_or = 0;
                    dev.discard_stencil_after_draw = 1;
                    render_camera_scene_components(cam16, 230);
                    dev.discard_stencil_after_draw = -1;
                    expect_eq(dev.stencil_clear_draws, 2,
                              "16c4: static mid-redraw discard clears both post-discard masks before retrying");
                    expect_eq(int(dev.stencil_clear_write_mask_or), 0xc0,
                              "16c4: static post-discard cleanup clears bits 0x80 and 0x40");
                    expect_eq(dev.stencil_test_draws, 1,
                              "16c4: static path draws masked sprite after clean retry");

                    dev.draw_calls = 0;
                    dev.stencil_test_draws = 0;
                    dev.discard_on_every_stencil_write = true;
                    render_camera_scene_components(cam16, 231);
                    dev.discard_on_every_stencil_write = false;
                    expect_eq(dev.stencil_test_draws, 0,
                              "16c4: persistent discard on static path fails closed (0 sprite draws)");

                    retire_object(sm2);
                    retire_object(m2_go);
                    set_renderer_enabled(srm1, true);
                    set_renderer_enabled(srm2, true);
                }

                for (Object* o :
                     std::initializer_list<Object*>{srm0, gm0, srm1, gm1, srm2, gm2, sm, mask_go, sp_m, mat_m, sh_m})
                    retire_object(o);
                flush_graveyard();
            }

            // 16d. High-vertex static batch chunking <= 240 KiB VB (zero dedicated buffer allocs) & moving cooldown.
            {
                clear_static_sprite_batches();
                auto* sh_s = new Shader();
                sh_s->data = std::make_shared<ShaderData>();
                SubShader sub;
                ShaderPass pass;
                pass.vs.variants.push_back(make_canonical_vs16());
                {
                    ProgramVariant ps;
                    ps.materialized = true;
                    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    TexBinding tb;
                    tb.prop = property_id("_MainTex");
                    tb.name = "_MainTex";
                    tb.slot = 0;
                    ps.textures.push_back(tb);
                    pass.ps.variants.push_back(std::move(ps));
                }
                sub.passes.push_back(std::move(pass));
                sh_s->data->subshaders.push_back(std::move(sub));

                auto* mat_s = new Material();
                mat_s->shader = sh_s;
                mat_s->render_queue = 3000;

                // 1024-vertex sprite: 8 mixed-color sprites = 8 * 1024 * 36 = 294,912 B (> 240 KiB chunk cap),
                // so static chunking splits into [6 sprites = 221 KiB VB] + [2 sprites = 74 KiB VB], both
                // staying inside shared 1 MiB geometry_pool pages with zero dedicated buffer allocations.
                auto* sp_big = new Sprite();
                sp_big->texture = tex16;
                sp_big->positions.reserve(1024);
                sp_big->uvs.reserve(1024);
                for (int k = 0; k < 1024; ++k) {
                    const float a = float(k) * (6.2831853f / 1024.0f);
                    sp_big->positions.push_back({std::cos(a) * 0.5f, std::sin(a) * 0.5f, 0.0f});
                    sp_big->uvs.push_back({0.5f, 0.5f});
                }
                for (uint16_t k = 1; k + 1 < 1024; ++k) {
                    sp_big->indices.push_back(0);
                    sp_big->indices.push_back(k);
                    sp_big->indices.push_back(uint16_t(k + 1));
                }
                sp_big->recompute_bounds();

                std::vector<GameObject*> big_gos;
                std::vector<SpriteRenderer*> big_srs;
                for (int k = 0; k < 8; ++k) {
                    auto* go = new GameObject();
                    auto* t = new Transform();
                    t->local_position = {float(k) * 0.5f - 2.0f, 0.0f, 0.0f};
                    go->add_component(t);
                    auto* sr = make_sprite_renderer(go, sp_big, mat_s);
                    sr->color = {0.2f + 0.08f * float(k), 0.5f, 0.8f, 1.0f};
                    sr->sorting_order = 10;
                    big_gos.push_back(go);
                    big_srs.push_back(sr);
                }

                const int saved_fc = player::state.frame_count;
                dev.max_created_dedicated_vb = 0;
                for (int f = 300; f < 304; ++f) {
                    player::state.frame_count = f;
                    dev.draw_calls = 0;
                    render_camera_scene_components(cam16, f);
                }
                expect_eq(dev.draw_calls, 2, "16d: 8 tinted 1024-vert sprites promote into 2 static chunks on frame 4");
                expect_eq(dev.max_created_dedicated_vb, size_t(0),
                          "16d: chunked static VBs stay <= 240 KiB (zero dedicated geometry_pool buffers)");

                player::state.frame_count = 304;
                dev.draw_calls = 0;
                dev.write_buffer_calls = 0;
                render_camera_scene_components(cam16, 304);
                expect_eq(dev.draw_calls, 2, "16d: frame 5 hits both cached static chunks");
                expect_eq(dev.write_buffer_calls, 0, "16d: frame 5 cached static chunks perform zero buffer writes");

                // Moving-run cooldown: continuously moving run skips snapshots during cooldown, then promotes once still.
                for (auto* sr : big_srs) set_renderer_enabled(sr, false);
                Sprite* sp_q = make_quad_sprite(tex16);
                sp_q->recompute_bounds();
                auto* gmv0 = new GameObject();
                auto* tmv0 = new Transform();
                gmv0->add_component(tmv0);
                auto* srmv0 = make_sprite_renderer(gmv0, sp_q, mat_s);
                auto* gmv1 = new GameObject();
                auto* tmv1 = new Transform();
                tmv1->local_position = {2.0f, 0.0f, 0.0f};
                gmv1->add_component(tmv1);
                auto* srmv1 = make_sprite_renderer(gmv1, sp_q, mat_s);

                for (int f = 310; f < 316; ++f) {
                    tmv0->set_local_position({float(f - 310) * 0.1f, 0.0f, 0.0f});
                    player::state.frame_count = f;
                    dev.draw_calls = 0;
                    render_camera_scene_components(cam16, f);
                    expect_eq(dev.draw_calls, 1, "16d: moving quad run stays dynamically batched in 1 draw");
                }
                // Hold still: cooldown expires within <= 5 frames, re-snapshots, and promotes on the next static frame.
                for (int f = 316; f < 323; ++f) {
                    player::state.frame_count = f;
                    dev.draw_calls = 0;
                    dev.write_buffer_calls = 0;
                    render_camera_scene_components(cam16, f);
                }
                expect_eq(dev.draw_calls, 1, "16d: previously moving run still draws in 1 call once static");
                expect_eq(dev.write_buffer_calls, 0, "16d: moving run exits cooldown and promotes once static");

                player::state.frame_count = saved_fc;
                for (size_t k = 0; k < big_gos.size(); ++k) {
                    retire_object(big_srs[k]);
                    retire_object(big_gos[k]);
                }
                for (Object* o : std::initializer_list<Object*>{srmv0, gmv0, srmv1, gmv1, sp_q, sp_big, mat_s, sh_s})
                    retire_object(o);
                flush_graveyard();
            }

            clear_static_sprite_batches();
            set_sprite_static_batch_for_test(-1);
            set_sprite_extended_batch_for_test(-1);
            for (Object* o : std::initializer_list<Object*>{cam16, cam_go16, tex16, alpha16, extra16})
                retire_object(o);
            flush_graveyard();
        }

        // 17. UI canvas cost optimizations:
        //   17a: cullTransparentMesh all-vertex-alpha-0 culling (UI/Default only, _StencilOp==0, shader & _StencilOp watch)
        //   17b: zero-area collapsed quad culling (exempting Mask, depth-writing, and stencil-writing materials + in-place watch)
        //   17c: VS-input channel pruning (120B/8-attrib uGUI mesh -> 36B/3-attrib) + in-place SetMesh
        //   17d: within-canvas 2D-AABB depth-layer batching + ReorderGuard overlap invalidation
        //   17e: cross-canvas OverlayCompositeCache merging, mutation fallback, and retirement cleanup
        //   17f: parented overlay & camera Canvas::update_rect_transform fast-skip + mutation repair
        //   17g: UI.Mask (kHasPop) in-place transform update without cache rebuild or premature promotion
        //   17h: GpuCache packed-layout key (equal-stride & different-stride shader switch after promotion)
        //   17i: parent RectTransform resize & layout mutation breaks update_rect_transform fast-skip
        //   17j: TMP _VertexOffsetX/Y and non-canonical shader reorder barriers + symmetric in-place watch
        {
            auto make_ui_shader = [&](const char* name, bool with_vs_inputs, bool zwrite_on = false,
                                      bool with_stencil_prop = false, bool canonical_xform = true) -> Shader* {
                if (with_vs_inputs) {
                    dev.next_vs_inputs = {
                        {gfx::Semantic::Position, 0},
                        {gfx::Semantic::Color, 0},
                        {gfx::Semantic::TexCoord, 0},
                    };
                } else {
                    dev.next_vs_inputs.clear();
                }
                auto* sh = new Shader();
                sh->name = name;
                sh->data = std::make_unique<ShaderData>();
                sh->data->name = name;
                ProgramVariant vs;
                vs.materialized = true;
                vs.canonical_object_transform = canonical_xform;
                vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                ProgramVariant ps;
                ps.materialized = true;
                ps.program =
                    std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                TexBinding main_tb;
                main_tb.prop = property_id("_MainTex");
                main_tb.name = "_MainTex";
                main_tb.slot = 0;
                main_tb.sampler_slot = -1;
                main_tb.dim = 2;
                ps.textures.push_back(std::move(main_tb));
                ShaderPass pass;
                pass.type = 0;
                pass.state.zwrite = {zwrite_on ? 1.0f : 0.0f, -1};
                if (with_stencil_prop) {
                    pass.state.has_stencil = true;
                    pass.state.stencil_op.comp = {8.0f, -1};
                    pass.state.stencil_op.pass = {0.0f, property_id("_StencilOp")};
                }
                pass.vs.variants.push_back(std::move(vs));
                pass.ps.variants.push_back(std::move(ps));
                SubShader sub;
                sub.passes.push_back(std::move(pass));
                sh->data->subshaders.push_back(std::move(sub));
                return sh;
            };

            auto make_quad = [&](float x0, float y0, float x1, float y1, uint8_t alpha, bool extra_channels) -> Mesh* {
                auto* m = new Mesh();
                const Vector3 verts[4] = {{x0, y0, 0}, {x1, y0, 0}, {x1, y1, 0}, {x0, y1, 0}};
                const uint8_t cols[16] = {
                    255, 255, 255, alpha, 255, 255, 255, alpha,
                    255, 255, 255, alpha, 255, 255, 255, alpha,
                };
                const Vector2 uvs[4] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
                const uint32_t inds[6] = {0, 1, 2, 0, 2, 3};
                m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
                m->set_channel(3, gfx::AttribFormat::UNorm8, 4, cols, 4);
                m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uvs), 4);
                if (extra_channels) {
                    const Vector3 norms[4] = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
                    const Vector4 tangs[4] = {{1, 0, 0, -1}, {1, 0, 0, -1}, {1, 0, 0, -1}, {1, 0, 0, -1}};
                    m->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(norms), 4);
                    m->set_channel(2, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(tangs), 4);
                    m->set_channel(5, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uvs), 4);
                    m->set_channel(6, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uvs), 4);
                    m->set_channel(7, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uvs), 4);
                }
                m->set_submesh_count(1);
                m->set_indices(0, 0, inds, 6, false, 0);
                return m;
            };

            auto make_overlay_canvas = [&](int32_t order) {
                auto* go = new GameObject();
                auto* rt = new RectTransform();
                go->add_component(rt);
                rt->size_delta = {200, 200};
                auto* c = new Canvas();
                go->add_component(c);
                c->render_mode = 0;
                c->sorting_order = order;
                sync_canvas_enable_order(c);
                return std::tuple<GameObject*, RectTransform*, Canvas*>{go, rt, c};
            };

            auto add_ui_cr = [&](Transform* parent, Material* m, Texture* tex, Mesh* mesh, Vector2 pos) {
                auto* go = new GameObject();
                auto* rt = new RectTransform();
                go->add_component(rt);
                rt->anchored_position = pos;
                rt->set_parent(parent, false);
                auto* cr = new CanvasRenderer();
                go->add_component(cr);
                cr->ensure_data().materials.push_back(m);
                cr->ensure_data().texture = tex;
                cr->set_mesh(mesh);
                return std::tuple<GameObject*, RectTransform*, CanvasRenderer*>{go, rt, cr};
            };

            Shader* sh_pruned = make_ui_shader("TestUIPruned", true, false, false);
            Shader* sh_ui_def = make_ui_shader("UI/Default", true, false, true);
            Shader* sh_zwrite = make_ui_shader("TestUIZWrite", true, true, false);
            Material* mat_p1 = new Material();
            mat_p1->shader = sh_pruned;
            Material* mat_p2 = new Material();
            mat_p2->shader = sh_pruned;
            Material* mat_ui_def = new Material();
            mat_ui_def->shader = sh_ui_def;
            Material* mat_zwrite = new Material();
            mat_zwrite->shader = sh_zwrite;
            // Warm PassCache while dev.next_vs_inputs is set for sh_pruned.
            expect_eq(material_vs_channel_mask(mat_p1, nullptr, false), uint16_t((1u << 0) | (1u << 3) | (1u << 4)),
                      "17c: material_vs_channel_mask reports exact pos+color+uv0 bits");
            expect_eq(material_vs_channel_mask(mat_p2, nullptr, false), uint16_t((1u << 0) | (1u << 3) | (1u << 4)),
                      "17c: second material sharing shader resolves identical vs_channel_mask");
            dev.next_vs_inputs.clear();

            Texture2D* t1 = make_1x1_rgba_texture(10);
            Texture2D* t2 = make_1x1_rgba_texture(20);
            Mesh* q_alpha0 = make_quad(0, 0, 10, 10, 0, false);
            Mesh* q_vis = make_quad(0, 0, 10, 10, 255, false);
            Mesh* q_collapsed = make_quad(5, 5, 5, 5, 255, false);
            Mesh* q_8ch = make_quad(0, 0, 10, 10, 255, true);
            Mesh* q_8ch_alt = make_quad(0, 0, 12, 12, 255, true);

            // 17a: cullTransparentMesh culls all-vertex-alpha-0 only for UI/Default with _StencilOp==0,
            // never custom shaders, and re-evaluates when _StencilOp or shader mutates in place.
            {
                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [g_go, g_rt, cr] = add_ui_cr(c_rt, mat_ui_def, t1, q_alpha0, {0, 0});
                (void)g_rt;
                cr->set_cull_transparent_mesh(true);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 0, "17a: UI/Default all-vertex-alpha-0 mesh culled when cullTransparentMesh=true");

                // Mutating _StencilOp in place on the cached culled material invalidates CanvasDrawCache and draws.
                mat_ui_def->props.set_float(property_id("_StencilOp"), 2.0f);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17a: in-place _StencilOp!=0 mutation invalidates cull and draws");

                mat_ui_def->props.set_float(property_id("_StencilOp"), 0.0f);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 0, "17a: resetting _StencilOp=0 re-culls UI/Default zero-alpha mesh");

                // Mutating shader in place to a custom shader invalidates CanvasDrawCache and draws.
                mat_ui_def->shader = sh_pruned;
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17a: custom shader is NOT culled on zero vertex alpha");

                mat_ui_def->shader = sh_ui_def;
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 0, "17a: restoring UI/Default shader re-culls");

                cr->set_cull_transparent_mesh(false);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17a: all-vertex-alpha-0 mesh draws when cullTransparentMesh=false");

                cr->set_cull_transparent_mesh(true);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 0, "17a: toggling cullTransparentMesh back to true re-culls");

                cr->set_mesh(q_vis);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17a: updating mesh to visible alpha recovers draw");

                for (Object* o : std::vector<Object*>{cr, g_rt, g_go, canvas, c_rt, c_go}) retire_object(o);
                flush_graveyard();
            }

            // 17b: zero-area collapsed quad is culled when material does not write depth or stencil,
            // exempts Mask, depth-writing, and stencil-writing draws, and re-evaluates on in-place state change.
            {
                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [g_go, g_rt, cr] = add_ui_cr(c_rt, mat_ui_def, t1, q_collapsed, {0, 0});
                (void)g_rt;
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 0, "17b: zero-area collapsed quad mesh is culled");

                // In-place _StencilOp mutation to Replace (2) writes stencil -> invalidates cull and draws.
                mat_ui_def->props.set_float(property_id("_StencilOp"), 2.0f);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17b: collapsed mesh with stencil-writing material is NOT culled");
                mat_ui_def->props.set_float(property_id("_StencilOp"), 0.0f);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 0, "17b: clearing stencil write re-culls collapsed mesh");

                // Depth-writing material (ZWrite On) is NOT culled even when collapsed.
                cr->ensure_data().materials[0] = mat_zwrite;
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17b: collapsed mesh with depth-writing material is NOT culled");

                cr->ensure_data().materials[0] = mat_p1;
                cr->set_mesh(q_vis);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17b: expanding collapsed mesh recovers draw");

                // Mask push/pop with collapsed mesh is NOT culled in single-submesh path (preserves stencil).
                cr->set_has_pop_instruction(true);
                cr->ensure_data().pop_materials.push_back(mat_p2);
                cr->set_mesh(q_collapsed);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 2, "17b: UI.Mask push+pop is exempt from collapsed-mesh culling");

                for (Object* o : std::vector<Object*>{cr, g_rt, g_go, canvas, c_rt, c_go}) retire_object(o);
                flush_graveyard();
            }

            // 17c: VS-input channel pruning + UNorm8x4 color packing reduces 8-channel 120B uGUI mesh
            // to 3-attrib 24B stride (pos+unorm8x4 color+uv0) and preserves in-place SetMesh updates on cache replay.
            {
                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [g_go, g_rt, cr] = add_ui_cr(c_rt, mat_p1, t1, q_8ch, {0, 0});
                (void)g_rt;
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17c: 8-channel uGUI mesh draws");
                expect_eq(dev.last_attrib_count, 3, "17c: unused Normal/Tangent/UV1..3 pruned to 3 attribs");
                expect_eq(dev.last_stream0_stride, 24u, "17c: pruned vertex stride is 24 bytes (pos+unorm8 color+uv0)");

                // Replay + in-place SetMesh update keeps pruned 24B layout cleanly.
                draw_canvas_tree(canvas, true, ~0u);
                cr->set_mesh(q_8ch_alt);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 1, "17c: in-place SetMesh on pruned layout succeeds");
                expect_eq(dev.last_stream0_stride, 24u, "17c: in-place SetMesh preserves 24-byte vertex stride");

                for (Object* o : std::vector<Object*>{cr, g_rt, g_go, canvas, c_rt, c_go}) retire_object(o);
                flush_graveyard();
            }

            // 17d: within-canvas 2D-AABB non-overlapping batching + ReorderGuard overlap invalidation.
            {
                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [a_go, a_rt, a_cr] = add_ui_cr(c_rt, mat_p1, t1, q_vis, {0, 0});
                auto [b_go, b_rt, b_cr] = add_ui_cr(c_rt, mat_p2, t2, q_vis, {50, 0});
                auto [d_go, d_rt, d_cr] = add_ui_cr(c_rt, mat_p1, t1, q_vis, {100, 0});
                (void)a_rt; (void)b_rt;

                // Frame 1: build in DFS order (3 draws: A, B, D), then optimize_canvas_draws merges A+D!
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17d: initial build draws in DFS order");

                // Frame 2: replay uses optimized draw list -> 2 draws (A+D merged, B)!
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 2, "17d: non-overlapping A and D merge across B into 2 draws");

                // Moving D while staying disjoint from B keeps cache valid at 2 draws.
                d_rt->anchored_position = {120, 0};
                d_rt->mark_transform_changed();
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 2, "17d: disjoint move of reordered D stays valid at 2 draws");

                // Moving D to overlap B violates orig(D) > orig(B) vs emitted(A+D) < emitted(B):
                // ReorderGuard must invalidate and rebuild! On the following replay, A (disjoint from B)
                // legally sinks into D's layer so order flips to [B, A+D] (2 draws, D on top of B).
                d_rt->anchored_position = {52, 0};
                d_rt->mark_transform_changed();
                dev.draw_calls = 0;
                dev.drawn_ps_tex0.clear();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17d: moving D to overlap B triggers ReorderGuard rebuild to 3 draws");
                dev.draw_calls = 0;
                dev.drawn_ps_tex0.clear();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 2, "17d: disjoint A sinks to D's layer so [B, A+D] stays at 2 draws");
                expect_eq(dev.drawn_ps_tex0.size(), size_t(2), "17d: 2 texture binds recorded for [B, A+D]");
                expect(dev.drawn_ps_tex0[0] == t2->gpu() && dev.drawn_ps_tex0[1] == t1->gpu(),
                       "17d: B draws before A+D so overlapping D renders on top of B");

                // Moving A to also overlap B creates an A -> B -> D overlap chain: cannot merge (must stay 3 draws).
                a_rt->anchored_position = {45, 0};
                a_rt->mark_transform_changed();
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17d: moving A to overlap B rebuilds to 3 draws");
                dev.draw_calls = 0;
                dev.drawn_ps_tex0.clear();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17d: A->B->D overlap chain stays at 3 draws on replay");
                expect(dev.drawn_ps_tex0.size() == 3 && dev.drawn_ps_tex0[0] == t1->gpu() &&
                           dev.drawn_ps_tex0[1] == t2->gpu() && dev.drawn_ps_tex0[2] == t1->gpu(),
                       "17d: A->B->D overlap chain preserves exact [A, B, D] painter order");

                for (Object* o : std::vector<Object*>{a_cr, a_rt, a_go, b_cr, b_rt, b_go, d_cr, d_rt, d_go, canvas,
                                                      c_rt, c_go})
                    retire_object(o);
                flush_graveyard();
            }

            // 17e: cross-canvas OverlayCompositeCache merges disjoint draws across two overlay canvases,
            // falls back cleanly on mutation, re-composites with updated state, and cleans up on retire.
            {
                auto [c1_go, c1_rt, c1] = make_overlay_canvas(0);
                auto [c2_go, c2_rt, c2] = make_overlay_canvas(1);
                auto [a_go, a_rt, a_cr] = add_ui_cr(c1_rt, mat_p1, t1, q_vis, {0, 0});
                auto [b_go, b_rt, b_cr] = add_ui_cr(c2_rt, mat_p2, t2, q_vis, {50, 0});
                auto [d_go, d_rt, d_cr] = add_ui_cr(c2_rt, mat_p1, t1, q_vis, {100, 0});
                (void)a_rt; (void)b_rt;

                // Frame 1: builds individual canvas caches (1 + 2 = 3 draws).
                dev.draw_calls = 0;
                render_overlay_canvases();
                expect_eq(dev.draw_calls, 3, "17e: initial render_overlay_canvases builds individual caches (3 draws)");

                // Frame 2: both canvases valid & unmutated -> OverlayCompositeCache merges A+D -> 2 draws!
                dev.draw_calls = 0;
                render_overlay_canvases();
                expect_eq(dev.draw_calls, 2, "17e: steady overlay composite merges A+D across canvases into 2 draws");

                // Frame 3: still steady -> replays promoted composite with 0 buffer writes and 2 draws!
                const int w_before = dev.write_buffer_calls;
                dev.draw_calls = 0;
                render_overlay_canvases();
                expect_eq(dev.draw_calls, 2, "17e: promoted overlay composite replays in 2 draws");
                expect_eq(dev.write_buffer_calls, w_before, "17e: promoted overlay composite replays with 0 buffer writes");

                // Mutate D in place: falls back to individual replay (3 draws) and bumps build_serial.
                d_rt->anchored_position = {110, 0};
                d_rt->mark_transform_changed();
                dev.draw_calls = 0;
                render_overlay_canvases();
                expect_eq(dev.draw_calls, 3, "17e: in-place mutation bypasses composite cleanly");

                // Next calm frame rebuilds composite with updated serial and returns to 2 draws.
                dev.draw_calls = 0;
                render_overlay_canvases();
                expect_eq(dev.draw_calls, 2, "17e: calm frame after mutation rebuilds composite back to 2 draws");

                // Retiring a canvas cleans up composite safely; remaining canvas still draws cleanly.
                for (Object* o : std::vector<Object*>{b_cr, b_rt, b_go, d_cr, d_rt, d_go, c2, c2_rt, c2_go})
                    retire_object(o);
                flush_graveyard();
                dev.draw_calls = 0;
                render_overlay_canvases();
                expect_eq(dev.draw_calls, 1, "17e: retiring second overlay canvas cleans composite and draws canvas 1");

                for (Object* o : std::vector<Object*>{a_cr, a_rt, a_go, c1, c1_rt, c1_go}) retire_object(o);
                flush_graveyard();
            }

            // 17f: parented overlay & camera Canvas::update_rect_transform fast-skip + mutation repair.
            {
                player::state.screen_width = 960;
                player::state.screen_height = 544;

                // Parented overlay canvas
                auto* parent_go = new GameObject();
                auto* parent_t = new Transform();
                parent_go->add_component(parent_t);
                parent_t->local_position = {10, 20, 0};
                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                c_rt->set_parent(parent_t, false);
                canvas->update_rect_transform(false);
                const uint64_t ver1 = c_rt->transform_version;
                canvas->update_rect_transform(false);
                expect_eq(c_rt->transform_version, ver1, "17f: parented overlay canvas hits fast-skip on unchanged frame");

                // Parent transform mutation breaks parented overlay fast-skip and re-drives rt.
                parent_t->set_local_position({50.0f, 20.0f, 0.0f});
                canvas->update_rect_transform(false);
                expect(c_rt->transform_version != ver1, "17f: parent TRS mutation breaks parented overlay fast-skip");
                expect_near(c_rt->position().x, 480.0f, 1e-3f, "17f: parented overlay canvas re-centers world X after parent move");

                // Camera canvas ignores unrelated global transform changes but reacts to camera movement.
                auto* cam_go = new GameObject();
                auto* cam_t = new Transform();
                cam_go->add_component(cam_t);
                cam_t->local_position = {0, 0, -10};
                auto* cam = new Camera();
                cam_go->add_component(cam);
                cam->orthographic = true;
                cam->orthographic_size = 5.0f;
                auto [cc_go, cc_rt, cam_canvas] = make_overlay_canvas(0);
                cam_canvas->render_mode = 1;
                cam_canvas->world_camera = cam;
                cam_canvas->plane_distance = 10.0f;
                cam_canvas->update_rect_transform(false);
                const uint64_t cver1 = cc_rt->transform_version;

                // Unrelated scene transform bump
                auto* other_go = new GameObject();
                auto* other_t = new Transform();
                other_go->add_component(other_t);
                other_t->local_position = {99, 0, 0};
                other_t->mark_transform_changed();
                cam_canvas->update_rect_transform(false);
                expect_eq(cc_rt->transform_version, cver1,
                          "17f: camera canvas hits fast-skip despite unrelated global transform change");

                cam_t->set_local_position({7.0f, 0.0f, -10.0f});
                cam_canvas->update_rect_transform(false);
                expect(cc_rt->transform_version != cver1, "17f: camera move breaks camera canvas fast-skip");
                expect_near(cc_rt->position().x, 7.0f, 1e-3f, "17f: camera canvas follows moved camera");

                for (Object* o : std::vector<Object*>{other_t, other_go, cam_canvas, cc_rt, cc_go, cam, cam_t, cam_go,
                                                      canvas, c_rt, c_go, parent_t, parent_go})
                    retire_object(o);
                flush_graveyard();
            }

            // 17g: UI.Mask (kHasPop) in-place transform update keeps cache valid without rebuild or cooldown.
            {
                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [m_go, m_rt, m_cr] = add_ui_cr(c_rt, mat_p1, t1, q_vis, {10, 10});
                m_cr->set_has_pop_instruction(true);
                m_cr->ensure_data().pop_materials.push_back(mat_p2);
                auto [ch_go, ch_rt, ch_cr] = add_ui_cr(m_rt, mat_p2, t2, q_vis, {0, 0});
                (void)ch_rt;
                // Static sibling outside the mask must keep its promoted VB span while mask animates.
                auto [s_go, s_rt, s_cr] = add_ui_cr(c_rt, mat_p1, t1, q_vis, {80, 0});
                (void)s_rt;

                const size_t base_vspans = geometry::stats(gfx::BufferKind::Vertex).spans;
                draw_canvas_tree(canvas, true, ~0u);
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 3,
                          "17g: mask + child + static sibling promote 3 VB spans (mask push/pop share 1 GpuCache)");

                for (int f = 0; f < 5; ++f) {
                    m_rt->anchored_position.x += 3.0f;
                    m_rt->mark_transform_changed();
                    dev.draw_calls = 0;
                    draw_canvas_tree(canvas, true, ~0u);
                    expect_eq(dev.draw_calls, 4, "17g: moving UI.Mask draws push + child + pop + sibling");
                    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 1,
                              "17g: moving UI.Mask keeps static sibling promoted (no cache rebuild/cooldown)");
                }
                // Next calm frame re-promotes mask + child cleanly.
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, base_vspans + 3,
                          "17g: stopped UI.Mask re-promotes mask + child VB spans");

                for (Object* o : std::vector<Object*>{s_cr, s_rt, s_go, ch_cr, ch_rt, ch_go, m_cr, m_rt, m_go, canvas,
                                                      c_rt, c_go})
                    retire_object(o);
                flush_graveyard();
            }

            // 17h: GpuCache packed-layout key: switching shader/material after promotion (both equal-stride
            // different channels and different-stride) releases & repacks VB instead of reusing stale bytes
            // or latching single_gpu_synced against a mismatched promoted buffer.
            {
                auto make_custom_inputs_shader = [&](const char* name, std::vector<gfx::ProgramInput> inputs) -> Shader* {
                    dev.next_vs_inputs = std::move(inputs);
                    auto* sh = new Shader();
                    sh->name = name;
                    sh->data = std::make_unique<ShaderData>();
                    sh->data->name = name;
                    ProgramVariant vs;
                    vs.materialized = true;
                    vs.canonical_object_transform = true;
                    vs.program =
                        std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
                    dev.next_vs_inputs.clear();
                    ProgramVariant ps;
                    ps.materialized = true;
                    ps.program =
                        std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
                    TexBinding main_tb;
                    main_tb.prop = property_id("_MainTex");
                    main_tb.name = "_MainTex";
                    main_tb.slot = 0;
                    main_tb.sampler_slot = -1;
                    main_tb.dim = 2;
                    ps.textures.push_back(std::move(main_tb));
                    ShaderPass pass;
                    pass.type = 0;
                    pass.state.zwrite = {0.0f, -1};
                    pass.vs.variants.push_back(std::move(vs));
                    pass.ps.variants.push_back(std::move(ps));
                    SubShader sub;
                    sub.passes.push_back(std::move(pass));
                    sh->data->subshaders.push_back(std::move(sub));
                    return sh;
                };

                Shader* sh_uv0 = make_custom_inputs_shader("TestUI_UV0", {
                    {gfx::Semantic::Position, 0}, {gfx::Semantic::Color, 0}, {gfx::Semantic::TexCoord, 0},
                });
                Shader* sh_uv1 = make_custom_inputs_shader("TestUI_UV1", {
                    {gfx::Semantic::Position, 0}, {gfx::Semantic::Color, 0}, {gfx::Semantic::TexCoord, 1},
                });
                Shader* sh_norm_uv0 = make_custom_inputs_shader("TestUI_NormUV0", {
                    {gfx::Semantic::Position, 0}, {gfx::Semantic::Normal, 0}, {gfx::Semantic::Color, 0},
                    {gfx::Semantic::TexCoord, 0},
                });

                Material* mat_sw = new Material();
                mat_sw->shader = sh_uv0;

                // Distinct channel payloads: UV0=(0.1,0.2), UV1=(0.7,0.8), Normal=(0.25,0.5,-0.75).
                Mesh* q_dist = new Mesh();
                const Vector3 verts[4] = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
                const Vector3 norms[4] = {{0.25f, 0.5f, -0.75f}, {0.25f, 0.5f, -0.75f},
                                          {0.25f, 0.5f, -0.75f}, {0.25f, 0.5f, -0.75f}};
                const uint8_t cols[16] = {255, 255, 255, 255, 255, 255, 255, 255,
                                          255, 255, 255, 255, 255, 255, 255, 255};
                const Vector2 uv0s[4] = {{0.1f, 0.2f}, {0.1f, 0.2f}, {0.1f, 0.2f}, {0.1f, 0.2f}};
                const Vector2 uv1s[4] = {{0.7f, 0.8f}, {0.7f, 0.8f}, {0.7f, 0.8f}, {0.7f, 0.8f}};
                const uint32_t inds[6] = {0, 1, 2, 0, 2, 3};
                q_dist->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4);
                q_dist->set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(norms), 4);
                q_dist->set_channel(3, gfx::AttribFormat::UNorm8, 4, cols, 4);
                q_dist->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv0s), 4);
                q_dist->set_channel(5, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv1s), 4);
                q_dist->set_submesh_count(1);
                q_dist->set_indices(0, 0, inds, 6, false, 0);

                auto read_last_vb_float = [&](uint32_t byte_off) -> float {
                    if (!dev.last_stream0_buf) return -999.0f;
                    const auto* cb = static_cast<const CountingBuffer*>(dev.last_stream0_buf);
                    const size_t at = size_t(dev.last_stream0_offset) + byte_off;
                    if (at + 4 > cb->data.size()) return -999.0f;
                    float v = 0.0f;
                    std::memcpy(&v, cb->data.data() + at, 4);
                    return v;
                };

                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [g_go, g_rt, cr] = add_ui_cr(c_rt, mat_sw, t1, q_dist, {0, 0});
                (void)g_rt;

                // Frames 1-2: build & promote 24B UV0 layout (pos 12B + UNorm8x4 color 4B + uv0 8B).
                draw_canvas_tree(canvas, true, ~0u);
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.last_stream0_stride, 24u, "17h: initial promoted layout is 24B (pos+unorm8 color+uv0)");
                expect_near(read_last_vb_float(16), 0.1f, 1e-4f, "17h: promoted UV0 buffer has u=0.1");
                expect(cr->data()->gpu_cache && cr->data()->gpu_cache->vb.valid(), "17h: UV0 VB is promoted");

                // Equal-stride switch (24B UV0 -> 24B UV1): must release old VB and pack UV1 (0.7, 0.8).
                mat_sw->shader = sh_uv1;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.last_stream0_stride, 24u, "17h: equal-stride UV1 switch keeps 24B stride");
                expect_near(read_last_vb_float(16), 0.7f, 1e-4f, "17h: equal-stride UV1 switch repacks u=0.7");
                expect_near(read_last_vb_float(20), 0.8f, 1e-4f, "17h: equal-stride UV1 switch repacks v=0.8");
                // Replay promotes UV1 VB; subsequent replay uses promoted UV1 VB with 0 writes.
                draw_canvas_tree(canvas, true, ~0u);
                expect(cr->data()->gpu_cache && cr->data()->gpu_cache->vb.valid(), "17h: UV1 VB re-promoted");
                const int w_uv1 = dev.write_buffer_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.write_buffer_calls, w_uv1, "17h: re-promoted UV1 replays with 0 buffer writes");
                expect_near(read_last_vb_float(16), 0.7f, 1e-4f, "17h: re-promoted UV1 still draws u=0.7");

                // Different-stride switch (24B UV1 -> 36B Normal+UV0): must release 24B VB, never latch
                // single_gpu_synced against stale 24B buffer, and re-promote at 36B.
                mat_sw->shader = sh_norm_uv0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.last_stream0_stride, 36u, "17h: different-stride switch uses 36B stride");
                expect_near(read_last_vb_float(16), 0.25f, 1e-4f, "17h: 36B switch packs normal.x=0.25");
                expect_near(read_last_vb_float(28), 0.1f, 1e-4f, "17h: 36B switch packs uv0.u=0.1");
                expect(cr->data()->gpu_cache && !cr->data()->gpu_cache->vb.valid(),
                       "17h: stale 24B promoted VB released on different-stride switch");

                draw_canvas_tree(canvas, true, ~0u);
                expect(cr->data()->gpu_cache && cr->data()->gpu_cache->vb.valid(), "17h: 36B VB promoted on replay 1");
                expect_eq(cr->data()->gpu_cache->vb_stride, 36u, "17h: promoted GpuCache records 36B stride");
                const int w_36 = dev.write_buffer_calls;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.write_buffer_calls, w_36, "17h: promoted 36B VB replays with 0 buffer writes");
                expect_near(read_last_vb_float(16), 0.25f, 1e-4f, "17h: promoted 36B replay draws normal.x=0.25");
                expect_near(read_last_vb_float(28), 0.1f, 1e-4f, "17h: promoted 36B replay draws uv0.u=0.1");

                for (Object* o : std::vector<Object*>{cr, g_rt, g_go, canvas, c_rt, c_go, q_dist, mat_sw, sh_uv0,
                                                      sh_uv1, sh_norm_uv0})
                    retire_object(o);
                flush_graveyard();
            }

            // 17i: parent RectTransform resize and layout mutations break update_rect_transform fast-skip
            // for both overlay canvases and camera canvases.
            {
                player::state.screen_width = 960;
                player::state.screen_height = 544;

                // Root overlay canvas parented under a RectTransform: resizing parent shifts canvas world
                // position via anchor_pivot_in_parent(); update_rect_transform must detect it and re-center.
                auto* parent_go = new GameObject();
                auto* parent_rt = new RectTransform();
                parent_go->add_component(parent_rt);
                parent_rt->size_delta = {100.0f, 100.0f};
                parent_rt->pivot = {0.5f, 0.5f};

                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                c_rt->set_parent(parent_rt, false);
                canvas->update_rect_transform(false);
                expect_near(c_rt->position().x, 480.0f, 1e-3f, "17i: overlay canvas initially centered at x=480");
                const uint64_t ver1 = c_rt->transform_version;
                canvas->update_rect_transform(false);
                expect_eq(c_rt->transform_version, ver1, "17i: unchanged RectTransform parent hits fast-skip");

                // Resize parent RectTransform via the RectTransform mutation contract.
                parent_rt->size_delta = {300.0f, 200.0f};
                parent_rt->mark_transform_changed();
                expect_near(c_rt->position().x, 380.0f, 1e-3f,
                            "17i: parent RectTransform resize shifts child world X before re-drive");
                canvas->update_rect_transform(false);
                expect(c_rt->transform_version != ver1, "17i: parent RectTransform resize breaks overlay fast-skip");
                expect_near(c_rt->position().x, 480.0f, 1e-3f,
                            "17i: overlay canvas re-centers world X=480 after parent resize");
                expect_near(c_rt->position().y, 272.0f, 1e-3f,
                            "17i: overlay canvas re-centers world Y=272 after parent resize");

                // Anchored position mutation on the canvas itself also breaks fast-skip.
                c_rt->anchored_position.x += 25.0f;
                c_rt->mark_transform_changed();
                const uint64_t ver2_mut = c_rt->transform_version;
                canvas->update_rect_transform(false);
                expect(c_rt->transform_version != ver2_mut, "17i: canvas anchored_position mutation breaks fast-skip");
                expect_near(c_rt->position().x, 480.0f, 1e-3f,
                            "17i: overlay canvas restores world X=480 after anchored_position mutation");

                // Camera canvas parented under a RectTransform: resizing parent must also break fast-skip.
                auto* cam_go = new GameObject();
                auto* cam_t = new Transform();
                cam_go->add_component(cam_t);
                cam_t->local_position = {0, 0, -10};
                auto* cam = new Camera();
                cam_go->add_component(cam);
                cam->orthographic = true;
                cam->orthographic_size = 5.0f;

                auto [cc_go, cc_rt, cam_canvas] = make_overlay_canvas(0);
                cam_canvas->render_mode = 1;
                cam_canvas->world_camera = cam;
                cam_canvas->plane_distance = 10.0f;
                cc_rt->set_parent(parent_rt, false);
                cam_canvas->update_rect_transform(false);
                expect_near(cc_rt->position().x, 0.0f, 1e-3f, "17i: camera canvas initially centered at x=0");
                const uint64_t cver1 = cc_rt->transform_version;
                cam_canvas->update_rect_transform(false);
                expect_eq(cc_rt->transform_version, cver1, "17i: unchanged camera canvas hits fast-skip");

                parent_rt->size_delta = {500.0f, 200.0f};
                parent_rt->mark_transform_changed();
                cam_canvas->update_rect_transform(false);
                expect(cc_rt->transform_version != cver1, "17i: parent RectTransform resize breaks camera fast-skip");
                expect_near(cc_rt->position().x, 0.0f, 1e-3f,
                            "17i: camera canvas re-centers world X=0 after parent resize");

                for (Object* o : std::vector<Object*>{cam_canvas, cc_rt, cc_go, cam, cam_t, cam_go, canvas, c_rt, c_go,
                                                      parent_rt, parent_go})
                    retire_object(o);
                flush_graveyard();
            }

            // 17j: shader-displaced UI reorder barriers: TMP _VertexOffsetX/Y non-zero acts as a barrier
            // (watched symmetrically for 0 <-> non-0 mutations), and non-canonical custom shaders are barriers.
            {
                Shader* sh_tmp = make_ui_shader("TextMeshPro/Mobile/Distance Field", true, false, false, false);
                Shader* sh_custom_wave = make_ui_shader("Custom/WaveDisplaceUI", true, false, false, false);
                Material* mat_tmp = new Material();
                mat_tmp->shader = sh_tmp;
                Material* mat_wave = new Material();
                mat_wave->shader = sh_custom_wave;

                auto [c_go, c_rt, canvas] = make_overlay_canvas(0);
                auto [a_go, a_rt, a_cr] = add_ui_cr(c_rt, mat_p1, t1, q_vis, {0, 0});
                auto [b_go, b_rt, b_cr] = add_ui_cr(c_rt, mat_tmp, t2, q_vis, {50, 0});
                auto [d_go, d_rt, d_cr] = add_ui_cr(c_rt, mat_p1, t1, q_vis, {100, 0});
                (void)a_rt; (void)b_rt; (void)d_rt;

                // With _VertexOffsetX/Y == 0, TMP text is safe to reorder across -> A+D merge to 2 draws.
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17j: initial TMP build draws in DFS order");
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 2, "17j: zero-offset TMP allows disjoint A+D batching (2 draws)");

                // Mutating _VertexOffsetX to 50 shifts B over D: must invalidate cache and make B a barrier!
                mat_tmp->props.set_float(property_id("_VertexOffsetX"), 50.0f);
                dev.draw_calls = 0;
                dev.drawn_ps_tex0.clear();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17j: non-zero TMP _VertexOffsetX invalidates cache and rebuilds (3 draws)");
                dev.draw_calls = 0;
                dev.drawn_ps_tex0.clear();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17j: non-zero TMP _VertexOffsetX stays a reorder barrier on replay (3 draws)");
                expect(dev.drawn_ps_tex0.size() == 3 && dev.drawn_ps_tex0[0] == t1->gpu() &&
                           dev.drawn_ps_tex0[1] == t2->gpu() && dev.drawn_ps_tex0[2] == t1->gpu(),
                       "17j: non-zero TMP _VertexOffsetX preserves exact [A, B, D] painter order");

                // Resetting _VertexOffsetX back to 0 re-enables batching back to 2 draws.
                mat_tmp->props.set_float(property_id("_VertexOffsetX"), 0.0f);
                draw_canvas_tree(canvas, true, ~0u);
                dev.draw_calls = 0;
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 2, "17j: resetting TMP _VertexOffsetX=0 restores A+D batching (2 draws)");

                // Non-canonical custom shader on B is always a reorder barrier (stays 3 draws in [A, B, D] order).
                b_cr->ensure_data().materials[0] = mat_wave;
                draw_canvas_tree(canvas, true, ~0u);
                dev.draw_calls = 0;
                dev.drawn_ps_tex0.clear();
                draw_canvas_tree(canvas, true, ~0u);
                expect_eq(dev.draw_calls, 3, "17j: non-canonical custom shader acts as reorder barrier (3 draws)");
                expect(dev.drawn_ps_tex0.size() == 3 && dev.drawn_ps_tex0[0] == t1->gpu() &&
                           dev.drawn_ps_tex0[1] == t2->gpu() && dev.drawn_ps_tex0[2] == t1->gpu(),
                       "17j: non-canonical custom shader preserves exact [A, B, D] painter order");

                for (Object* o : std::vector<Object*>{a_cr, a_rt, a_go, b_cr, b_rt, b_go, d_cr, d_rt, d_go, canvas,
                                                      c_rt, c_go, mat_tmp, mat_wave, sh_tmp, sh_custom_wave})
                    retire_object(o);
                flush_graveyard();
            }

            for (Object* o : std::vector<Object*>{q_alpha0, q_vis, q_collapsed, q_8ch, q_8ch_alt, t1, t2, mat_p1,
                                                  mat_p2, mat_ui_def, mat_zwrite, sh_pruned, sh_ui_def, sh_zwrite})
                retire_object(o);
            flush_graveyard();
        }

        set_device_for_test(nullptr);
    }

    // Mesh::positions_collapsed: all vertices at one point (an emptied TextMeshPro mesh) draw nothing; one apart, or
    // a mesh with no vertices, doesn't count; the answer follows the mesh's revision.
    {
        auto* m = new Mesh();
        expect(!m->positions_collapsed(), "positions_collapsed: no vertices");
        const Vector3 same[4] = {{2, 3, 0}, {2, 3, 0}, {2, 3, 0}, {2, 3, 0}};
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(same), 4);
        expect(m->positions_collapsed(), "positions_collapsed: four vertices at one point");
        const Vector3 apart[4] = {{2, 3, 0}, {2, 3, 0}, {2, 3, 1}, {2, 3, 0}};
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(apart), 4);
        expect(!m->positions_collapsed(), "positions_collapsed: one vertex apart (new revision)");
        retire_object(m);
        flush_graveyard();
    }

    // Undrawable-shader early-out: when a material's active pass has no compiled program for the active device
    // (e.g. a GrabPass / distortion shader with no Cg program on Vita), SpriteRenderer, ParticleSystemRenderer,
    // SpriteShapeRenderer, LineRenderer, TrailRenderer, and submit_transient_draw must bail out BEFORE CPU
    // geometry generation and transient VB/IB ring buffer writes (zero write_buffer_calls and zero draw_calls),
    // and must immediately resume drawing when the shader or keywords switch to a drawable variant or when a
    // GrabPass device supports grabs.
    {
        CountingDevice dev;
        dev.supports_grabs = false;
        set_device_for_test(&dev);

        auto make_shader = [&](const char* name, bool has_prog, bool with_grab_pass,
                               bool kw_has_prog = false) -> Shader* {
            auto* sh = new Shader();
            auto sd = std::make_shared<ShaderData>();
            sd->name = name;
            sd->ok = true;
            sd->keyword_names = {"DRAWABLE_KW"};
            sd->keyword_flags = {1};  // local keyword
            SubShader sub;
            if (with_grab_pass) {
                ShaderPass gp;
                gp.type = 2;  // GrabPass
                gp.grab_name = "_GrabTexture";
                sub.passes.push_back(std::move(gp));
            }
            ShaderPass pass;
            pass.type = 0;
            ProgramVariant vs_base, ps_base;
            vs_base.key.shader = name;
            ps_base.key.shader = name;
            if (has_prog) {
                vs_base.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
                ps_base.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
            }
            pass.vs.variants.push_back(std::move(vs_base));
            pass.ps.variants.push_back(std::move(ps_base));
            if (kw_has_prog) {
                ProgramVariant vs_kw, ps_kw;
                vs_kw.key.shader = name;
                ps_kw.key.shader = name;
                vs_kw.keywords = {0};
                ps_kw.keywords = {0};
                vs_kw.key.keywords = {"DRAWABLE_KW"};
                ps_kw.key.keywords = {"DRAWABLE_KW"};
                vs_kw.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
                ps_kw.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
                pass.vs.variants.push_back(std::move(vs_kw));
                pass.ps.variants.push_back(std::move(ps_kw));
            }
            sub.passes.push_back(std::move(pass));
            sd->subshaders.push_back(std::move(sub));
            sh->data = std::move(sd);
            return sh;
        };

        auto* sh_undrawable = make_shader("Test/NoCgDistort", false, true, true);
        auto* sh_drawable = make_shader("Test/DrawableSprite", true, false, false);
        auto* mat = new Material();
        mat->shader = sh_undrawable;
        auto* tex = make_1x1_rgba_texture(200);
        auto* sp = make_quad_sprite(tex);

        auto* cam_go = new GameObject();
        auto* cam_t = new Transform();
        cam_go->add_component(cam_t);
        cam_t->local_position = {0, 0, -10};
        auto* cam = new Camera();
        cam_go->add_component(cam);
        cam->orthographic = true;
        cam->orthographic_size = 5.0f;
        cam->culling_mask = ~0u;

        // 1. SpriteRenderer (flipped + tinted -> would normally write transient VB & IB): zero writes when undrawable.
        auto* sr_go = new GameObject();
        auto* sr_t = new Transform();
        sr_go->add_component(sr_t);
        auto* sr = make_sprite_renderer(sr_go, sp, mat);
        sr->flip_x = true;
        sr->color = {1.0f, 0.5f, 0.25f, 1.0f};

        // 2. ParticleSystemRenderer (with 4 live particles): zero writes when undrawable.
        auto* ps_go = new GameObject();
        auto* ps_t = new Transform();
        ps_go->add_component(ps_t);
        auto* ps = new particles::ParticleSystem();
        ps_go->add_component(ps);
        particles::emit(ps, 4);
        auto* pr = new particles::ParticleSystemRenderer();
        ps_go->add_component(pr);
        pr->set_shared_material(0, mat);
        pr->enabled = true;

        // 2b. SpriteShapeRenderer: zero writes and zero geometry_pool allocations when undrawable.
        auto* ss_go = new GameObject();
        auto* ss_t = new Transform();
        ss_go->add_component(ss_t);
        auto* ss = new SpriteShapeRenderer();
        ss_go->add_component(ss);
        ss->set_shared_material(0, mat);
        ss->fill_texture = tex;
        ss->set_mesh_data_count(4, 6, 0);
        ss->positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
        ss->uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        ss->indices = {0, 1, 2, 0, 2, 3};
        ss->segments.push_back({0, 6, 4, 0});
        ss->prepared = true;
        ss->enabled = true;

        // 3. LineRenderer & TrailRenderer: zero writes when undrawable (and TrailRenderer still updates points).
        auto* lr_go = new GameObject();
        auto* lr_t = new Transform();
        lr_go->add_component(lr_t);
        auto* lr = new LineRenderer();
        lr_go->add_component(lr);
        lr->set_shared_material(0, mat);
        lr->positions = {{0, 0, 0}, {2, 0, 0}};
        lr->enabled = true;

        auto* tr_go = new GameObject();
        auto* tr_t = new Transform();
        tr_go->add_component(tr_t);
        auto* tr = new TrailRenderer();
        tr_go->add_component(tr);
        tr->set_shared_material(0, mat);
        tr->time = 5.0f;
        tr->emitting = true;
        tr->enabled = true;
        tr->points.push_back({{-1, 0, 0}, 0.0f});
        tr->points.push_back({{1, 0, 0}, 0.0f});
        tr->updated_frame = -1;

        // Pre-warm texture upload before measuring buffer writes.
        (void)tex->gpu();
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        dev.create_buffer_calls = 0;

        expect(!material_has_drawable_pass(mat, true),
               "undrawable: GrabPass + no-program pass is undrawable when !dev.grabs()");
        render_camera_scene_components(cam, 1);
        particles::draw_renderer(pr);
        particles::ParticleBatchKey forced_key;
        forced_key.mat = mat;
        forced_key.ok = true;
        const particles::ParticleSystemRenderer* batch_arr[2] = {pr, pr};
        particles::draw_renderer_batch(batch_arr, 2, &forced_key);

        // Direct submit_transient_draw with undrawable material also skips transient ring writes.
        const Vector3 tri_pos[3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        const uint16_t tri_idx[3] = {0, 1, 2};
        TransientStream tstream;
        tstream.attrib = {gfx::Semantic::Position, 0, gfx::AttribFormat::Float32, 3, 0, 0};
        tstream.data = tri_pos;
        tstream.stride = sizeof(Vector3);
        tstream.vertex_count = 3;
        TransientDraw tdraw;
        tdraw.material = mat;
        tdraw.streams = &tstream;
        tdraw.stream_count = 1;
        tdraw.indices = tri_idx;
        tdraw.index_count = 3;
        tdraw.camera_pass_only = true;
        expect(!submit_transient_draw(tdraw), "undrawable: submit_transient_draw returns false");

        expect_eq(dev.draw_calls, 0, "undrawable: zero GPU draw calls emitted");
        expect_eq(dev.write_buffer_calls, 0,
                  "undrawable: zero transient ring write_buffer calls for sprite/particle/line/trail/transient");
        expect_eq(dev.create_buffer_calls, 0,
                  "undrawable: zero GPU buffer allocations for skipped sprite/particle/line/trail draws");
        expect_eq(tr->updated_frame, player::state.frame_count,
                  "undrawable: TrailRenderer::update() still runs when shader is undrawable");

        // Enabling a keyword that resolves a compiled variant invalidates PassCache and resumes drawing!
        mat->keywords.push_back("DRAWABLE_KW");
        mat->touch_keywords();
        expect(material_has_drawable_pass(mat, true),
               "undrawable: enabling drawable keyword invalidates cache and becomes drawable");
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 2);
        expect_eq(dev.draw_calls, 5,
                  "undrawable: sprite, particle, shape, line, and trail all draw after keyword switches to drawable variant");
        expect(dev.write_buffer_calls > 0, "undrawable: transient uploads resume once shader is drawable");

        // Disabling keyword returns to zero writes, then swapping mat->shader to drawable shader resumes drawing.
        mat->keywords.clear();
        mat->touch_keywords();
        expect(!material_has_drawable_pass(mat, true), "undrawable: clearing keyword returns to undrawable");
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 3);
        expect_eq(dev.draw_calls, 0, "undrawable: zero draws after clearing drawable keyword");
        expect_eq(dev.write_buffer_calls, 0, "undrawable: zero transient writes after clearing drawable keyword");

        mat->shader = sh_drawable;
        expect(material_has_drawable_pass(mat, true), "undrawable: swapping to drawable shader invalidates cache");
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 4);
        expect_eq(dev.draw_calls, 5, "undrawable: all 5 renderers draw after swapping to drawable shader");

        // GrabPass preservation: when device supports grabs, a GrabPass shader stays drawable (never falsely skipped).
        CountingDevice grab_dev;
        grab_dev.supports_grabs = true;
        set_device_for_test(&grab_dev);
        mat->shader = sh_undrawable;
        expect(material_has_drawable_pass(mat, true),
               "undrawable: GrabPass shader remains drawable when device supports grabs()");

        // ForwardAdd preservation: a shader whose ForwardBase pass has NO fragment stage/variants (ps.variants
        // empty) but whose ForwardAdd pass IS compiled must remain drawable and emit the ForwardAdd draw when a
        // point light is active (and return false once ForwardAdd also lacks compiled programs).
        {
            set_device_for_test(&dev);
            auto* sh_add_only = new Shader();
            auto sd_add = std::make_shared<ShaderData>();
            sd_add->name = "Test/ForwardAddOnly";
            sd_add->ok = true;
            sd_add->keyword_names = {"POINT"};
            sd_add->keyword_flags = {0};
            SubShader sub_add;
            ShaderPass p_base;
            p_base.type = 0;
            p_base.tags["LightMode"] = "ForwardBase";
            ProgramVariant base_vs;
            base_vs.key.shader = sd_add->name;
            base_vs.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
            p_base.vs.variants.push_back(std::move(base_vs));
            // Deliberately leave p_base.ps.variants empty so ForwardBase cannot bind!
            sub_add.passes.push_back(std::move(p_base));

            ShaderPass p_add;
            p_add.type = 0;
            p_add.tags["LightMode"] = "ForwardAdd";
            ProgramVariant add_vs, add_ps;
            add_vs.key.shader = sd_add->name;
            add_ps.key.shader = sd_add->name;
            add_vs.keywords = {0};
            add_ps.keywords = {0};
            add_vs.key.keywords = {"POINT"};
            add_ps.key.keywords = {"POINT"};
            add_vs.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
            add_ps.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
            p_add.vs.variants.push_back(std::move(add_vs));
            p_add.ps.variants.push_back(std::move(add_ps));
            sub_add.passes.push_back(std::move(p_add));
            sd_add->subshaders.push_back(std::move(sub_add));
            sh_add_only->data = std::move(sd_add);

            auto* mat_add = new Material();
            mat_add->shader = sh_add_only;
            expect(material_has_drawable_pass(mat_add, true),
                   "undrawable: ForwardBase with missing PS variants + compiled ForwardAdd stays drawable");

            auto* l_go = new GameObject();
            auto* l_tr = new Transform();
            l_tr->local_position = {0, 0, -2};
            l_go->add_component(l_tr);
            auto* pt = new Light();
            pt->type = Light::Point;
            pt->range = 10.0f;
            pt->intensity = 2.0f;
            l_go->add_component(pt);

            auto* add_sr_go = new GameObject();
            add_sr_go->layer = 4;
            auto* add_sr_t = new Transform();
            add_sr_go->add_component(add_sr_t);
            auto* add_sr = make_sprite_renderer(add_sr_go, sp, mat_add);
            cam->culling_mask = 1u << 4;
            set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());
            note_light_changed();
            begin_camera_lighting();
            dev.draw_calls = 0;
            render_camera_scene_components(cam, 5);
            expect_eq(dev.draw_calls, 1,
                      "undrawable: sprite with missing ForwardBase PS + compiled ForwardAdd emits ForwardAdd draw");

            // When ForwardAdd also has no compiled program, material becomes undrawable (0 draws, 0 writes).
            auto* sh_no_lit = new Shader();
            auto sd_no_lit = std::make_shared<ShaderData>();
            sd_no_lit->name = "Test/ForwardNone";
            sd_no_lit->ok = true;
            SubShader sub_none;
            ShaderPass pb2, pa2;
            pb2.type = 0;
            pb2.tags["LightMode"] = "ForwardBase";
            pa2.type = 0;
            pa2.tags["LightMode"] = "ForwardAdd";
            ProgramVariant empty_vs, empty_ps;
            empty_vs.key.shader = sd_no_lit->name;
            empty_ps.key.shader = sd_no_lit->name;
            pa2.vs.variants.push_back(std::move(empty_vs));
            pa2.ps.variants.push_back(std::move(empty_ps));
            sub_none.passes.push_back(std::move(pb2));
            sub_none.passes.push_back(std::move(pa2));
            sd_no_lit->subshaders.push_back(std::move(sub_none));
            sh_no_lit->data = std::move(sd_no_lit);
            mat_add->shader = sh_no_lit;
            expect(!material_has_drawable_pass(mat_add, true),
                   "undrawable: ForwardBase + ForwardAdd with no compiled programs is undrawable");
            dev.draw_calls = 0;
            dev.write_buffer_calls = 0;
            render_camera_scene_components(cam, 6);
            expect_eq(dev.draw_calls, 0, "undrawable: uncompiled ForwardBase+ForwardAdd emits 0 draws");
            expect_eq(dev.write_buffer_calls, 0, "undrawable: uncompiled ForwardBase+ForwardAdd does 0 buffer writes");

            cam->culling_mask = ~0u;
            for (Object* o : std::vector<Object*>{add_sr, add_sr_t, add_sr_go, pt, l_tr, l_go, mat_add, sh_no_lit,
                                                  sh_add_only})
                retire_object(o);
            flush_graveyard();
            note_light_changed();
        }

        set_device_for_test(nullptr);
        for (Object* o : std::vector<Object*>{tr, tr_t, tr_go, lr, lr_t, lr_go, ss, ss_t, ss_go, pr, ps, ps_t, ps_go,
                                              sr, sr_t, sr_go, cam, cam_t, cam_go, sp, tex, mat, sh_drawable,
                                              sh_undrawable})
            retire_object(o);
        flush_graveyard();
    }

    // Single flipped draw_mode == 0 sprite static GPU VB/IB reuse (negated world columns + front_ccw).
    {
        CountingDevice dev;
        set_device_for_test(&dev);

        auto make_shader = [&](bool canonical) {
            auto* sh = new Shader();
            auto sd = std::make_shared<ShaderData>();
            sd->name = canonical ? "Test/SpriteCanonFlip" : "Test/SpriteCustomFlip";
            sd->ok = true;
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            pass.state.cull.value = 2.0f;  // Cull Back
            ProgramVariant vs, ps;
            vs.key.shader = sd->name;
            ps.key.shader = sd->name;
            vs.canonical_object_transform = canonical;
            vs.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
            ps.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
            CBLayout vcb;
            vcb.slot = 0;
            vcb.size = 64;
            CBParam o2w;
            o2w.prop = property_id("unity_ObjectToWorld");
            o2w.name = "unity_ObjectToWorld";
            o2w.offset = 0;
            o2w.rows = 4;
            o2w.columns = 4;
            o2w.matrix = true;
            vcb.params.push_back(o2w);
            vs.cbs.push_back(std::move(vcb));
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps));
            sub.passes.push_back(std::move(pass));
            sd->subshaders.push_back(std::move(sub));
            sh->data = std::move(sd);
            return sh;
        };

        auto* sh_canon = make_shader(true);
        auto* sh_custom = make_shader(false);
        auto* mat_canon = new Material();
        mat_canon->shader = sh_canon;
        auto* mat_custom = new Material();
        mat_custom->shader = sh_custom;

        auto* tex = make_1x1_rgba_texture(200);
        auto* sp = make_quad_sprite(tex);

        auto* cam_go = new GameObject();
        auto* cam_t = new Transform();
        cam_t->local_position = {0, 0, -10};
        cam_go->add_component(cam_t);
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 5.0f;
        cam->culling_mask = 1u << 5;
        cam_go->add_component(cam);

        auto* sr_go = new GameObject();
        sr_go->layer = 5;
        auto* sr_t = new Transform();
        sr_go->add_component(sr_t);
        auto* sr = make_sprite_renderer(sr_go, sp, mat_canon);
        sr->draw_mode = 0;
        sr->color = {1.0f, 1.0f, 1.0f, 1.0f};

        set_active_target(nullptr);
        set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());

        // Warm up static geometry_pool VB/IB on unflipped draw.
        sr->flip_x = false;
        sr->flip_y = false;
        render_camera_scene_components(cam, 100);
        gfx::Buffer* static_vb = dev.last_stream0_buf;
        expect(static_vb != nullptr, "flipped sprite: unflipped draw populated static GPU VB");

        // Canonical shader + flip_x: reuses exact static VB, 0 transient writes, negates col 0, flips front_ccw!
        sr->flip_x = true;
        sr->flip_y = false;
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 101);
        expect_eq(dev.draw_calls, 1, "flipped sprite (canon flip_x): 1 draw");
        expect_eq(dev.write_buffer_calls, 0, "flipped sprite (canon flip_x white): 0 transient ring writes");
        expect(dev.last_stream0_buf == static_vb, "flipped sprite (canon flip_x): binds static geometry_pool VB");
        expect(dev.last_state.front_ccw, "flipped sprite (canon flip_x): front_ccw flipped to cancel mirrored col 0");
        {
            float m[16]{};
            std::memcpy(m, dev.last_vs_cb0.data(), 64);
            expect_near(m[0], -1.0f, 1e-6f, "flipped sprite (canon flip_x): col 0 negated");
            expect_near(m[5], 1.0f, 1e-6f, "flipped sprite (canon flip_x): col 1 untouched");
        }

        // Canonical shader + flip_x && flip_y: negates col 0 and col 1, det3 > 0 -> front_ccw == false!
        sr->flip_x = true;
        sr->flip_y = true;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 102);
        expect_eq(dev.write_buffer_calls, 0, "flipped sprite (canon flip_x+flip_y white): 0 transient ring writes");
        expect(dev.last_stream0_buf == static_vb, "flipped sprite (canon flip_x+flip_y): binds static VB");
        expect(!dev.last_state.front_ccw, "flipped sprite (canon flip_x+flip_y): even flips keep front_ccw=false");
        {
            float m[16]{};
            std::memcpy(m, dev.last_vs_cb0.data(), 64);
            expect_near(m[0], -1.0f, 1e-6f, "flipped sprite (canon flip_x+flip_y): col 0 negated");
            expect_near(m[5], -1.0f, 1e-6f, "flipped sprite (canon flip_x+flip_y): col 1 negated");
        }

        // Canonical shader + flip_x + negative transform scale (-1, 1, 1): double flip cancels -> col0=+1, front_ccw=false!
        sr_t->local_scale = {-1.0f, 1.0f, 1.0f};
        sr_t->mark_transform_changed();
        sr->flip_x = true;
        sr->flip_y = false;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 103);
        expect_eq(dev.write_buffer_calls, 0, "flipped sprite (canon flip_x + neg scale): 0 transient ring writes");
        expect(!dev.last_state.front_ccw, "flipped sprite (canon flip_x + neg scale): double flip keeps front_ccw=false");
        {
            float m[16]{};
            std::memcpy(m, dev.last_vs_cb0.data(), 64);
            expect_near(m[0], 1.0f, 1e-6f, "flipped sprite (canon flip_x + neg scale): col 0 double-negated to +1");
        }

        // Non-canonical custom shader + flip_x: falls back to CPU flip (world col 0 stays untouched, transient upload runs).
        sr_t->local_scale = {1.0f, 1.0f, 1.0f};
        sr_t->mark_transform_changed();
        sr->set_shared_material(0, mat_custom);
        sr->flip_x = true;
        sr->flip_y = false;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 104);
        expect(dev.write_buffer_calls >= 2, "flipped sprite (non-canonical): falls back to transient VB+IB upload");
        expect(!dev.last_state.front_ccw, "flipped sprite (non-canonical): CPU index swap keeps front_ccw=false");
        {
            float m[16]{};
            std::memcpy(m, dev.last_vs_cb0.data(), 64);
            expect_near(m[0], 1.0f, 1e-6f, "flipped sprite (non-canonical): world col 0 untouched");
        }

        set_device_for_test(nullptr);
        for (Object* o : std::vector<Object*>{sr, sr_t, sr_go, cam, cam_t, cam_go, sp, tex, mat_canon, mat_custom,
                                              sh_canon, sh_custom})
            retire_object(o);
        flush_graveyard();
    }


    // TiledSlicedSpriteGpuCache promotion, invalidation, canonical flip, and StaticSpriteBatchCache
    // promoted-run single-pass fast path + boundary extension + multi-camera moving-run stability.
    {
        CountingDevice dev;
        set_device_for_test(&dev);
        clear_static_sprite_batches();

        auto* sh = new Shader();
        auto sd = std::make_shared<ShaderData>();
        sd->name = "Test/SpriteFastPath";
        sd->ok = true;
        SubShader sub;
        ShaderPass pass;
        pass.type = 0;
        pass.state.cull.value = 2.0f;  // Cull Back
        ProgramVariant vs, ps;
        vs.key.shader = sd->name;
        ps.key.shader = sd->name;
        vs.canonical_object_transform = true;
        vs.program = dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr);
        ps.program = dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr);
        CBLayout vcb;
        vcb.slot = 0;
        vcb.size = 64;
        CBParam o2w;
        o2w.prop = property_id("unity_ObjectToWorld");
        o2w.name = "unity_ObjectToWorld";
        o2w.offset = 0;
        o2w.rows = 4;
        o2w.columns = 4;
        o2w.matrix = true;
        vcb.params.push_back(o2w);
        vs.cbs.push_back(std::move(vcb));
        pass.vs.variants.push_back(std::move(vs));
        pass.ps.variants.push_back(std::move(ps));
        sub.passes.push_back(std::move(pass));
        sd->subshaders.push_back(std::move(sub));
        sh->data = std::move(sd);

        auto* mat = new Material();
        mat->shader = sh;

        auto* tex = new Texture2D();
        tex->width = 16;
        tex->height = 16;
        tex->pixels.assign(16 * 16 * 4, 220);

        auto* sp_tiled = make_quad_sprite(tex);
        sp_tiled->rect = {0.0f, 0.0f, 16.0f, 16.0f};
        sp_tiled->pixels_per_unit = 16.0f;
        sp_tiled->pivot_norm = {0.5f, 0.5f};

        auto* cam_go = new GameObject();
        auto* cam_t = new Transform();
        cam_t->local_position = {0, 0, -10};
        cam_go->add_component(cam_t);
        auto* cam = new Camera();
        cam->orthographic = true;
        cam->orthographic_size = 10.0f;
        cam->culling_mask = 1u << 6;
        cam_go->add_component(cam);

        auto* cam2_go = new GameObject();
        auto* cam2_t = new Transform();
        cam2_t->local_position = {0, 0, -10};
        cam2_go->add_component(cam2_t);
        auto* cam2 = new Camera();
        cam2->orthographic = true;
        cam2->orthographic_size = 10.0f;
        cam2->culling_mask = 1u << 6;
        cam2_go->add_component(cam2);

        // (A) TiledSlicedSpriteGpuCache: frame 1 transient -> frame 2 promote -> frame 3+ 0 transient writes.
        auto* tiled_go = new GameObject();
        tiled_go->layer = 6;
        auto* tiled_t = new Transform();
        tiled_go->add_component(tiled_t);
        auto* tiled_sr = make_sprite_renderer(tiled_go, sp_tiled, mat);
        tiled_sr->draw_mode = 2;  // Tiled
        tiled_sr->size = {4.0f, 4.0f};  // 4x4 = 16 quads = 96 indices
        tiled_sr->color = {1.0f, 1.0f, 1.0f, 1.0f};

        set_active_target(nullptr);
        set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());

        player::state.frame_count = 200;
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 200);
        expect_eq(dev.draw_calls, 1, "tiled GPU cache frame 1: 1 draw");
        expect_eq(dev.last_index_count, 96u, "tiled GPU cache frame 1: 4x4 tiles = 96 indices");
        expect(dev.write_buffer_calls >= 2, "tiled GPU cache frame 1: transient upload before promotion");

        player::state.frame_count = 201;
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 201);
        expect_eq(dev.draw_calls, 1, "tiled GPU cache frame 2: promotes and draws");
        expect_eq(dev.last_index_count, 96u, "tiled GPU cache frame 2: 96 indices");
        gfx::Buffer* cached_tiled_vb = dev.last_stream0_buf;
        expect(cached_tiled_vb != nullptr, "tiled GPU cache frame 2: pooled VB bound");

        player::state.frame_count = 202;
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 202);
        expect_eq(dev.draw_calls, 1, "tiled GPU cache frame 3: 1 draw");
        expect_eq(dev.write_buffer_calls, 0, "tiled GPU cache frame 3: 0 transient ring writes");
        expect(dev.last_stream0_buf == cached_tiled_vb, "tiled GPU cache frame 3: reuses pooled VB");
        expect_eq(dev.last_index_count, 96u, "tiled GPU cache frame 3: 96 indices");

        // Canonical flip_x on cached tiled sprite: reuses exact same pooled VB with 0 transient writes & flipped winding.
        tiled_sr->flip_x = true;
        player::state.frame_count = 203;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 203);
        expect_eq(dev.write_buffer_calls, 0, "tiled GPU cache canonical flip_x: 0 transient writes");
        expect(dev.last_stream0_buf == cached_tiled_vb, "tiled GPU cache canonical flip_x: reuses pooled VB");
        expect(dev.last_state.front_ccw, "tiled GPU cache canonical flip_x: front_ccw flipped");
        tiled_sr->flip_x = false;

        // Mutating sr->size immediately invalidates the tiled cache entry.
        tiled_sr->size = {2.0f, 2.0f};  // 2x2 = 4 quads = 24 indices
        player::state.frame_count = 204;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 204);
        expect_eq(dev.last_index_count, 24u, "tiled GPU cache size change: immediately rebuilds to 24 indices");
        expect(dev.write_buffer_calls >= 2, "tiled GPU cache size change: fresh transient upload on frame 1 of new size");

        tiled_sr->enabled = false;

        // (B) StaticSpriteBatchCache promoted-run fast path + boundary extension when a 4th sprite joins.
        std::vector<GameObject*> r_gos;
        std::vector<Transform*> r_ts;
        std::vector<SpriteRenderer*> r_srs;
        for (int k = 0; k < 4; ++k) {
            auto* g = new GameObject();
            g->layer = 6;
            auto* t = new Transform();
            t->local_position = {float(k) * 2.0f, 0.0f, 0.0f};
            g->add_component(t);
            auto* s = make_sprite_renderer(g, sp_tiled, mat);
            s->draw_mode = 0;
            s->sorting_order = k;
            s->enabled = (k < 3);
            r_gos.push_back(g);
            r_ts.push_back(t);
            r_srs.push_back(s);
        }

        for (int f = 300; f <= 302; ++f) {
            player::state.frame_count = f;
            dev.draw_calls = 0;
            dev.write_buffer_calls = 0;
            render_camera_scene_components(cam, f);
        }
        expect_eq(dev.draw_calls, 1, "promoted static run: 3 sprites batched into 1 draw");
        expect_eq(dev.last_index_count, 18u, "promoted static run: 3 quads = 18 indices");
        gfx::Buffer* promoted_vb = dev.last_stream0_buf;

        // Frame 303: promoted fast path hits with 0 transient ring writes and same pooled VB.
        player::state.frame_count = 303;
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 303);
        expect_eq(dev.draw_calls, 1, "promoted static run fast path: 1 draw");
        expect_eq(dev.write_buffer_calls, 0, "promoted static run fast path: 0 transient ring writes");
        expect(dev.last_stream0_buf == promoted_vb, "promoted static run fast path: reuses pooled VB");
        expect_eq(dev.last_index_count, 18u, "promoted static run fast path: 18 indices");

        // Frame 304: enabling a 4th compatible sprite immediately after the run extends the run (24 indices, 1 draw).
        r_srs[3]->enabled = true;
        player::state.frame_count = 304;
        dev.draw_calls = 0;
        render_camera_scene_components(cam, 304);
        expect_eq(dev.draw_calls, 1, "promoted static run boundary extension: all 4 sprites in 1 draw");
        expect_eq(dev.last_index_count, 24u, "promoted static run boundary extension: 4 quads = 24 indices");

        // Frame 305: disabling 4th and moving member 1 invalidates the promoted fast path cleanly.
        r_srs[3]->enabled = false;
        r_ts[1]->local_position = {2.5f, 1.0f, 0.0f};
        r_ts[1]->mark_transform_changed();
        player::state.frame_count = 305;
        dev.draw_calls = 0;
        dev.write_buffer_calls = 0;
        render_camera_scene_components(cam, 305);
        expect_eq(dev.draw_calls, 1, "promoted static run member move: falls back to dynamic batch (1 draw)");
        expect_eq(dev.last_index_count, 18u, "promoted static run member move: 18 indices");
        expect(dev.write_buffer_calls >= 2, "promoted static run member move: uploads fresh transient geometry");

        // (C) Multi-camera moving run: moving once per frame + rendering 2 cameras per frame keeps rendering cleanly.
        r_srs[2]->enabled = false;
        for (int f = 400; f <= 405; ++f) {
            r_ts[0]->local_position.x = float(f - 400) * 0.25f;
            r_ts[0]->mark_transform_changed();
            player::state.frame_count = f;
            dev.draw_calls = 0;
            render_camera_scene_components(cam, f * 2);
            expect_eq(dev.draw_calls, 1, "multi-cam moving run cam1: 1 batched draw");
            expect_eq(dev.last_index_count, 12u, "multi-cam moving run cam1: 12 indices");
            dev.draw_calls = 0;
            render_camera_scene_components(cam2, f * 2 + 1);
            expect_eq(dev.draw_calls, 1, "multi-cam moving run cam2: 1 batched draw");
            expect_eq(dev.last_index_count, 12u, "multi-cam moving run cam2: 12 indices");
        }

        clear_static_sprite_batches();
        set_device_for_test(nullptr);
        for (int k = 0; k < 4; ++k) {
            retire_object(r_srs[k]);
            retire_object(r_ts[k]);
            retire_object(r_gos[k]);
        }
        for (Object* o : std::vector<Object*>{tiled_sr, tiled_t, tiled_go, cam2, cam2_t, cam2_go, cam, cam_t, cam_go,
                                              sp_tiled, tex, mat, sh})
            retire_object(o);
        flush_graveyard();
    }

    // 23. Scene sprites hot-path optimizations:
    //   (a) Persistent white color buffer reuse, device-switch recreation, fallback on create_buffer failure,
    //       and unified 2-stream kTintedAttribs + kSemanticMaskValid across white & tinted sprites (single + batched).
    //   (b) upload_transient_constant_color 64-entry open-addressed hash cache: deduplication, FIFO eviction on
    //       65th distinct color, and frame/ring-rollover invalidation.
    //   (c) StaticSpriteBatchCache 256-entry capacity (>128 runs stay promoted without eviction) and promoted-run
    //       validation correctness on override_geometry, simplify_tight_mesh, color, transform, and sr_after changes.
    {
        CountingDevice dev_a;
        CountingDevice dev_b;

        // (a) Persistent white color buffer lifecycle: geometry_pool suballocation, device-switch & pool-reset
        //     recreation without aliasing, and fallback on allocation failure.
        {
            CountingDevice dev_err;
            dev_err.fail_create_buffer_at = 1;
            set_device_for_test(&dev_err);
            gfx::Buffer* wb_fail = reinterpret_cast<gfx::Buffer*>(0x1);
            uint32_t woff_fail = 123u;
            expect(!constant_white_color_buffer(wb_fail, woff_fail) && wb_fail == nullptr && woff_fail == 0u,
                   "23a: constant_white_color_buffer returns false when create_buffer fails");
        }

        set_device_for_test(&dev_a);
        const int cb_a0 = dev_a.create_buffer_calls;
        const size_t pages_a0 = geometry::stats(gfx::BufferKind::Vertex).pages;
        gfx::Buffer* wb_a1 = nullptr;
        uint32_t woff_a1 = 0;
        gfx::Buffer* wb_a2 = nullptr;
        uint32_t woff_a2 = 0;
        expect(constant_white_color_buffer(wb_a1, woff_a1) && wb_a1 != nullptr,
               "23a: constant_white_color_buffer allocates from geometry_pool on dev_a");
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).pages, pages_a0 + 1,
                  "23a: first call on fresh pool allocates 1 geometry_pool vertex page");
        expect_eq(dev_a.create_buffer_calls, cb_a0 + 1, "23a: creates exactly 1 pooled page on first call");
        expect(wb_a1 == geometry::buffer(gfx::BufferKind::Vertex, 0),
               "23a: white buffer lives in geometry_pool vertex page 0");
        expect(constant_white_color_buffer(wb_a2, woff_a2) && wb_a2 == wb_a1 && woff_a2 == woff_a1,
               "23a: subsequent calls on same device reuse exact pooled white buffer and offset");
        expect_eq(dev_a.create_buffer_calls, cb_a0 + 1, "23a: reuse allocates 0 additional buffers");
        if (auto* cb = dynamic_cast<CountingBuffer*>(wb_a1)) {
            Color stored{};
            if (woff_a1 + sizeof(Color) <= cb->data.size())
                std::memcpy(&stored, cb->data.data() + woff_a1, sizeof(Color));
            expect(stored.r == 1.0f && stored.g == 1.0f && stored.b == 1.0f && stored.a == 1.0f,
                   "23a: pooled white buffer contains exact {1,1,1,1}");
        }

        // Switching to dev_b with an already-live geometry_pool vertex page reuses that page with ZERO
        // standalone create_buffer calls and binds at a non-zero suballocated offset.
        set_device_for_test(&dev_b);
        const float sentinel_b[8] = {9, 9, 9, 9, 8, 8, 8, 8};
        geometry::Span pre_b;
        expect(geometry::alloc(gfx::BufferKind::Vertex, sentinel_b, sizeof(sentinel_b), pre_b),
               "23a: pre-allocate vertex span on dev_b");
        const int cb_b_live = dev_b.create_buffer_calls;
        const size_t pages_b_live = geometry::stats(gfx::BufferKind::Vertex).pages;
        const size_t spans_b_live = geometry::stats(gfx::BufferKind::Vertex).spans;
        const int64_t live_vb_before = gfx::counters().buffers_live[int(gfx::BufferKind::Vertex)];
        gfx::Buffer* wb_b = nullptr;
        uint32_t woff_b = 0;
        expect(constant_white_color_buffer(wb_b, woff_b) && wb_b != nullptr && wb_b != wb_a1,
               "23a: switching device allocates fresh pooled white span on dev_b");
        expect(wb_b == geometry::buffer(gfx::BufferKind::Vertex, pre_b),
               "23a: white span shares already-live geometry_pool vertex page");
        expect(woff_b >= sizeof(sentinel_b) && (woff_b % 16u) == 0u,
               "23a: white span gets 16-byte-aligned non-zero offset after existing span");
        expect_eq(dev_b.create_buffer_calls, cb_b_live,
                  "23a: white span adds 0 create_buffer calls when vertex page is already live");
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).pages, pages_b_live,
                  "23a: white span adds 0 geometry_pool pages when vertex page is already live");
        expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, spans_b_live + 1,
                  "23a: white span increments geometry_pool vertex spans by 1");
        expect_eq(gfx::counters().buffers_live[int(gfx::BufferKind::Vertex)], live_vb_before,
                  "23a: white span does not increase live vertex buffer count");
        if (auto* cb = dynamic_cast<CountingBuffer*>(wb_b)) {
            Color stored{};
            if (woff_b + sizeof(Color) <= cb->data.size())
                std::memcpy(&stored, cb->data.data() + woff_b, sizeof(Color));
            expect(stored.r == 1.0f && stored.g == 1.0f && stored.b == 1.0f && stored.a == 1.0f,
                   "23a: pooled white span on dev_b contains exact {1,1,1,1} at suballocated offset");
        }

        // Switching back to the same dev_a pointer after pool reset must NOT alias page 0 offset 0
        // even when another span now occupies page 0 offset 0.
        set_device_for_test(&dev_a);
        const float sentinel_a[8] = {7, 7, 7, 7, 6, 6, 6, 6};
        geometry::Span pre_a;
        expect(geometry::alloc(gfx::BufferKind::Vertex, sentinel_a, sizeof(sentinel_a), pre_a) &&
                   pre_a.page == 0 && pre_a.offset == 0,
               "23a: sentinel occupies dev_a page 0 offset 0 after reset");
        const int cb_a_after_pre = dev_a.create_buffer_calls;
        gfx::Buffer* wb_a3 = nullptr;
        uint32_t woff_a3 = 0;
        expect(constant_white_color_buffer(wb_a3, woff_a3) && wb_a3 != nullptr,
               "23a: switching back to dev_a re-allocates white span cleanly");
        expect(woff_a3 >= sizeof(sentinel_a),
               "23a: same-device pool reset never aliases new page 0 offset 0");
        expect_eq(dev_a.create_buffer_calls, cb_a_after_pre,
                  "23a: dev_a re-allocated white span into existing pooled page with 0 extra buffers");
        if (auto* cb = dynamic_cast<CountingBuffer*>(wb_a3)) {
            Color stored{};
            if (woff_a3 + sizeof(Color) <= cb->data.size())
                std::memcpy(&stored, cb->data.data() + woff_a3, sizeof(Color));
            expect(stored.r == 1.0f && stored.g == 1.0f && stored.b == 1.0f && stored.a == 1.0f,
                   "23a: dev_a re-allocated white span contains exact {1,1,1,1}");
        }

        // Fallback to 1-stream kWhiteAttribs when constant_white_color_buffer fails create_buffer.
        auto make_simple_sprite_mat = [&](CountingDevice& d) -> std::pair<Shader*, Material*> {
            auto* sh = new Shader();
            sh->data = std::make_shared<ShaderData>();
            sh->data->ok = true;
            SubShader sub;
            ShaderPass pass;
            pass.type = 0;
            ProgramVariant vs, ps;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(d.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs.canonical_object_transform = true;
            CBLayout cb0;
            cb0.slot = 0;
            cb0.size = 64;
            CBParam o2w;
            o2w.prop = property_id("unity_ObjectToWorld");
            o2w.name = "unity_ObjectToWorld";
            o2w.offset = 0;
            o2w.type = 0;
            o2w.rows = 4;
            o2w.columns = 4;
            o2w.matrix = true;
            cb0.params.push_back(o2w);
            vs.cbs.push_back(cb0);
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(d.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            TexBinding tb;
            tb.prop = property_id("_MainTex");
            tb.slot = 0;
            tb.dim = 2;
            ps.textures.push_back(tb);
            pass.vs.variants.push_back(std::move(vs));
            pass.ps.variants.push_back(std::move(ps));
            sub.passes.push_back(std::move(pass));
            sh->data->subshaders.push_back(std::move(sub));
            auto* mat = new Material();
            mat->shader = sh;
            return {sh, mat};
        };

        auto [sh23, mat23] = make_simple_sprite_mat(dev_a);
        auto* tex23 = new Texture2D();
        tex23->width = 16;
        tex23->height = 16;
        tex23->texture_format = 4;
        tex23->pixels.assign(16u * 16u * 4u, 255u);
        tex23->dirty = true;
        tex23->gpu();

        auto* sp_w = make_quad_sprite(tex23);
        sp_w->rect = {0, 0, 16, 16};
        sp_w->pixels_per_unit = 16.0f;
        sp_w->recompute_bounds();

        auto* cam_go23 = new GameObject();
        auto* cam_t23 = new Transform();
        cam_t23->local_position = {0, 0, -10};
        cam_go23->add_component(cam_t23);
        auto* cam23 = new Camera();
        cam23->orthographic = true;
        cam23->orthographic_size = 50.0f;
        cam23->culling_mask = 1u << 11;
        cam_go23->add_component(cam23);

        auto* go_single = new GameObject();
        go_single->layer = 11;
        auto* t_single = new Transform();
        go_single->add_component(t_single);
        auto* sr_single = make_sprite_renderer(go_single, sp_w, mat23);

        auto is_unified_tinted_layout = [&](const CountingDevice& d) -> bool {
            return d.last_stream_count == 2 && d.last_attrib_count == 3 && d.last_attribs.size() == 3 &&
                   d.last_attribs[0].semantic == gfx::Semantic::Position && d.last_attribs[0].stream == 0 &&
                   d.last_attribs[1].semantic == gfx::Semantic::TexCoord && d.last_attribs[1].stream == 0 &&
                   d.last_attribs[2].semantic == gfx::Semantic::Color && d.last_attribs[2].stream == 1 &&
                   d.last_attribs[2].offset == 0 && d.last_stream1.stride == 0;
        };

        // White singleton draw uses unified 2-stream kTintedAttribs + persistent white buffer + kSemanticMaskValid.
        sr_single->color = {1.0f, 1.0f, 1.0f, 1.0f};
        player::state.frame_count = 500;
        dev_a.draw_calls = 0;
        render_camera_scene_components(cam23, 500);
        expect_eq(dev_a.draw_calls, 1, "23a: white singleton emits 1 draw");
        expect(is_unified_tinted_layout(dev_a), "23a: white singleton uses unified 2-stream kTintedAttribs");
        expect(dev_a.last_stream1.buffer == wb_a3 && dev_a.last_stream1.offset == woff_a3,
               "23a: white singleton binds cached pooled white buffer at its suballocated offset");
        expect((dev_a.last_present_semantics & gfx::DrawCall::kSemanticMaskValid) != 0,
               "23a: white singleton sets kSemanticMaskValid");

        // Tinted singleton draw uses exact same 2-stream kTintedAttribs layout.
        sr_single->color = {0.25f, 0.5f, 0.75f, 1.0f};
        player::state.frame_count = 501;
        dev_a.draw_calls = 0;
        render_camera_scene_components(cam23, 501);
        expect_eq(dev_a.draw_calls, 1, "23a: tinted singleton emits 1 draw");
        expect(is_unified_tinted_layout(dev_a), "23a: tinted singleton uses identical 2-stream kTintedAttribs");
        expect(dev_a.last_stream1.buffer != wb_a3, "23a: tinted singleton binds transient ring color buffer");

        // Batched white sprites (submit_sprite_batch_buffers) also set kSemanticMaskValid and unified 2-stream layout.
        auto* go_pair = new GameObject();
        go_pair->layer = 11;
        auto* t_pair = new Transform();
        t_pair->local_position = {3.0f, 0.0f, 0.0f};
        go_pair->add_component(t_pair);
        auto* sr_pair = make_sprite_renderer(go_pair, sp_w, mat23);
        sr_single->color = sr_pair->color = {1.0f, 1.0f, 1.0f, 1.0f};
        player::state.frame_count = 502;
        dev_a.draw_calls = 0;
        render_camera_scene_components(cam23, 502);
        expect_eq(dev_a.draw_calls, 1, "23a: white pair batches into 1 draw");
        expect(is_unified_tinted_layout(dev_a), "23a: white batch uses unified 2-stream kTintedAttribs");
        expect((dev_a.last_present_semantics & gfx::DrawCall::kSemanticMaskValid) != 0,
               "23a: submit_sprite_batch_buffers sets kSemanticMaskValid");

        // Fallback to 1-stream kWhiteAttribs when geometry_pool alloc fails for the white span,
        // and zero-buffer reuse when a vertex page is already live even if create_buffer would fail.
        sr_pair->enabled = false;
        set_device_for_test(&dev_b);
        CountingDevice dev_fail;
        set_device_for_test(&dev_fail);
        auto [sh_f, mat_f] = make_simple_sprite_mat(dev_fail);
        sr_single->set_shared_material(0, mat_f);
        // Pre-upload sprite GPU geometry (allocates vertex page 0 in geometry_pool on dev_fail).
        gfx::Buffer *gvb = nullptr, *gib = nullptr;
        uint32_t gvoff = 0, gioff = 0;
        expect(sp_w->ensure_gpu_geometry(gvb, gvoff, gib, gioff), "23a: pre-upload sprite geometry on dev_fail");
        geometry::fail_next_allocs(1);
        dev_fail.draw_calls = 0;
        player::state.frame_count = 503;
        render_camera_scene_components(cam23, 503);
        geometry::fail_next_allocs(0);
        expect_eq(dev_fail.draw_calls, 1, "23a: fallback white draw still emits 1 draw");
        expect_eq(dev_fail.last_stream_count, 1, "23a: falls back to 1-stream kWhiteAttribs if white span alloc fails");
        expect_eq(dev_fail.last_attrib_count, 2, "23a: fallback white draw uses 2 attribs (Pos, UV)");

        // Even with create_buffer armed to fail, white span succeeds by suballocating from gvb's live page.
        const int cb_fail_before = dev_fail.create_buffer_calls;
        dev_fail.fail_create_buffer_at = 1;
        dev_fail.draw_calls = 0;
        player::state.frame_count = 504;
        render_camera_scene_components(cam23, 504);
        dev_fail.fail_create_buffer_at = 0;
        expect_eq(dev_fail.draw_calls, 1, "23a: pooled white draw emits 1 draw with create_buffer armed to fail");
        expect(is_unified_tinted_layout(dev_fail), "23a: pooled white draw uses unified 2-stream layout");
        expect(dev_fail.last_stream1.buffer == gvb && dev_fail.last_stream1.offset > 0u,
               "23a: pooled white draw shares sprite's live geometry_pool vertex page");
        expect_eq(dev_fail.create_buffer_calls, cb_fail_before,
                  "23a: pooled white draw creates 0 standalone vertex buffers");
        sr_single->set_shared_material(0, mat23);
        set_device_for_test(&dev_a);

        // (b) upload_transient_constant_color 64-entry cache: dedup, 65th-color FIFO eviction, epoch/frame rollover.
        {
            end_transient_ring_frame_for_test();
            gfx::Buffer* bufs64[64]{};
            uint32_t offs64[64]{};
            const int w_start = dev_a.write_buffer_calls;
            for (int k = 0; k < 64; ++k) {
                const Color c{float(k) / 64.0f, 0.25f, 0.5f, 1.0f};
                expect(upload_transient_constant_color(c, bufs64[k], offs64[k]) && bufs64[k] != nullptr,
                       "23b: 64-color fill upload succeeds");
            }
            expect_eq(dev_a.write_buffer_calls, w_start + 64, "23b: 64 distinct colors perform 64 ring writes");

            // Re-query all 64 distinct colors in reverse order -> 0 extra writes, exact offset match.
            const int w_after_fill = dev_a.write_buffer_calls;
            for (int k = 63; k >= 0; --k) {
                const Color c{float(k) / 64.0f, 0.25f, 0.5f, 1.0f};
                gfx::Buffer* b = nullptr;
                uint32_t off = 0;
                expect(upload_transient_constant_color(c, b, off), "23b: cached color lookup succeeds");
                expect(b == bufs64[k] && off == offs64[k], "23b: all 64 colors hit exact cached ring slot");
            }
            expect_eq(dev_a.write_buffer_calls, w_after_fill, "23b: re-querying all 64 colors performs 0 ring writes");

            // 65th distinct color evicts oldest (color #0); colors #1..#63 remain cached!
            const Color c65{1.0f, 0.75f, 0.25f, 0.5f};
            gfx::Buffer* b65 = nullptr;
            uint32_t off65 = 0;
            expect(upload_transient_constant_color(c65, b65, off65) && b65 != nullptr,
                   "23b: 65th distinct color uploads cleanly");
            expect_eq(dev_a.write_buffer_calls, w_after_fill + 1, "23b: 65th color writes once");

            for (int k = 1; k < 64; ++k) {
                const Color c{float(k) / 64.0f, 0.25f, 0.5f, 1.0f};
                gfx::Buffer* b = nullptr;
                uint32_t off = 0;
                expect(upload_transient_constant_color(c, b, off) && b == bufs64[k] && off == offs64[k],
                       "23b: colors 1..63 stay cached after 65th color evicts color 0");
            }
            expect_eq(dev_a.write_buffer_calls, w_after_fill + 1,
                      "23b: querying colors 1..63 after eviction performs 0 extra writes");

            // Color #0 was evicted -> re-uploading it writes a fresh slot.
            const Color c0{0.0f, 0.25f, 0.5f, 1.0f};
            gfx::Buffer* b0_new = nullptr;
            uint32_t off0_new = 0;
            expect(upload_transient_constant_color(c0, b0_new, off0_new) && b0_new != nullptr,
                   "23b: evicted color 0 re-uploads cleanly");
            expect_eq(dev_a.write_buffer_calls, w_after_fill + 2, "23b: evicted color 0 writes once");
            expect(off0_new != offs64[0], "23b: re-uploaded color 0 lands at a fresh offset");

            // Frame/ring end invalidates cache completely.
            end_transient_ring_frame_for_test();
            const int w_post_frame = dev_a.write_buffer_calls;
            gfx::Buffer* b65_next = nullptr;
            uint32_t off65_next = 0;
            expect(upload_transient_constant_color(c65, b65_next, off65_next) && b65_next != nullptr,
                   "23b: upload after frame rollover succeeds");
            expect_eq(dev_a.write_buffer_calls, w_post_frame + 1,
                      "23b: frame rollover invalidates 64-entry constant color cache");
        }

        // (c) StaticSpriteBatchCache capacity (>128 runs, testing 160 runs) + promoted-run validation correctness.
        {
            sr_single->enabled = false;
            sr_pair->enabled = false;
            clear_static_sprite_batches();
            set_sprite_static_batch_for_test(1);

            // Build 160 distinct promoted static runs separated by alternating textures (A/B) so each pair
            // forms its own distinct StaticSpriteBatchCache entry (160 > old 128 cap, <= new 256 cap).
            auto* tex_cap_b = new Texture2D();
            tex_cap_b->width = 16;
            tex_cap_b->height = 16;
            tex_cap_b->texture_format = 4;
            tex_cap_b->pixels.assign(16u * 16u * 4u, 180u);
            tex_cap_b->dirty = true;
            tex_cap_b->gpu();
            auto* sp_cap_a = make_quad_sprite(tex23);
            sp_cap_a->rect = {0, 0, 16, 16};
            sp_cap_a->pixels_per_unit = 16.0f;
            sp_cap_a->recompute_bounds();
            auto* sp_cap_b = make_quad_sprite(tex_cap_b);
            sp_cap_b->rect = {0, 0, 16, 16};
            sp_cap_b->pixels_per_unit = 16.0f;
            sp_cap_b->recompute_bounds();

            constexpr int kRuns = 160;
            std::vector<GameObject*> cap_gos;
            std::vector<Transform*> cap_ts;
            std::vector<SpriteRenderer*> cap_srs;
            cap_gos.reserve(kRuns * 2);
            cap_ts.reserve(kRuns * 2);
            cap_srs.reserve(kRuns * 2);
            for (int r = 0; r < kRuns; ++r) {
                Sprite* sp = (r & 1) ? sp_cap_b : sp_cap_a;
                for (int m = 0; m < 2; ++m) {
                    auto* g = new GameObject();
                    g->layer = 11;
                    auto* t = new Transform();
                    t->local_position = {float(m) * 2.0f, float(r) * 0.1f, 0.0f};
                    g->add_component(t);
                    auto* s = make_sprite_renderer(g, sp, mat23);
                    s->sorting_order = r * 2 + m;
                    cap_gos.push_back(g);
                    cap_ts.push_back(t);
                    cap_srs.push_back(s);
                }
            }

            // Frame 1: track all 160 runs; Frame 2: promote all 160 runs; Frame 3: all 160 hit promoted cache (0 writes!).
            for (int f = 600; f <= 601; ++f) {
                player::state.frame_count = f;
                dev_a.draw_calls = 0;
                dev_a.write_buffer_calls = 0;
                render_camera_scene_components(cam23, f);
                expect_eq(dev_a.draw_calls, kRuns, "23c: 160 pairs emit 160 batched draws");
            }
            player::state.frame_count = 602;
            dev_a.draw_calls = 0;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 602);
            expect_eq(dev_a.draw_calls, kRuns, "23c: frame 3 renders all 160 promoted runs in 160 draws");
            expect_eq(dev_a.write_buffer_calls, 0,
                      "23c: >128 promoted runs (160) stay resident with 0 transient buffer writes");

            for (auto* s : cap_srs) s->enabled = false;

            // Promoted-run validation on override_geometry, simplify_tight_mesh, color, transform, and sr_after.
            auto* sp_mut = new Sprite();
            sp_mut->texture = tex23;
            sp_mut->rect = {0, 0, 16, 16};
            sp_mut->texture_rect = {0, 0, 16, 16};
            sp_mut->pixels_per_unit = 16.0f;
            sp_mut->uv_transform = {16.0f, 8.0f, 16.0f, 8.0f};
            // Build a 6-vertex planar tight mesh (valid for simplify_tight_mesh(4)).
            sp_mut->positions = {
                {-0.5f, -0.5f, 0.0f}, {-0.5f, 0.5f, 0.0f}, {0.0f, 0.5f, 0.0f},
                { 0.5f,  0.5f, 0.0f}, { 0.5f,-0.5f, 0.0f}, {0.0f,-0.5f, 0.0f},
            };
            sp_mut->uvs = {
                {0.0f, 0.0f}, {0.0f, 1.0f}, {0.5f, 1.0f},
                {1.0f, 1.0f}, {1.0f, 0.0f}, {0.5f, 0.0f},
            };
            sp_mut->indices = {0, 1, 2, 0, 2, 5, 5, 2, 3, 5, 3, 4};  // 12 indices per sprite
            sp_mut->recompute_bounds();

            GameObject* v_gos[3]{};
            Transform* v_ts[3]{};
            SpriteRenderer* v_srs[3]{};
            for (int k = 0; k < 3; ++k) {
                v_gos[k] = new GameObject();
                v_gos[k]->layer = 11;
                v_ts[k] = new Transform();
                v_ts[k]->local_position = {float(k) * 2.0f, 0.0f, 0.0f};
                v_gos[k]->add_component(v_ts[k]);
                v_srs[k] = make_sprite_renderer(v_gos[k], sp_mut, mat23);
                v_srs[k]->sorting_order = 1000 + k;
                v_srs[k]->enabled = (k < 2);
            }

            // Promote 2-sprite run on frames 610..611, hit on 612 (24 indices, 0 writes).
            for (int f = 610; f <= 611; ++f) {
                player::state.frame_count = f;
                render_camera_scene_components(cam23, f);
            }
            player::state.frame_count = 612;
            dev_a.draw_calls = 0;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 612);
            expect_eq(dev_a.draw_calls, 1, "23c: promoted 2-sprite run emits 1 draw");
            expect_eq(dev_a.write_buffer_calls, 0, "23c: promoted 2-sprite run hits with 0 writes");
            expect_eq(dev_a.last_index_count, 24u, "23c: 2x 12-index tight sprites = 24 indices");

            // 1) simplify_tight_mesh bumps geo_ver -> immediately invalidates promoted batch -> 12 indices!
            expect(sp_mut->simplify_tight_mesh(4), "23c: simplify_tight_mesh collapses 6-vert mesh to 4-vert quad");
            player::state.frame_count = 613;
            dev_a.draw_calls = 0;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 613);
            expect_eq(dev_a.draw_calls, 1, "23c: simplify_tight_mesh invalidates promoted batch (1 dynamic draw)");
            expect(dev_a.write_buffer_calls >= 2, "23c: simplify_tight_mesh triggers fresh geometry upload");
            expect_eq(dev_a.last_index_count, 12u, "23c: simplified 2-quad batch draws 12 indices");

            // Re-promote simplified run on frame 614, hit on 615 (0 writes).
            player::state.frame_count = 614;
            render_camera_scene_components(cam23, 614);
            player::state.frame_count = 615;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 615);
            expect_eq(dev_a.write_buffer_calls, 0, "23c: simplified run re-promotes and hits with 0 writes");

            // 2) override_geometry bumps geo_ver -> immediately invalidates promoted batch -> 6 indices (2 triangles)!
            const Vector2 tri_v[3] = {{0.0f, 0.0f}, {0.0f, 16.0f}, {16.0f, 16.0f}};
            const uint16_t tri_i[3] = {0, 1, 2};
            expect(sp_mut->override_geometry(tri_v, 3, tri_i, 3), "23c: override_geometry succeeds");
            player::state.frame_count = 616;
            dev_a.draw_calls = 0;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 616);
            expect_eq(dev_a.draw_calls, 1, "23c: override_geometry invalidates promoted batch");
            expect(dev_a.write_buffer_calls >= 2, "23c: override_geometry uploads new geometry");
            expect_eq(dev_a.last_index_count, 6u, "23c: 2x 3-index overridden sprites = 6 indices");

            // Re-promote on frame 617, hit on 618 (0 writes).
            player::state.frame_count = 617;
            render_camera_scene_components(cam23, 617);
            player::state.frame_count = 618;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 618);
            expect_eq(dev_a.write_buffer_calls, 0, "23c: overridden run re-promotes and hits with 0 writes");

            // 3) Color change invalidates promoted run immediately.
            v_srs[1]->color = {0.5f, 0.5f, 1.0f, 1.0f};
            player::state.frame_count = 619;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 619);
            expect(dev_a.write_buffer_calls >= 2, "23c: color change invalidates promoted batch");

            // Re-promote on frame 620, hit on 621 (0 writes).
            player::state.frame_count = 620;
            render_camera_scene_components(cam23, 620);
            player::state.frame_count = 621;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 621);
            expect_eq(dev_a.write_buffer_calls, 0, "23c: recolored run re-promotes and hits with 0 writes");

            // 4) Transform change invalidates promoted run immediately.
            v_ts[0]->local_position = {0.5f, 1.0f, 0.0f};
            v_ts[0]->mark_transform_changed();
            player::state.frame_count = 622;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 622);
            expect(dev_a.write_buffer_calls >= 2, "23c: transform change invalidates promoted batch");

            // Re-promote on frame 623, hit on 624 (0 writes).
            player::state.frame_count = 623;
            render_camera_scene_components(cam23, 623);
            player::state.frame_count = 624;
            dev_a.write_buffer_calls = 0;
            render_camera_scene_components(cam23, 624);
            expect_eq(dev_a.write_buffer_calls, 0, "23c: moved run re-promotes and hits with 0 writes");

            // 5) sr_after becoming compatible extends the 2-sprite run to 3 sprites (9 indices) immediately.
            v_srs[2]->enabled = true;
            player::state.frame_count = 625;
            dev_a.draw_calls = 0;
            render_camera_scene_components(cam23, 625);
            expect_eq(dev_a.draw_calls, 1, "23c: sr_after becoming compatible merges into 1 draw");
            expect_eq(dev_a.last_index_count, 9u, "23c: merged 3-sprite run draws 9 indices");

            clear_static_sprite_batches();
            for (int k = 0; k < 3; ++k) {
                retire_object(v_srs[k]);
                retire_object(v_ts[k]);
                retire_object(v_gos[k]);
            }
            for (size_t k = 0; k < cap_srs.size(); ++k) {
                retire_object(cap_srs[k]);
                retire_object(cap_ts[k]);
                retire_object(cap_gos[k]);
            }
            for (Object* o : std::vector<Object*>{sp_mut, sp_cap_a, sp_cap_b, tex_cap_b}) retire_object(o);
        }

        clear_static_sprite_batches();
        set_device_for_test(nullptr);
        for (Object* o : std::vector<Object*>{sr_pair, t_pair, go_pair, sr_single, t_single, go_single, cam23,
                                              cam_t23, cam_go23, sp_w, tex23, mat23, sh23, mat_f, sh_f})
            retire_object(o);
        flush_graveyard();
    }

    return radical::test::summary("sprite_batch");
}

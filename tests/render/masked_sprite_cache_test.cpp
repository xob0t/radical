// Unit tests for:
// 1. CachedDrawBinding with engine StencilOverride (g_stencil_override) and reserved_stencil:
//    - hits on matching StencilOverride (value equality, including distinct stack instances);
//    - misses and switches cleanly on ref, front/back comp/pass/fail/zfail, read_mask, write_mask,
//      color_off, depth_off, stencil.enabled, reserved_stencil (0 <-> 0xf0), and non-null <-> nullptr;
//    - missing-program parity: clears binding and returns false when !vs || !ps (matching submit_draw_call).
// 2. Provably safe zero-alpha SpriteRenderer culling (verified built-in unlit Sprites/Default only):
//    - skips no-op color.a == 0.0f draws (premultiplied, straight alpha, additive, read-only SpriteMask,
//      bounded finite RGB/_Color |c| <= 128.0f);
//    - preserves draws for same-name custom "Sprites/Default" (non-builtin provenance), empty VS reflection,
//      missing COLOR semantic, port Cg override, Sprites/Diffuse, custom shaders, ZWrite On, stencil writes
//      (shader or engine override), non-noop blends (One Zero, DstColor Zero, Subtract), negative alpha,
//      overflow-prone finite RGB/_Color (> 128.0f or 1e30f), non-finite RGB/_Color, floating-point textures,
//      and MaterialPropertyBlocks;
//    - preserves Renderer.isVisible visibility tracking, merges visible sprites across culled zero-alpha
//      neighbors in draw_scene_list, and preserves camera-level 0xf0 stencil reservation identically with
//      and without RADICAL_DRAW_LOG when the only masked sprite in a camera has color.a == 0.0f.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/draw_log.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/program_source.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

struct RecordingBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct RecordingDevice final : gfx::Device {
    int draw_calls = 0;
    uint32_t last_index_count = 0;
    gfx::PipelineState last_state{};
    std::vector<gfx::PipelineState> states;
    std::vector<uint32_t> index_counts;
    std::vector<gfx::ProgramInput> next_vs_inputs;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<RecordingBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<RecordingBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<RecordingBuffer*>(buf)->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        if (stage == gfx::Stage::Vertex && !next_vs_inputs.empty()) p->inputs = next_vs_inputs;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 128; h = 128; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        ++draw_calls;
        last_index_count = c.index_count;
        last_state = c.state;
        states.push_back(c.state);
        index_counts.push_back(c.index_count);
    }
    void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
    void reset_counts() {
        draw_calls = 0;
        last_index_count = 0;
        last_state = gfx::PipelineState{};
        states.clear();
        index_counts.clear();
    }
};

struct PassOpts {
    uint8_t src = 1;       // One
    uint8_t dst = 10;      // OneMinusSrcAlpha
    uint8_t src_a = 1;     // One
    uint8_t dst_a = 10;    // OneMinusSrcAlpha
    uint8_t op = 0;        // Add
    uint8_t op_a = 0;      // Add
    uint8_t col_mask = 15;
    float zwrite = 0.0f;
    bool has_stencil = false;
    uint8_t st_ref = 0;
    uint8_t st_read = 255;
    uint8_t st_write = 255;
    uint8_t st_comp = 8;
    uint8_t st_pass = 0;
    bool vs_reads_color = true;
    bool vs_empty_reflection = false;
    bool canonical_batch = true;
    bool from_unity_builtin = true;
    bool attach_builtin_cg = true;
    const CgProgram* cg_override = nullptr;
    bool missing_ps = false;
    const char* light_mode = nullptr;
};

ShaderPass make_pass(RecordingDevice& dev, const char* shader_name, int pass_idx, const PassOpts& opts) {
    ShaderPass pass;
    pass.type = 0;
    if (opts.light_mode) pass.tags["LIGHTMODE"] = opts.light_mode;
    pass.state.src = {float(opts.src), -1};
    pass.state.dst = {float(opts.dst), -1};
    pass.state.src_alpha = {float(opts.src_a), -1};
    pass.state.dst_alpha = {float(opts.dst_a), -1};
    pass.state.op = {float(opts.op), -1};
    pass.state.op_alpha = {float(opts.op_a), -1};
    pass.state.col_mask = {float(opts.col_mask), -1};
    pass.state.ztest = {4.0f, -1};
    pass.state.zwrite = {opts.zwrite, -1};
    pass.state.cull = {0.0f, -1};
    pass.state.zclip = {1.0f, -1};
    pass.state.has_stencil = opts.has_stencil;
    if (opts.has_stencil) {
        pass.state.stencil_ref = {float(opts.st_ref), -1};
        pass.state.stencil_read_mask = {float(opts.st_read), -1};
        pass.state.stencil_write_mask = {float(opts.st_write), -1};
        pass.state.stencil_op.comp = {float(opts.st_comp), -1};
        pass.state.stencil_op.pass = {float(opts.st_pass), -1};
    }

    dev.next_vs_inputs.clear();
    if (!opts.vs_empty_reflection) {
        dev.next_vs_inputs.push_back({gfx::Semantic::Position, 0});
        dev.next_vs_inputs.push_back({gfx::Semantic::TexCoord, 0});
        if (opts.vs_reads_color) dev.next_vs_inputs.push_back({gfx::Semantic::Color, 0});
    }

    const CgProgram* cg = opts.cg_override;
    if (!cg && opts.attach_builtin_cg) cg = find_cg_program(shader_name, pass_idx, {});

    ProgramVariant vv;
    vv.key.shader = shader_name;
    vv.key.pass = pass_idx;
    vv.key.stage = gfx::Stage::Vertex;
    vv.cg = cg;
    vv.has_cg = (cg != nullptr);
    vv.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
    vv.canonical_object_transform = opts.canonical_batch;
    CBLayout cb;
    cb.name = "UnityPerDraw";
    cb.slot = 0;
    cb.size = 64;
    CBParam mvp;
    mvp.name = "unity_ObjectToWorld";
    mvp.prop = property_id("unity_ObjectToWorld");
    mvp.offset = 0;
    mvp.rows = 4;
    mvp.columns = 4;
    mvp.matrix = true;
    cb.params.push_back(mvp);
    vv.cbs.push_back(cb);
    pass.vs.variants.push_back(std::move(vv));

    ProgramVariant pv;
    pv.key.shader = shader_name;
    pv.key.pass = pass_idx;
    pv.key.stage = gfx::Stage::Fragment;
    pv.cg = cg;
    pv.has_cg = (cg != nullptr);
    if (!opts.missing_ps) {
        pv.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
    }
    pass.ps.variants.push_back(std::move(pv));

    dev.next_vs_inputs.clear();
    return pass;
}

Material* make_test_material(RecordingDevice& dev, const char* shader_name, const PassOpts& pass0,
                             const PassOpts* pass1 = nullptr) {
    auto* sh = new Shader();
    sh->name = shader_name;
    auto sd = std::make_shared<ShaderData>();
    sd->name = shader_name;
    sd->ok = true;
    sd->from_unity_builtin_resources = pass0.from_unity_builtin;
    SubShader sub;
    sub.passes.push_back(make_pass(dev, shader_name, 0, pass0));
    if (pass1) sub.passes.push_back(make_pass(dev, shader_name, 1, *pass1));
    sd->subshaders.push_back(std::move(sub));
    sh->data = std::move(sd);

    auto* mat = new Material();
    mat->name = shader_name;
    mat->shader = sh;
    mat->render_queue = 3000;
    return mat;
}

Texture2D* make_rgba8_tex() {
    auto* t = new Texture2D();
    t->width = 4;
    t->height = 4;
    t->texture_format = 4;  // RGBA32
    t->pixel_format = gfx::Format::RGBA8;
    t->pixels.assign(4 * 4 * 4, 255);
    t->dirty = true;
    return t;
}

Sprite* make_quad_sprite(Texture2D* tex) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->positions = {{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.5f, 0.5f, 0.0f}, {-0.5f, 0.5f, 0.0f}};
    sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    sp->bounds_center = {0, 0, 0};
    sp->bounds_extents = {0.5f, 0.5f, 0.01f};
    return sp;
}

Camera* make_ortho_camera() {
    auto* go = new GameObject();
    go->name = "Cam";
    auto* tr = new Transform();
    go->add_component(tr);
    tr->local_position = {0.0f, 0.0f, -10.0f};
    auto* cam = new Camera();
    go->add_component(cam);
    cam->orthographic = true;
    cam->orthographic_size = 5.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam->culling_mask = ~0u;
    cam->enabled = true;
    return cam;
}

SpriteRenderer* make_sprite_obj(Sprite* sp, Material* mat, const Color& col, float x = 0.0f) {
    auto* go = new GameObject();
    go->name = "Sprite";
    auto* tr = new Transform();
    go->add_component(tr);
    tr->local_position = {x, 0.0f, 0.0f};
    auto* sr = new SpriteRenderer();
    go->add_component(sr);
    sr->sprite = sp;
    sr->set_shared_material(0, mat);
    sr->color = col;
    sr->enabled = true;
    return sr;
}

void test_cached_draw_binding_stencil_override(RecordingDevice& dev) {
    PassOpts opts;
    opts.has_stencil = true;
    opts.st_ref = 0xf7;
    opts.st_read = 0xff;
    opts.st_write = 0xff;
    opts.st_comp = 3;  // Equal
    opts.st_pass = 2;  // Replace
    Material* mat = make_test_material(dev, "Sprites/Default", opts);

    gfx::DrawCall dc{};
    dc.index_count = 6;
    PropertySheet ov;
    CachedDrawBinding binding;

    // 1. Populate with a SpriteMask-style VisibleInsideMask StencilOverride.
    StencilOverride mask_in{};
    mask_in.stencil.enabled = true;
    mask_in.stencil.ref = 0x80;
    mask_in.stencil.read_mask = 0x80;
    mask_in.stencil.write_mask = 0x00;
    mask_in.stencil.front = {3, 0, 0, 0};  // Equal, Keep
    mask_in.stencil.back = {3, 0, 0, 0};

    set_stencil_override(&mask_in);
    dev.reset_counts();
    expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc),
           "CachedDrawBinding populates under StencilOverride");
    expect(binding.valid, "CachedDrawBinding remains valid under StencilOverride");
    expect_eq(dev.draw_calls, 1, "initial masked draw submitted");
    expect(dev.last_state.stencil.enabled && dev.last_state.stencil.ref == 0x80 &&
               dev.last_state.stencil.read_mask == 0x80 && dev.last_state.stencil.write_mask == 0 &&
               dev.last_state.stencil.front.comp == 3,
           "initial masked draw carries exact StencilOverride state");

    // 2. Cache hit with an identical value at a distinct stack address (no pointer aliasing).
    StencilOverride mask_in_copy = mask_in;
    set_stencil_override(&mask_in_copy);
    expect(cached_draw_binding_ready(binding, mat, nullptr, false),
           "CachedDrawBinding hits for value-equal StencilOverride at different address");
    expect(submit_draw_call_cached(binding, mat, nullptr, nullptr, Matrix4::identity(), false, dc),
           "CachedDrawBinding submits cached hit with nullptr overrides");
    expect_eq(dev.draw_calls, 2, "cached hit submitted draw");
    expect(dev.last_state.stencil.enabled && dev.last_state.stencil.ref == 0x80 &&
               dev.last_state.stencil.read_mask == 0x80 && dev.last_state.stencil.front.comp == 3,
           "cached hit preserves exact StencilOverride state");

    // 3. Changing stencil ref invalidates and cleanly switches.
    StencilOverride diff_ref = mask_in;
    diff_ref.stencil.ref = 0x40;
    set_stencil_override(&diff_ref);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing stencil ref invalidates CachedDrawBinding");
    expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc),
           "repopulates cleanly after ref change");
    expect(cached_draw_binding_ready(binding, mat, nullptr, false),
           "ready again after ref change repopulate");
    expect_eq(int(dev.last_state.stencil.ref), 0x40, "new stencil ref applied");

    // 4. Independent front and back face comp/pass/fail/zfail mutations all invalidate and switch cleanly.
    StencilOverride cur = diff_ref;
    auto check_face_mutation = [&](auto mutate, const char* label, auto verify_state) {
        mutate(cur);
        set_stencil_override(&cur);
        expect(!cached_draw_binding_ready(binding, mat, nullptr, false), label);
        expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc), label);
        expect(cached_draw_binding_ready(binding, mat, nullptr, false), label);
        expect(verify_state(dev.last_state.stencil), label);
    };
    check_face_mutation([](StencilOverride& s) { s.stencil.front.comp = 6; },
                        "front.comp mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.front.comp == 6 && st.back.comp == 3; });
    check_face_mutation([](StencilOverride& s) { s.stencil.front.pass = 2; },
                        "front.pass mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.front.pass == 2 && st.back.pass == 0; });
    check_face_mutation([](StencilOverride& s) { s.stencil.front.fail = 1; },
                        "front.fail mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.front.fail == 1 && st.back.fail == 0; });
    check_face_mutation([](StencilOverride& s) { s.stencil.front.zfail = 3; },
                        "front.zfail mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.front.zfail == 3 && st.back.zfail == 0; });
    check_face_mutation([](StencilOverride& s) { s.stencil.back.comp = 5; },
                        "back.comp mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.back.comp == 5 && st.front.comp == 6; });
    check_face_mutation([](StencilOverride& s) { s.stencil.back.pass = 4; },
                        "back.pass mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.back.pass == 4 && st.front.pass == 2; });
    check_face_mutation([](StencilOverride& s) { s.stencil.back.fail = 2; },
                        "back.fail mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.back.fail == 2 && st.front.fail == 1; });
    check_face_mutation([](StencilOverride& s) { s.stencil.back.zfail = 5; },
                        "back.zfail mutation invalidates and applies",
                        [](const gfx::StencilState& st) { return st.back.zfail == 5 && st.front.zfail == 3; });

    // 5. Changing read_mask / write_mask invalidates and switches.
    cur.stencil.read_mask = 0xC0;
    set_stencil_override(&cur);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing stencil read_mask invalidates CachedDrawBinding");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect_eq(int(dev.last_state.stencil.read_mask), 0xC0, "new stencil read_mask applied");

    cur.stencil.write_mask = 0x20;
    set_stencil_override(&cur);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing stencil write_mask invalidates CachedDrawBinding");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect_eq(int(dev.last_state.stencil.write_mask), 0x20, "new stencil write_mask applied");

    // 6. Changing color_off / depth_off invalidates and applies state.
    cur.color_off = true;
    cur.depth_off = true;
    set_stencil_override(&cur);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing color_off/depth_off invalidates CachedDrawBinding");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect_eq(int(dev.last_state.blend.write_mask), 0, "color_off clears write_mask");
    expect(dev.last_state.ztest == 8 && !dev.last_state.zwrite, "depth_off sets ZTest Always & ZWrite Off");

    // 7. Clearing g_stencil_override to nullptr invalidates and restores shader's own stencil with no leakage.
    set_stencil_override(nullptr);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "clearing g_stencil_override to nullptr invalidates CachedDrawBinding");
    expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc),
           "repopulates cleanly with nullptr override");
    expect(cached_draw_binding_ready(binding, mat, nullptr, false),
           "ready under nullptr override");
    expect(dev.last_state.stencil.enabled && dev.last_state.stencil.ref == 0xf7 &&
               dev.last_state.stencil.read_mask == 0xff && dev.last_state.stencil.write_mask == 0xff &&
               dev.last_state.blend.write_mask == 15,
           "shader's own stencil & color write mask restored without leakage");

    // 8. reserved_stencil transitions (0 -> 0xf0 -> 0) invalidate and mask/restore shader stencil bits.
    set_reserved_stencil_bits(0xf0);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "reserved_stencil 0 -> 0xf0 invalidates CachedDrawBinding");
    expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc),
           "repopulates cleanly with reserved_stencil 0xf0");
    expect(cached_draw_binding_ready(binding, mat, nullptr, false),
           "ready under reserved_stencil 0xf0");
    expect_eq(int(dev.last_state.stencil.ref), 0x07, "reserved_stencil masks shader ref");
    expect_eq(int(dev.last_state.stencil.read_mask), 0x0f, "reserved_stencil masks shader read_mask");
    expect_eq(int(dev.last_state.stencil.write_mask), 0x0f, "reserved_stencil masks shader write_mask");

    set_reserved_stencil_bits(0);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "reserved_stencil 0xf0 -> 0 invalidates CachedDrawBinding");
    expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc),
           "repopulates cleanly after clearing reserved_stencil");
    expect_eq(int(dev.last_state.stencil.ref), 0xf7, "clearing reserved_stencil restores shader ref");
    expect_eq(int(dev.last_state.stencil.read_mask), 0xff, "clearing reserved_stencil restores shader read_mask");
    expect_eq(int(dev.last_state.stencil.write_mask), 0xff, "clearing reserved_stencil restores shader write_mask");

    // 9. Non-null override with stencil.enabled == false differs from nullptr (disables shader stencil).
    StencilOverride disable_st{};
    disable_st.stencil.enabled = false;
    set_stencil_override(&disable_st);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "non-null disabled StencilOverride differs from nullptr");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect(!dev.last_state.stencil.enabled, "non-null disabled override disables shader stencil");
    set_stencil_override(nullptr);

    // 10. Missing-program parity: submit_draw_call_cached clears stale cache and returns false (matching
    //     uncached submit_draw_call), so UI mask tracking does not falsely record a pushed mask.
    {
        PassOpts no_ps;
        no_ps.missing_ps = true;
        Material* missing_mat = make_test_material(dev, "Custom/MissingPS", no_ps);
        dev.reset_counts();
        const bool uncached_ok = submit_draw_call(missing_mat, &ov, nullptr, Matrix4::identity(), false, dc);
        expect(!uncached_ok, "uncached submit_draw_call returns false on missing fragment program");
        expect(binding.valid, "binding starts valid before missing-program cached call");
        const bool cached_ok =
            submit_draw_call_cached(binding, missing_mat, &ov, nullptr, Matrix4::identity(), false, dc);
        expect(!cached_ok, "submit_draw_call_cached returns false on missing fragment program");
        expect(!binding.valid, "submit_draw_call_cached clears binding on missing fragment program");
        expect_eq(dev.draw_calls, 0, "missing fragment program emits zero draws");
        retire_object(missing_mat->shader);
        retire_object(missing_mat);
    }

    retire_object(mat->shader);
    retire_object(mat);
    flush_graveyard();
}

void test_zero_alpha_sprite_cull(RecordingDevice& dev) {
    Texture2D* tex = make_rgba8_tex();
    Sprite* sp = make_quad_sprite(tex);
    Camera* cam = make_ortho_camera();

    // 1. Verified built-in Sprites/Default (Blend One OneMinusSrcAlpha, ZWrite Off): color.a == 0 is culled.
    {
        PassOpts p;
        Material* mat = make_test_material(dev, "Sprites/Default", p);
        expect(material_allows_zero_alpha_sprite_cull(mat),
               "verified built-in Sprites/Default (One OneMinusSrcAlpha, ZWrite Off) allows zero-alpha cull");

        SpriteRenderer* sr_zero = make_sprite_obj(sp, mat, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f);
        dev.reset_counts();
        visibility_track_became_messages();
        visibility_note_render();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 0, "Sprites/Default color.a == 0.0f skips GPU draw");
        expect(renderer_is_visible(sr_zero),
               "zero-alpha culled sprite still updates visibility (Renderer.isVisible)");

        // Boundary bounded finite RGB (|c| <= 128.0f) with color.a == 0.0f IS culled.
        sr_zero->color = {128.0f, -128.0f, 0.0f, 0.0f};
        const float max_col[4] = {128.0f, -128.0f, 128.0f, 128.0f};
        mat->props.set_vector(property_id("_Color"), max_col);
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 0, "bounded |RGB| <= 128 and |_Color| <= 128 with color.a == 0 is culled");
        mat->props.clear();

        // Non-zero alpha draws normally.
        sr_zero->color = {1.0f, 1.0f, 1.0f, 0.25f};
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "Sprites/Default color.a > 0 draws normally");

        // Negative alpha is NOT culled (negative RGB * negative A yields positive premultiplied RGB).
        sr_zero->color = {-1.0f, -1.0f, -1.0f, -1.0f};
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "negative color.a is NOT culled");

        // Overflow-prone finite RGB (> 128.0f or 1e30f) is NOT culled (could overflow FP16/FP32 to Inf * 0 = NaN).
        sr_zero->color = {1e30f, 1.0f, 1.0f, 0.0f};
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "overflow-prone finite RGB (1e30f) with color.a == 0 is NOT culled");

        sr_zero->color = {129.0f, 1.0f, 1.0f, 0.0f};
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "above-bound finite RGB (129.0f) with color.a == 0 is NOT culled");

        // Non-finite RGB with color.a == 0 is NOT culled (Inf * 0 = NaN).
        sr_zero->color = {std::numeric_limits<float>::infinity(), 1.0f, 1.0f, 0.0f};
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "non-finite RGB with color.a == 0 is NOT culled");

        // Non-empty MaterialPropertyBlock is NOT culled.
        sr_zero->color = {1.0f, 1.0f, 1.0f, 0.0f};
        sr_zero->edit_property_block().set_float(property_id("_CustomParam"), 1.0f);
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "non-empty MaterialPropertyBlock is NOT culled");
        sr_zero->clear_property_block();

        // Overflow-prone and non-finite _Color on Material are NOT culled.
        const float big_col[4] = {1e30f, 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(property_id("_Color"), big_col);
        expect(!material_allows_zero_alpha_sprite_cull(mat), "overflow-prone material _Color (1e30f) disallows cull");
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "overflow-prone material _Color (1e30f) is NOT culled");

        const float above_col[4] = {200.0f, 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(property_id("_Color"), above_col);
        expect(!material_allows_zero_alpha_sprite_cull(mat), "above-bound material _Color (200.0f) disallows cull");

        const float inf_col[4] = {std::numeric_limits<float>::infinity(), 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(property_id("_Color"), inf_col);
        expect(!material_allows_zero_alpha_sprite_cull(mat), "non-finite material _Color disallows cull");
        mat->props.clear();

        // Active stencil-writing engine override prevents cull; read-only SpriteMask test allows cull.
        StencilOverride st_write{};
        st_write.stencil.enabled = true;
        st_write.stencil.ref = 0x80;
        st_write.stencil.read_mask = 0xff;
        st_write.stencil.write_mask = 0x80;
        st_write.stencil.front = {8, 2, 0, 0};
        st_write.stencil.back = {8, 2, 0, 0};
        set_stencil_override(&st_write);
        expect(!material_allows_zero_alpha_sprite_cull(mat),
               "stencil-writing StencilOverride disallows zero-alpha cull");

        StencilOverride st_read{};
        st_read.stencil.enabled = true;
        st_read.stencil.ref = 0x80;
        st_read.stencil.read_mask = 0x80;
        st_read.stencil.write_mask = 0x00;
        st_read.stencil.front = {3, 0, 0, 0};
        st_read.stencil.back = {3, 0, 0, 0};
        set_stencil_override(&st_read);
        expect(material_allows_zero_alpha_sprite_cull(mat),
               "read-only SpriteMask StencilOverride still allows zero-alpha cull");
        set_stencil_override(nullptr);

        retire_object(sr_zero->game_object);
        retire_object(mat->shader);
        retire_object(mat);
        flush_graveyard();
    }

    // 2. Provenance, reflection, blend, depth, stencil, and shader checks.
    {
        auto check_mat = [&](const char* shader_name, const PassOpts& opts, bool want_cull, const char* label) {
            Material* m = make_test_material(dev, shader_name, opts);
            expect_eq(material_allows_zero_alpha_sprite_cull(m), want_cull, label);
            SpriteRenderer* sr = make_sprite_obj(sp, m, {1.0f, 1.0f, 1.0f, 0.0f});
            dev.reset_counts();
            render_camera_scene_components(cam);
            expect_eq(dev.draw_calls, want_cull ? 0 : 1, label);
            retire_object(sr->game_object);
            retire_object(m->shader);
            retire_object(m);
            flush_graveyard();
        };

        PassOpts straight_alpha;
        straight_alpha.src = 5;
        straight_alpha.dst = 10;
        straight_alpha.src_a = 5;
        straight_alpha.dst_a = 10;
        check_mat("Sprites/Default", straight_alpha, true, "SrcAlpha OneMinusSrcAlpha culls zero-alpha");

        PassOpts additive;
        additive.src = 1;
        additive.dst = 1;
        additive.src_a = 1;
        additive.dst_a = 1;
        check_mat("Sprites/Default", additive, true, "One One additive culls zero-alpha");

        PassOpts src_alpha_add;
        src_alpha_add.src = 5;
        src_alpha_add.dst = 1;
        src_alpha_add.src_a = 5;
        src_alpha_add.dst_a = 1;
        check_mat("Sprites/Default", src_alpha_add, true, "SrcAlpha One additive culls zero-alpha");

        // Same-name custom shader (not from Unity built-in resources) must NOT be culled.
        PassOpts same_name_custom;
        same_name_custom.from_unity_builtin = false;
        check_mat("Sprites/Default", same_name_custom, false,
                  "same-name custom Sprites/Default (non-builtin provenance) preserves draw");

        // Empty VS reflection must NOT be culled.
        PassOpts empty_refl;
        empty_refl.vs_empty_reflection = true;
        check_mat("Sprites/Default", empty_refl, false, "empty VS reflection preserves zero-alpha draw");

        // Port Cg override on Sprites/Default must NOT be culled.
        CgProgram port_cg;
        port_cg.shader = "Sprites/Default";
        port_cg.pass = 0;
        port_cg.game = true;
        PassOpts port_override;
        port_override.cg_override = &port_cg;
        check_mat("Sprites/Default", port_override, false, "port Cg override preserves zero-alpha draw");

        PassOpts zwrite_on;
        zwrite_on.zwrite = 1.0f;
        check_mat("Sprites/Default", zwrite_on, false, "ZWrite On preserves zero-alpha draw");

        PassOpts stencil_wr;
        stencil_wr.has_stencil = true;
        stencil_wr.st_ref = 1;
        stencil_wr.st_write = 255;
        stencil_wr.st_comp = 8;
        stencil_wr.st_pass = 2;  // Replace
        check_mat("Sprites/Default", stencil_wr, false, "pass stencil write preserves zero-alpha draw");

        PassOpts opaque_blend;
        opaque_blend.src = 1;
        opaque_blend.dst = 0;  // One Zero
        opaque_blend.src_a = 1;
        opaque_blend.dst_a = 0;
        check_mat("Sprites/Default", opaque_blend, false, "Blend One Zero preserves zero-alpha draw");

        PassOpts mul_blend;
        mul_blend.src = 2;  // DstColor
        mul_blend.dst = 0;  // Zero
        mul_blend.src_a = 2;
        mul_blend.dst_a = 0;
        check_mat("Sprites/Default", mul_blend, false, "Blend DstColor Zero preserves zero-alpha draw");

        PassOpts sub_op;
        sub_op.src = 1;
        sub_op.dst = 1;
        sub_op.op = 1;  // Subtract
        check_mat("Sprites/Default", sub_op, false, "BlendOp Subtract preserves zero-alpha draw");

        PassOpts no_vcol;
        no_vcol.vs_reads_color = false;
        check_mat("Sprites/Default", no_vcol, false, "VS omitting COLOR semantic preserves zero-alpha draw");

        PassOpts custom_ok_state;
        check_mat("Custom/Dissolve", custom_ok_state, false, "non-builtin custom shader preserves zero-alpha draw");
        check_mat("Unlit/Texture", custom_ok_state, false, "Unlit/Texture preserves zero-alpha draw");
    }

    // 3. Sprites/Diffuse is intentionally excluded from zero-alpha culling (lighting/cookie inputs unvalidated).
    {
        PassOpts base;
        base.light_mode = "ForwardBase";
        PassOpts add_ok;
        add_ok.light_mode = "ForwardAdd";
        add_ok.src = 1;
        add_ok.dst = 1;
        add_ok.src_a = 1;
        add_ok.dst_a = 1;
        Material* m_diff = make_test_material(dev, "Sprites/Diffuse", base, &add_ok);
        expect(!material_allows_zero_alpha_sprite_cull(m_diff),
               "Sprites/Diffuse is excluded from zero-alpha culling");
        retire_object(m_diff->shader);
        retire_object(m_diff);
        flush_graveyard();
    }

    // 4. Floating-point sprite texture preserves zero-alpha draw.
    {
        Texture2D* ftex = make_rgba8_tex();
        ftex->pixel_format = gfx::Format::RGBA16F;
        ftex->texture_format = 17;  // RGBAHalf
        Sprite* fsp = make_quad_sprite(ftex);
        PassOpts p;
        Material* mat = make_test_material(dev, "Sprites/Default", p);
        SpriteRenderer* sr = make_sprite_obj(fsp, mat, {1.0f, 1.0f, 1.0f, 0.0f});
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "floating-point sprite texture preserves zero-alpha draw");
        retire_object(sr->game_object);
        retire_object(fsp);
        retire_object(ftex);
        retire_object(mat->shader);
        retire_object(mat);
        flush_graveyard();
    }

    // 5. Compaction in draw_scene_list: [visible_A, zero_alpha_B, visible_C] skips B and batches A+C into 1 draw.
    {
        PassOpts p;
        Material* mat = make_test_material(dev, "Sprites/Default", p);
        SpriteRenderer* sr_a = make_sprite_obj(sp, mat, {1.0f, 1.0f, 1.0f, 1.0f}, -2.0f);
        SpriteRenderer* sr_b = make_sprite_obj(sp, mat, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f);
        SpriteRenderer* sr_c = make_sprite_obj(sp, mat, {1.0f, 1.0f, 1.0f, 1.0f}, 2.0f);
        sr_a->sorting_order = 1;
        sr_b->sorting_order = 2;
        sr_c->sorting_order = 3;

        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "visible A and C batch into 1 draw across culled zero-alpha B");
        expect_eq(dev.last_index_count, uint32_t(12), "batched draw contains only A and C (12 indices, not 18)");

        retire_object(sr_a->game_object);
        retire_object(sr_b->game_object);
        retire_object(sr_c->game_object);
        retire_object(mat->shader);
        retire_object(mat);
        flush_graveyard();
    }

    // 6. Camera-level 0xf0 stencil reservation is preserved independently of zero-alpha culling and
    //    RADICAL_DRAW_LOG when the only masked sprite in the camera has color.a == 0.0f.
    {
        PassOpts default_opts;
        Material* mat_default = make_test_material(dev, "Sprites/Default", default_opts);

        PassOpts stencil_opts;
        stencil_opts.has_stencil = true;
        stencil_opts.st_ref = 0xf5;
        stencil_opts.st_read = 0xff;
        stencil_opts.st_write = 0xff;
        stencil_opts.st_comp = 3;  // Equal
        stencil_opts.st_pass = 2;  // Replace
        Material* mat_stencil = make_test_material(dev, "Custom/StencilUser", stencil_opts);

        auto* mask_go = new GameObject();
        auto* mask_tr = new Transform();
        mask_go->add_component(mask_tr);
        auto* sm = new SpriteMask();
        mask_go->add_component(sm);
        sm->sprite = sp;
        sm->set_shared_material(0, mat_default);
        sm->enabled = true;

        SpriteRenderer* sr_masked_zero = make_sprite_obj(sp, mat_default, {1.0f, 1.0f, 1.0f, 0.0f}, -1.0f);
        sr_masked_zero->mask_interaction = 1;  // VisibleInsideMask

        SpriteRenderer* sr_unmasked_stencil = make_sprite_obj(sp, mat_stencil, {1.0f, 1.0f, 1.0f, 1.0f}, 1.0f);
        sr_unmasked_stencil->mask_interaction = 0;

        auto run_and_verify = [&](bool with_draw_log, const char* tag) {
            const bool saved_log = draw_log::g_on;
            draw_log::g_on = with_draw_log;
            dev.reset_counts();
            render_camera_scene_components(cam);
            draw_log::g_on = saved_log;

            // Expect exactly 2 draws: 1 SpriteMask stencil write (color_off) + 1 unmasked stencil sprite
            // (zero-alpha masked sprite itself emits no draw).
            expect_eq(dev.draw_calls, 2, tag);
            if (dev.states.size() >= 2) {
                const gfx::PipelineState& mask_st = dev.states[0];
                const gfx::PipelineState& user_st = dev.states[1];
                expect(mask_st.stencil.enabled && mask_st.blend.write_mask == 0, tag);
                expect(user_st.stencil.enabled && user_st.blend.write_mask == 15, tag);
                // Camera reserved 0xf0 from SpriteMask, masking the unrelated stencil user's ref/read/write to 0x0f.
                expect_eq(int(user_st.stencil.ref), 0x05, tag);
                expect_eq(int(user_st.stencil.read_mask), 0x0f, tag);
                expect_eq(int(user_st.stencil.write_mask), 0x0f, tag);
            }
        };

        run_and_verify(false, "0xf0 stencil reservation preserved with compaction (RADICAL_DRAW_LOG=0)");
        run_and_verify(true, "0xf0 stencil reservation matches identically with RADICAL_DRAW_LOG=1");

        retire_object(sr_masked_zero->game_object);
        retire_object(sr_unmasked_stencil->game_object);
        retire_object(mask_go);
        retire_object(mat_stencil->shader);
        retire_object(mat_stencil);
        retire_object(mat_default->shader);
        retire_object(mat_default);
        flush_graveyard();
    }

    // 7. Split-alpha and secondary-texture sprites are excluded from zero-alpha culling
    //    (split-alpha sets _EnableExternalAlpha = 1 at draw time, which can toggle property-driven state).
    {
        PassOpts p;
        Material* mat = make_test_material(dev, "Sprites/Default", p);
        // Also test a pass whose ZWrite is driven by [_EnableExternalAlpha].
        mat->shader->data->subshaders[0].passes[0].state.zwrite = {0.0f, property_id("_EnableExternalAlpha")};

        Texture2D* alpha_tex = make_rgba8_tex();
        Sprite* sp_split = make_quad_sprite(tex);
        sp_split->alpha_texture = alpha_tex;
        SpriteRenderer* sr_split = make_sprite_obj(sp_split, mat, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f);
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "split-alpha sprite with color.a == 0 is NOT culled");
        if (!dev.states.empty()) {
            expect(dev.states[0].zwrite, "split-alpha ZWrite [_EnableExternalAlpha] writes depth");
        }
        retire_object(sr_split->game_object);
        retire_object(sp_split);
        retire_object(alpha_tex);

        Texture2D* sec_tex = make_rgba8_tex();
        Sprite* sp_sec = make_quad_sprite(tex);
        Sprite::SecondaryTexture st_entry{};
        st_entry.name = "_NormalMap";
        st_entry.texture = sec_tex;
        sp_sec->secondary_textures.push_back(st_entry);
        SpriteRenderer* sr_sec = make_sprite_obj(sp_sec, mat, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f);
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "secondary-texture sprite with color.a == 0 is NOT culled");
        retire_object(sr_sec->game_object);
        retire_object(sp_sec);
        retire_object(sec_tex);

        retire_object(mat->shader);
        retire_object(mat);
        flush_graveyard();
    }

    retire_object(cam->game_object);
    retire_object(sp);
    retire_object(tex);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    RecordingDevice dev;
    set_device_for_test(&dev);

    test_cached_draw_binding_stencil_override(dev);
    test_zero_alpha_sprite_cull(dev);

    clear_static_sprite_batches();
    set_device_for_test(nullptr);
    flush_graveyard();

    if (radical::test::g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", radical::test::g_failures);
        return 1;
    }
    std::printf("ALL PASSED\n");
    return 0;
}

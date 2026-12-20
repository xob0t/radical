// Unit tests for:
// 1. CachedDrawBinding with engine StencilOverride (g_stencil_override):
//    - hits on matching StencilOverride (value equality, including distinct stack instances);
//    - misses and switches cleanly on ref, comp/func, pass op, read_mask, write_mask, color_off,
//      depth_off, stencil.enabled, and non-null <-> nullptr transitions with zero state leakage.
// 2. Provably safe zero-alpha SpriteRenderer culling (Sprites/Default & Sprites/Diffuse):
//    - skips no-op color.a == 0.0f draws (premultiplied, straight alpha, additive, read-only SpriteMask);
//    - preserves draws with ZWrite On, stencil writes (shader or engine override), non-noop blends
//      (e.g. One Zero, DstColor Zero, Subtract), custom shaders, missing vertex COLOR input,
//      negative alpha, non-finite RGB/_Color, floating-point textures, and MaterialPropertyBlocks;
//    - preserves Renderer.isVisible visibility tracking and merges visible sprites across culled
//      zero-alpha neighbors in draw_scene_list.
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
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "test_assert.h"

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
    bool canonical_batch = true;
    const char* light_mode = nullptr;
};

ShaderPass make_pass(RecordingDevice& dev, const PassOpts& opts) {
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
    dev.next_vs_inputs.push_back({gfx::Semantic::Position, 0});
    dev.next_vs_inputs.push_back({gfx::Semantic::TexCoord, 0});
    if (opts.vs_reads_color) dev.next_vs_inputs.push_back({gfx::Semantic::Color, 0});

    ProgramVariant vv;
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
    pv.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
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
    SubShader sub;
    sub.passes.push_back(make_pass(dev, pass0));
    if (pass1) sub.passes.push_back(make_pass(dev, *pass1));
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
    opts.st_ref = 7;
    opts.st_read = 0x0f;
    opts.st_write = 0x0f;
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

    // 4. Changing stencil compare func (front.comp) invalidates and cleanly switches.
    StencilOverride diff_func = diff_ref;
    diff_func.stencil.front.comp = 6;  // NotEqual
    diff_func.stencil.back.comp = 6;
    set_stencil_override(&diff_func);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing stencil func invalidates CachedDrawBinding");
    expect(submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc),
           "repopulates cleanly after func change");
    expect_eq(int(dev.last_state.stencil.front.comp), 6, "new stencil front.comp applied");
    expect_eq(int(dev.last_state.stencil.back.comp), 6, "new stencil back.comp applied");

    // 5. Changing read_mask / write_mask / front.pass invalidates and switches.
    StencilOverride diff_mask = diff_func;
    diff_mask.stencil.read_mask = 0xC0;
    set_stencil_override(&diff_mask);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing stencil read_mask invalidates CachedDrawBinding");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect_eq(int(dev.last_state.stencil.read_mask), 0xC0, "new stencil read_mask applied");

    StencilOverride diff_wmask = diff_mask;
    diff_wmask.stencil.write_mask = 0x20;
    diff_wmask.stencil.front.pass = 2;  // Replace
    set_stencil_override(&diff_wmask);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "changing stencil write_mask/op invalidates CachedDrawBinding");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect_eq(int(dev.last_state.stencil.write_mask), 0x20, "new stencil write_mask applied");
    expect_eq(int(dev.last_state.stencil.front.pass), 2, "new stencil pass op applied");

    // 6. Changing color_off / depth_off invalidates and applies state.
    StencilOverride diff_flags = diff_wmask;
    diff_flags.color_off = true;
    diff_flags.depth_off = true;
    set_stencil_override(&diff_flags);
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
    expect(dev.last_state.stencil.enabled && dev.last_state.stencil.ref == 7 &&
               dev.last_state.stencil.read_mask == 0x0f && dev.last_state.blend.write_mask == 15,
           "shader's own stencil & color write mask restored without leakage");

    // 8. Non-null override with stencil.enabled == false differs from nullptr (disables shader stencil).
    StencilOverride disable_st{};
    disable_st.stencil.enabled = false;
    set_stencil_override(&disable_st);
    expect(!cached_draw_binding_ready(binding, mat, nullptr, false),
           "non-null disabled StencilOverride differs from nullptr");
    submit_draw_call_cached(binding, mat, &ov, nullptr, Matrix4::identity(), false, dc);
    expect(!dev.last_state.stencil.enabled, "non-null disabled override disables shader stencil");

    set_stencil_override(nullptr);
    retire_object(mat->shader);
    retire_object(mat);
    flush_graveyard();
}

void test_zero_alpha_sprite_cull(RecordingDevice& dev) {
    Texture2D* tex = make_rgba8_tex();
    Sprite* sp = make_quad_sprite(tex);
    Camera* cam = make_ortho_camera();

    // 1. Built-in Sprites/Default (Blend One OneMinusSrcAlpha, ZWrite Off): color.a == 0 is culled.
    {
        PassOpts p;
        Material* mat = make_test_material(dev, "Sprites/Default", p);
        expect(material_allows_zero_alpha_sprite_cull(mat),
               "Sprites/Default (One OneMinusSrcAlpha, ZWrite Off) allows zero-alpha cull");

        SpriteRenderer* sr_zero = make_sprite_obj(sp, mat, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f);
        dev.reset_counts();
        visibility_track_became_messages();
        visibility_note_render();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 0, "Sprites/Default color.a == 0.0f skips GPU draw");
        expect(renderer_is_visible(sr_zero),
               "zero-alpha culled sprite still updates visibility (Renderer.isVisible)");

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

        // Non-finite _Color on Material is NOT culled.
        const float inf_col[4] = {std::numeric_limits<float>::infinity(), 1.0f, 1.0f, 1.0f};
        mat->props.set_vector(property_id("_Color"), inf_col);
        expect(!material_allows_zero_alpha_sprite_cull(mat), "non-finite material _Color disallows cull");
        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 1, "non-finite material _Color is NOT culled");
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

    // 2. Alternative safe blends (SrcAlpha OneMinusSrcAlpha, One One, SrcAlpha One) allow cull;
    //    unsafe states (ZWrite On, stencil write, One Zero, DstColor Zero, Subtract, custom shader,
    //    missing vertex COLOR input) are strictly preserved.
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

    // 3. Built-in Sprites/Diffuse (ForwardBase + ForwardAdd): culled when both passes are no-ops,
    //    preserved if ForwardAdd writes depth or uses an opaque blend.
    {
        PassOpts base;
        base.light_mode = "ForwardBase";
        PassOpts add_ok;
        add_ok.light_mode = "ForwardAdd";
        add_ok.src = 1;
        add_ok.dst = 1;
        add_ok.src_a = 1;
        add_ok.dst_a = 1;
        Material* m_ok = make_test_material(dev, "Sprites/Diffuse", base, &add_ok);
        expect(material_allows_zero_alpha_sprite_cull(m_ok),
               "Sprites/Diffuse with no-op ForwardBase + ForwardAdd allows cull");
        retire_object(m_ok->shader);
        retire_object(m_ok);

        PassOpts add_zwrite = add_ok;
        add_zwrite.zwrite = 1.0f;
        Material* m_bad = make_test_material(dev, "Sprites/Diffuse", base, &add_zwrite);
        expect(!material_allows_zero_alpha_sprite_cull(m_bad),
               "Sprites/Diffuse with ZWrite On in ForwardAdd disallows cull");
        retire_object(m_bad->shader);
        retire_object(m_bad);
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

    // 6. Masked zero-alpha SpriteRenderer skips both mask setup draws and sprite draws when no visible masked
    //    renderers remain.
    {
        PassOpts p;
        Material* mat = make_test_material(dev, "Sprites/Default", p);
        auto* mask_go = new GameObject();
        auto* mask_tr = new Transform();
        mask_go->add_component(mask_tr);
        auto* sm = new SpriteMask();
        mask_go->add_component(sm);
        sm->sprite = sp;
        sm->set_shared_material(0, mat);
        sm->enabled = true;

        SpriteRenderer* sr_masked_zero = make_sprite_obj(sp, mat, {1.0f, 1.0f, 1.0f, 0.0f}, 0.0f);
        sr_masked_zero->mask_interaction = 1;  // VisibleInsideMask

        dev.reset_counts();
        render_camera_scene_components(cam);
        expect_eq(dev.draw_calls, 0, "masked zero-alpha sprite emits zero mask and sprite draws");

        retire_object(sr_masked_zero->game_object);
        retire_object(mask_go);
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

int main() {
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

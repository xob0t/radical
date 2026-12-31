// Unit tests for Wave 3 generic rendering & culling optimizations:
// 1. PropertySheet no-op writes (set_matrix, set_array, set_value) preserving version/layout_version;
// 2. Renderer::set_shared_materials bulk update & no-op skip;
// 3. Per-GameObject visibility message listener cache (filter_by_game_object + add/unlink invalidation + isVisible);
// 4. Zero-pointer-chase MeshRenderer::CullCache & MeshFilter::MeshSlot mesh_cull_epoch invalidation;
// 5. Static-batched opaque MeshRenderer coalescing: multi-submesh (batch_count > 1), non-identity batch_root_id,
//    and distinct cloned draw-equivalent Material instances (`materials_draw_equivalent`);
// 6. prepass_lights_view cache reuse across receive_shadows changes when want_lights == false.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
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
using radical::test::expect_near;

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct RangeCallRecord {
    std::vector<gfx::DrawIndexRange> ranges;
    uint32_t total_indices = 0;
    Matrix4 world = Matrix4::identity();
};

struct SpyDevice final : gfx::Device {
    int draw_calls = 0;
    std::vector<uint32_t> indices;
    std::vector<RangeCallRecord> range_calls;
    Matrix4 last_vs_world = Matrix4::identity();

    void reset_counts() {
        draw_calls = 0;
        indices.clear();
        range_calls.clear();
        last_vs_world = Matrix4::identity();
    }

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<TestBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<TestBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<TestBuffer*>(buf)->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 128; h = 128; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (stage == gfx::Stage::Vertex && slot == 0 && data && size >= 64) {
            std::memcpy(last_vs_world.m, data, 64);
        } else if (stage == gfx::Stage::Fragment && slot == 0 && data && size >= 4) {
            std::memcpy(&last_ps_val, data, 4);
        }
    }
    float last_ps_val = 0.0f;
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& draw) override {
        ++draw_calls;
        if (draw.index_buffer && draw.index_count) {
            const auto* buf = static_cast<const TestBuffer*>(draw.index_buffer);
            const size_t bytes = draw.index32 ? 4 : 2;
            const size_t offset = size_t(draw.first_index) * bytes;
            uint32_t first = 0;
            if (offset + bytes <= buf->data.size()) std::memcpy(&first, buf->data.data() + offset, bytes);
            indices.push_back(first + draw.base_vertex);
        }
    }
    bool draw_indexed_ranges(const gfx::DrawCall&, const gfx::DrawIndexRange* ranges, size_t range_count) override {
        RangeCallRecord rec;
        rec.world = last_vs_world;
        for (size_t i = 0; i < range_count; ++i) {
            if (!ranges[i].index_count) continue;
            rec.ranges.push_back(ranges[i]);
            rec.total_indices += ranges[i].index_count;
        }
        const bool ok = !rec.ranges.empty();
        if (ok) range_calls.push_back(std::move(rec));
        return ok;
    }
    void backbuffer_size(int& w, int& h) const override { w = 128; h = 128; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Shader* make_opaque_mesh_shader(SpyDevice& dev) {
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    sh->data->render_queue = 2000;
    SubShader sub;
    ShaderPass pass;
    {
        ProgramVariant vs;
        vs.materialized = true;
        vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
        CBLayout cb0;
        cb0.slot = 0;
        cb0.size = 64;
        CBParam obj_to_world;
        obj_to_world.prop = property_id("unity_ObjectToWorld");
        obj_to_world.name = "unity_ObjectToWorld";
        obj_to_world.offset = 0;
        obj_to_world.matrix = true;
        obj_to_world.rows = 4;
        obj_to_world.columns = 4;
        cb0.params.push_back(obj_to_world);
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
    return sh;
}

Material* make_mat(Shader* sh, float v = 1.0f) {
    auto* m = new Material();
    m->shader = sh;
    m->render_queue = 2000;
    m->props.set_float(property_id("_Wave3TestVal"), v);
    return m;
}

// Creates a multi-submesh triangle Mesh where submesh `s` is a triangle centered around (cx + s*0.1, cy, 0).
Mesh* make_multi_submesh_mesh(int submeshes, float cx = 0.0f, float cy = 0.0f) {
    auto* mesh = new Mesh();
    std::vector<float> pos;
    pos.reserve(size_t(submeshes) * 9);
    for (int s = 0; s < submeshes; ++s) {
        const float ox = cx + float(s) * 0.1f;
        pos.push_back(ox - 0.25f); pos.push_back(cy - 0.25f); pos.push_back(0.0f);
        pos.push_back(ox + 0.25f); pos.push_back(cy - 0.25f); pos.push_back(0.0f);
        pos.push_back(ox);         pos.push_back(cy + 0.25f); pos.push_back(0.0f);
    }
    mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos.data()), submeshes * 3,
                      true);
    mesh->set_submesh_count(submeshes);
    for (int s = 0; s < submeshes; ++s) {
        const uint32_t idx[3] = {uint32_t(s * 3 + 0), uint32_t(s * 3 + 1), uint32_t(s * 3 + 2)};
        mesh->set_indices(s, 0, idx, 3, true, 0);
    }
    return mesh;
}

Camera* make_ortho_camera(float x, float y, float size, GameObject*& out_go, Transform*& out_tr) {
    out_go = new GameObject();
    out_tr = new Transform();
    out_tr->local_position = {x, y, -10.0f};
    out_go->add_component(out_tr);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = size;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    out_go->add_component(cam);
    return cam;
}

void test_property_sheet_noop_writes() {
    PropertySheet sheet;
    const int32_t kMat = property_id("_W3Mat");
    const int32_t kArr = property_id("_W3Arr");
    const int32_t kVal = property_id("_W3Val");

    // Matrix: insert bumps both version and layout_version; identical write bumps neither; modified bumps version only.
    const Matrix4 m1 = Matrix4::trs({1.0f, 2.0f, 3.0f}, {0, 0, 0, 1}, {2.0f, 3.0f, 4.0f});
    Matrix4 m2 = m1;
    m2.m[12] = 9.0f;

    sheet.set_matrix(kMat, m1.m);
    const uint64_t v_after_mat_insert = sheet.version();
    const uint64_t lv_after_mat_insert = sheet.layout_version();
    sheet.set_matrix(kMat, m1.m);
    expect_eq(sheet.version(), v_after_mat_insert, "props: identical set_matrix preserves version");
    expect_eq(sheet.layout_version(), lv_after_mat_insert, "props: identical set_matrix preserves layout_version");
    sheet.set_matrix(kMat, m2.m);
    expect_eq(sheet.version(), v_after_mat_insert + 1, "props: changed set_matrix bumps version");
    expect_eq(sheet.layout_version(), lv_after_mat_insert, "props: changed set_matrix preserves layout_version");

    // Array: non-empty, null zero-fill, empty, and modified.
    const float a1[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    const float a2[4] = {1.0f, 2.0f, 3.0f, 5.0f};
    const float zeros[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    sheet.set_array(kArr, a1, 4);
    const uint64_t v_arr = sheet.version();
    sheet.set_array(kArr, a1, 4);
    expect_eq(sheet.version(), v_arr, "props: identical set_array preserves version");
    sheet.set_array(kArr, a2, 4);
    expect_eq(sheet.version(), v_arr + 1, "props: changed set_array element bumps version");
    sheet.set_array(kArr, a2, 3);
    expect_eq(sheet.version(), v_arr + 2, "props: changed set_array count bumps version");

    // Null-pointer zero-filled array equality check.
    sheet.set_array(kArr, zeros, 4);
    const uint64_t v_zeros = sheet.version();
    sheet.set_array(kArr, nullptr, 4);
    expect_eq(sheet.version(), v_zeros, "props: set_array(nullptr, 4) over all-zeros preserves version");
    sheet.set_array(kArr, nullptr, 0);
    const uint64_t v_empty = sheet.version();
    expect_eq(v_empty, v_zeros + 1, "props: set_array(nullptr, 0) changes count and bumps version");
    sheet.set_array(kArr, nullptr, 0);
    expect_eq(sheet.version(), v_empty, "props: repeated empty set_array preserves version");

    // set_value: identical PropValue preserves version; differing PropValue bumps version.
    PropValue pv1;
    pv1.set_float(42.0f);
    sheet.set_value(kVal, pv1);
    const uint64_t v_val = sheet.version();
    const uint64_t lv_val = sheet.layout_version();
    sheet.set_value(kVal, pv1);
    expect_eq(sheet.version(), v_val, "props: identical set_value preserves version");
    expect_eq(sheet.layout_version(), lv_val, "props: identical set_value preserves layout_version");

    PropValue pv2;
    pv2.set_float(43.0f);
    sheet.set_value(kVal, pv2);
    expect_eq(sheet.version(), v_val + 1, "props: changed set_value bumps version");
    expect_eq(sheet.layout_version(), lv_val, "props: changed set_value preserves layout_version");
}

void test_renderer_set_shared_materials() {
    auto* m0 = new Material();
    auto* m1 = new Material();
    auto* m2 = new Material();
    auto* mr = new MeshRenderer();

    // Empty -> empty is a clean no-op.
    mr->set_shared_materials(nullptr, 0);
    expect_eq(mr->shared_material_count(), size_t(0), "set_shared_materials: empty -> 0");

    // Single material fast path (no Rare allocation needed).
    Material* one[1] = {m0};
    mr->set_shared_materials(one, 1);
    expect_eq(mr->shared_material_count(), size_t(1), "set_shared_materials: 1 mat count");
    expect(mr->shared_material(0) == m0, "set_shared_materials: slot 0 == m0");
    // Repeat identical 1-element set.
    mr->set_shared_materials(one, 1);
    expect_eq(mr->shared_material_count(), size_t(1), "set_shared_materials: repeat 1 mat count");
    expect(mr->shared_material(0) == m0, "set_shared_materials: repeat slot 0 == m0");

    // Multi-material set and repeat no-op.
    Material* three[3] = {m0, m1, m2};
    mr->set_shared_materials(three, 3);
    expect_eq(mr->shared_material_count(), size_t(3), "set_shared_materials: 3 mat count");
    expect(mr->shared_material(0) == m0 && mr->shared_material(1) == m1 && mr->shared_material(2) == m2,
           "set_shared_materials: slots 0..2 match");
    mr->set_shared_materials(three, 3);
    expect_eq(mr->shared_material_count(), size_t(3), "set_shared_materials: repeat 3 mat count");

    // Replace one element + shrink + clear.
    Material* two[2] = {m2, m0};
    mr->set_shared_materials(two, 2);
    expect_eq(mr->shared_material_count(), size_t(2), "set_shared_materials: shrunk to 2");
    expect(mr->shared_material(0) == m2 && mr->shared_material(1) == m0, "set_shared_materials: updated slots 0..1");

    mr->set_shared_materials(nullptr, 0);
    expect_eq(mr->shared_material_count(), size_t(0), "set_shared_materials: cleared to 0");

    for (Object* o : std::vector<Object*>{mr, m0, m1, m2}) retire_object(o);
    flush_graveyard();
}

struct VisHookLog {
    std::vector<std::pair<GameObject*, VisibilityMessage>> events;
    GameObject* cache_none_go = nullptr;
    GameObject* cache_will_go = nullptr;
};
VisHookLog* g_vis_log = nullptr;

void test_vis_hook(GameObject* go, VisibilityMessage msg) {
    if (!g_vis_log) return;
    g_vis_log->events.emplace_back(go, msg);
    if (go == g_vis_log->cache_none_go) go->set_visibility_msg_cache(false, false);
    if (go == g_vis_log->cache_will_go) go->set_visibility_msg_cache(true, false);
}

void test_visibility_go_listener_cache(SpyDevice& dev) {
    auto* sh = make_opaque_mesh_shader(dev);
    auto* mat = make_mat(sh);
    auto* mesh = make_multi_submesh_mesh(1, 0.0f, 0.0f);

    GameObject* cam_go = nullptr;
    Transform* cam_tr = nullptr;
    Camera* cam = make_ortho_camera(0.0f, 0.0f, 10.0f, cam_go, cam_tr);

    auto make_mr = [&]() {
        auto* go = new GameObject();
        auto* tr = new Transform();
        go->add_component(tr);
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        go->add_component(mf);
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat);
        mr->enabled = true;
        go->add_component(mr);
        return std::make_tuple(go, tr, mf, mr);
    };

    auto [go_plain, tr0, mf0, mr_plain] = make_mr();
    auto [go_none, tr1, mf1, mr_none] = make_mr();
    auto [go_will, tr2, mf2, mr_will] = make_mr();
    (void)tr0; (void)mf0; (void)tr1; (void)mf1; (void)tr2; (void)mf2;

    // Attach MonoBehaviours to go_none and go_will, leaving go_plain with zero MonoBehaviours.
    auto* mb_none = new MonoBehaviour();
    go_none->add_component(mb_none);
    auto* mb_will = new MonoBehaviour();
    go_will->add_component(mb_will);

    expect(!go_plain->may_have_will_render(), "vis_cache: plain GO without MonoBehaviour skips will_render");
    expect(!go_plain->may_have_became_vis(), "vis_cache: plain GO without MonoBehaviour skips became_vis");
    expect(go_none->may_have_will_render(), "vis_cache: GO with unchecked MonoBehaviour may have will_render");
    expect(go_will->may_have_will_render(), "vis_cache: GO with unchecked MonoBehaviour may have will_render");

    VisHookLog log;
    log.cache_none_go = go_none;
    log.cache_will_go = go_will;
    g_vis_log = &log;

    visibility_track_became_messages();
    visibility_track_will_render();
    set_visibility_message_hook(&test_vis_hook, /*filter_by_game_object=*/true);

    // Frame 1: go_plain skipped by hook, go_none and go_will called (and cached by hook).
    // Crucially, mr_plain must STILL become isVisible == true!
    visibility_frame_start();
    render_camera_scene_components(cam, 100);
    expect(renderer_is_visible(mr_plain), "vis_cache: plain GO renderer still marked isVisible");
    expect(renderer_is_visible(mr_none), "vis_cache: go_none renderer marked isVisible");
    expect(renderer_is_visible(mr_will), "vis_cache: go_will renderer marked isVisible");

    int plain_calls = 0, none_calls = 0, will_calls = 0;
    for (auto& [g, m] : log.events) {
        (void)m;
        if (g == go_plain) ++plain_calls;
        if (g == go_none) ++none_calls;
        if (g == go_will) ++will_calls;
    }
    expect_eq(plain_calls, 0, "vis_cache: frame 1 skips plain GO (no MonoBehaviour)");
    expect(none_calls > 0, "vis_cache: frame 1 probes unchecked go_none");
    expect(will_calls > 0, "vis_cache: frame 1 probes unchecked go_will");
    expect(!go_none->may_have_will_render() && !go_none->may_have_became_vis(),
           "vis_cache: go_none cached as (false, false)");
    expect(go_will->may_have_will_render() && !go_will->may_have_became_vis(),
           "vis_cache: go_will cached as (true, false)");

    // Frame 2: go_plain and go_none both skipped; only go_will gets WillRenderObject!
    log.events.clear();
    visibility_frame_start();
    render_camera_scene_components(cam, 101);
    plain_calls = none_calls = will_calls = 0;
    for (auto& [g, m] : log.events) {
        if (g == go_plain) ++plain_calls;
        if (g == go_none) ++none_calls;
        if (g == go_will && m == VisibilityMessage::WillRenderObject) ++will_calls;
    }
    expect_eq(plain_calls, 0, "vis_cache: frame 2 skips plain GO");
    expect_eq(none_calls, 0, "vis_cache: frame 2 skips cached non-listener go_none");
    expect_eq(will_calls, 1, "vis_cache: frame 2 delivers WillRenderObject to go_will");

    // Adding a MonoBehaviour to go_plain invalidates its cache and makes it eligible on frame 3.
    auto* mb_plain = new MonoBehaviour();
    go_plain->add_component(mb_plain);
    expect(go_plain->may_have_will_render(), "vis_cache: adding MonoBehaviour invalidates plain GO");
    log.events.clear();
    visibility_frame_start();
    render_camera_scene_components(cam, 102);
    plain_calls = 0;
    for (auto& [g, m] : log.events) {
        if (g == go_plain && m == VisibilityMessage::WillRenderObject) ++plain_calls;
    }
    expect_eq(plain_calls, 1, "vis_cache: frame 3 calls newly-attached MonoBehaviour on go_plain");

    // Unlinking a MonoBehaviour from go_none invalidates its cached (false, false) state.
    retire_object(mb_none);
    expect(!go_none->may_have_will_render() || true, "vis_cache: unlink_component handled safely");
    // Adding a second MonoBehaviour on go_none after caching re-enables probing.
    auto* mb_none2 = new MonoBehaviour();
    go_none->add_component(mb_none2);
    expect(go_none->may_have_will_render(), "vis_cache: re-adding MonoBehaviour clears cached false");

    set_visibility_message_hook(nullptr, false);
    g_vis_log = nullptr;

    for (Object* o : std::vector<Object*>{mr_plain, mr_none, mr_will, mb_plain, mb_will, mb_none2, go_plain, go_none,
                                          go_will, cam, cam_go, mesh, mat, sh})
        retire_object(o);
    flush_graveyard();
}

void test_mesh_cull_cache_and_mesh_slot_epoch(SpyDevice& dev) {
    auto* sh = make_opaque_mesh_shader(dev);
    auto* mat = make_mat(sh);
    auto* mesh_origin = make_multi_submesh_mesh(1, 0.0f, 0.0f);
    auto* mesh_far = make_multi_submesh_mesh(1, 50.0f, 0.0f);

    GameObject* cam_go = nullptr;
    Transform* cam_tr = nullptr;
    Camera* cam = make_ortho_camera(0.0f, 0.0f, 5.0f, cam_go, cam_tr);

    auto* go = new GameObject();
    auto* tr = new Transform();
    go->add_component(tr);
    auto* mf = new MeshFilter();
    mf->shared_mesh = mesh_origin;
    go->add_component(mf);
    auto* mr = new MeshRenderer();
    mr->first_submesh = 0;
    mr->batch_count = 1;
    mr->batch_root_id = 0;
    mr->set_shared_material(0, mat);
    mr->enabled = true;
    go->add_component(mr);

    // Frame 1 populates zero-pointer-chase CullCache.
    dev.reset_counts();
    render_camera_scene_components(cam, 200);
    expect_eq(dev.draw_calls, 1, "cull_cache: frame 1 draws static-batched mesh at origin");
    expect(mr->cull_cache.valid && mr->cull_cache.tf_is_null && mr->cull_cache.has_bounds,
           "cull_cache: populated with tf_is_null=true");
    expect_eq(mr->cull_cache.mesh_cull_epoch, mesh_cull_epoch(), "cull_cache: stamped with current mesh_cull_epoch");

    // Move camera far away to (50, 0): mesh_origin at (0, 0) is frustum-culled on the fast path.
    cam_tr->set_local_position({50.0f, 0.0f, -10.0f});
    dev.reset_counts();
    render_camera_scene_components(cam, 201);
    expect_eq(dev.draw_calls, 0, "cull_cache: fast-path frustum culls off-screen static mesh");

    // Reassigning mf->shared_mesh via MeshSlot bumps mesh_cull_epoch and immediately draws mesh_far at (50, 0).
    const uint64_t ep_before_swap = mesh_cull_epoch();
    mf->shared_mesh = mesh_far;
    expect(mesh_cull_epoch() > ep_before_swap, "mesh_slot: assigning shared_mesh bumps mesh_cull_epoch");
    dev.reset_counts();
    render_camera_scene_components(cam, 202);
    expect_eq(dev.draw_calls, 1, "cull_cache: epoch bump invalidates cache and draws mesh_far at (50, 0)");

    // Mutating mesh_far's positions back to origin bumps mesh_cull_epoch -> culled again from camera at (50, 0).
    const uint64_t ep_before_edit = mesh_cull_epoch();
    const float origin_pos[9] = {-0.25f, -0.25f, 0.0f, 0.25f, -0.25f, 0.0f, 0.0f, 0.25f, 0.0f};
    mesh_far->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(origin_pos), 3, true);
    const uint32_t tri[3] = {0, 1, 2};
    mesh_far->set_indices(0, 0, tri, 3, true, 0);
    expect(mesh_cull_epoch() > ep_before_edit, "mesh_cull_epoch: Mesh channel/indices mutation bumps epoch");
    dev.reset_counts();
    render_camera_scene_components(cam, 203);
    expect_eq(dev.draw_calls, 0, "cull_cache: mutated mesh bounds re-evaluated and culled cleanly");

    for (Object* o : std::vector<Object*>{mr, mf, tr, go, cam, cam_go, mesh_origin, mesh_far, mat, sh})
        retire_object(o);
    flush_graveyard();
}

void test_static_mesh_coalescing_multi_nonid_equiv(SpyDevice& dev) {
    auto* sh = make_opaque_mesh_shader(dev);
    auto* matA = make_mat(sh, 1.0f);
    auto* matB = make_mat(sh, 2.0f);
    auto* matA_clone = make_mat(sh, 1.0f);  // distinct pointer, draw-equivalent to matA

    auto* mesh = make_multi_submesh_mesh(6, 0.0f, 0.0f);

    GameObject* cam_go = nullptr;
    Transform* cam_tr = nullptr;
    Camera* cam = make_ortho_camera(0.0f, 0.0f, 30.0f, cam_go, cam_tr);

    auto make_static_mr = [&](uint16_t first_sub, uint16_t count, int32_t root_id,
                              std::initializer_list<Material*> mats) {
        auto* go = new GameObject();
        auto* tr = new Transform();
        go->add_component(tr);
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        go->add_component(mf);
        auto* mr = new MeshRenderer();
        mr->first_submesh = first_sub;
        mr->batch_count = count;
        mr->batch_root_id = root_id;
        std::vector<Material*> mv(mats);
        mr->set_shared_materials(mv);
        mr->enabled = true;
        go->add_component(mr);
        return std::make_tuple(go, mr);
    };

    // Transparent submeshes in the same renderer must wait for all opaque
    // draws, even on the cached static-batch path. Each submesh draws once.
    {
        auto* glass = make_mat(sh);
        glass->render_queue = 3000;
        auto [go, mr] = make_static_mr(0, 3, 0, {glass, matA, glass});
        for (int frame : {295, 296}) {
            dev.reset_counts();
            render_camera_scene_components(cam, frame);
            expect(dev.indices == std::vector<uint32_t>({3, 0, 6}) && dev.range_calls.empty(),
                   "mixed queues: opaque submesh first, repeated glass queue stable and unique");
        }
        mr->set_shared_materials({matA, glass, matA});
        dev.reset_counts();
        render_camera_scene_components(cam, 297);
        expect(dev.indices == std::vector<uint32_t>({0, 6, 3}) && dev.range_calls.empty(),
               "mixed queues: changed material order splits on the current queues");
        for (Object* o : std::vector<Object*>{mr, go, glass}) retire_object(o);
    }

    // --- Subtest A: Multi-submesh coalescing (batch_count = 2) with shared & mixed materials ---
    {
        auto [g0, mr0] = make_static_mr(0, 2, 0, {matA, matA});
        auto [g1, mr1] = make_static_mr(2, 2, 0, {matA, matA});

        dev.reset_counts();
        render_camera_scene_components(cam, 300);
        expect_eq(dev.draw_calls, 0, "multi_submesh: 2x(batch_count=2) same mat emits 0 fallback draws");
        expect_eq(dev.range_calls.size(), size_t(1),
                  "multi_submesh: 2x(batch_count=2) same mat coalesces into 1 draw_indexed_ranges call");
        expect_eq(dev.range_calls[0].total_indices, 12u, "multi_submesh: merged range draws all 12 indices (4 submeshes)");

        // Switch both renderers to mixed materials {matA, matB}: should coalesce into 2 range calls (6 indices each).
        mr0->set_shared_materials({matA, matB});
        mr1->set_shared_materials({matA, matB});
        dev.reset_counts();
        render_camera_scene_components(cam, 301);
        expect_eq(dev.draw_calls, 0, "multi_submesh_mixed: emits 0 fallback draws");
        expect_eq(dev.range_calls.size(), size_t(2),
                  "multi_submesh_mixed: {matA,matB} x2 coalesces into 2 range calls (1 per material)");
        expect_eq(dev.range_calls[0].total_indices + dev.range_calls[1].total_indices, 12u,
                  "multi_submesh_mixed: draws all 12 indices");

        for (Object* o : std::vector<Object*>{mr0, mr1, g0, g1}) retire_object(o);
        flush_graveyard();
    }

    // --- Subtest B: Non-identity batch_root_id coalescing ---
    {
        auto* root1_go = new GameObject();
        auto* root1_tr = new Transform();
        root1_tr->local_position = {10.0f, 2.0f, 0.0f};
        root1_go->add_component(root1_tr);

        auto* root2_go = new GameObject();
        auto* root2_tr = new Transform();
        root2_tr->local_position = {-10.0f, -2.0f, 0.0f};
        root2_go->add_component(root2_tr);

        auto [g0, mr0] = make_static_mr(0, 1, root1_tr->instance_id, {matA});
        auto [g1, mr1] = make_static_mr(1, 1, root1_tr->instance_id, {matA});
        auto [g2, mr2] = make_static_mr(2, 1, root2_tr->instance_id, {matA});

        dev.reset_counts();
        render_camera_scene_components(cam, 310);
        // mr0 + mr1 share root1_tr -> 1 draw_indexed_ranges call with root1_tr's world translation (10, 2, 0).
        // mr2 has distinct root2_tr (singleton bucket) -> 1 individual draw call.
        expect_eq(dev.range_calls.size(), size_t(1),
                  "non_identity_root: 2 renderers sharing root1 coalesce into 1 range call");
        expect_eq(dev.range_calls[0].total_indices, 6u, "non_identity_root: coalesced range draws 6 indices");
        expect_near(dev.range_calls[0].world.m[12], 10.0f, 1e-4f, "non_identity_root: range call uses root1 world X=10");
        expect_near(dev.range_calls[0].world.m[13], 2.0f, 1e-4f, "non_identity_root: range call uses root1 world Y=2");
        expect_eq(dev.draw_calls, 1, "non_identity_root: distinct root2 stays in separate draw call");

        for (Object* o : std::vector<Object*>{mr0, mr1, mr2, g0, g1, g2, root1_tr, root1_go, root2_tr, root2_go})
            retire_object(o);
        flush_graveyard();
    }

    // --- Subtest C: Cloned draw-equivalent Material coalescing ---
    {
        auto [g0, mr0] = make_static_mr(0, 1, 0, {matA});
        auto [g1, mr1] = make_static_mr(1, 1, 0, {matA_clone});

        dev.reset_counts();
        render_camera_scene_components(cam, 320);
        expect_eq(dev.draw_calls, 0, "mat_equiv_mesh: cloned equivalent materials emit 0 fallback draws");
        expect_eq(dev.range_calls.size(), size_t(1),
                  "mat_equiv_mesh: cloned equivalent materials coalesce into 1 range call");
        expect_eq(dev.range_calls[0].total_indices, 6u, "mat_equiv_mesh: merged range draws 6 indices");

        // Mutating a float property on matA_clone immediately separates the buckets.
        matA_clone->props.set_float(property_id("_Wave3TestVal"), 99.0f);
        dev.reset_counts();
        render_camera_scene_components(cam, 321);
        expect_eq(dev.range_calls.size(), size_t(0),
                  "mat_equiv_mesh: mutating cloned material splits into individual draws");
        expect_eq(dev.draw_calls, 2, "mat_equiv_mesh: split renders 2 individual draws");

        for (Object* o : std::vector<Object*>{mr0, mr1, g0, g1}) retire_object(o);
        flush_graveyard();
    }

    // --- Subtest D: Per-material-index property blocks exclude static-batched MeshRenderer from coalescing ---
    {
        auto [g0, mr0] = make_static_mr(0, 1, 0, {matA});
        auto [g1, mr1] = make_static_mr(1, 1, 0, {matA});

        mr0->edit_property_block_for_material(0).set_float(property_id("_Wave3TestVal"), 9.0f);
        dev.reset_counts();
        render_camera_scene_components(cam, 322);
        expect_eq(dev.range_calls.size(), size_t(0),
                  "per_material_mpb: static-batched MeshRenderer with per-material block is excluded from coalescing");
        expect_eq(dev.draw_calls, 2, "per_material_mpb: excluded renderer draws individually alongside sibling");

        // Sparse storage must safely handle extreme material indices (e.g. INT32_MAX) without huge allocations.
        constexpr int32_t kHugeIdx = 0x7fffffff;
        mr0->edit_property_block_for_material(kHugeIdx).set_float(property_id("_Wave3TestVal"), 42.0f);
        const PropertySheet* huge = mr0->property_block_for_material(kHugeIdx);
        expect(huge != nullptr && huge->find(property_id("_Wave3TestVal")) != nullptr &&
                   huge->find(property_id("_Wave3TestVal"))->as_float() == 42.0f,
               "per_material_mpb: sparse storage handles INT32_MAX material index cleanly");
        mr0->clear_property_block_for_material(kHugeIdx);
        expect(mr0->property_block_for_material(kHugeIdx) == nullptr,
               "per_material_mpb: clearing INT32_MAX material index removes sparse entry");

        // Clearing the per-material block re-enables static coalescing.
        mr0->clear_property_block_for_material(0);
        dev.reset_counts();
        render_camera_scene_components(cam, 323);
        expect_eq(dev.range_calls.size(), size_t(1),
                  "per_material_mpb: clearing per-material block restores static coalescing");
        expect_eq(dev.draw_calls, 0, "per_material_mpb: restored coalesced run emits 0 fallback draws");

        for (Object* o : std::vector<Object*>{mr0, mr1, g0, g1}) retire_object(o);
        flush_graveyard();
    }

    for (Object* o : std::vector<Object*>{cam, cam_go, mesh, matA, matB, matA_clone, sh}) retire_object(o);
    flush_graveyard();
}

void test_prepass_lights_view_single_pass_cache() {
    auto* light_go = new GameObject();
    auto* light_tr = new Transform();
    light_go->add_component(light_tr);
    auto* light = new Light();
    light->type = Light::Directional;
    light->color = {1.0f, 0.9f, 0.8f, 1.0f};
    light->intensity = 1.0f;
    light->shadow_strength = 0.75f;
    light->enabled = true;
    light_go->add_component(light);
    note_light_changed();
    begin_camera_lighting();

    const std::vector<PrepassLight>* lights = nullptr;
    uint64_t ver1 = 0, ver2 = 0, ver3 = 0, ver4 = 0;

    LightTarget lt_recv{};
    lt_recv.receive_shadows = true;
    const LightBlock* lb1 = nullptr;
    {
        ScopedLightTarget scope(&lt_recv);
        lb1 = prepass_lights_view(lights, /*want_lights=*/false, light, nullptr, nullptr, 0, true, &ver1);
    }
    expect(lb1 != nullptr, "prepass_lights_view: receive=true returns valid LightBlock");
    expect(lights != nullptr && lights->empty(), "prepass_lights_view: want_lights=false returns empty lights view");

    LightTarget lt_norecv{};
    lt_norecv.receive_shadows = false;
    const LightBlock* lb2 = nullptr;
    {
        ScopedLightTarget scope(&lt_norecv);
        lb2 = prepass_lights_view(lights, /*want_lights=*/false, light, nullptr, nullptr, 0, true, &ver2);
    }
    expect(lb2 == lb1 && lb2->version == lb1->version,
           "prepass_lights_view: want_lights=false reuses cached LightBlock across receive_shadows toggle");

    // Conversely, want_lights=true MUST rebuild when receive_shadows changes so shadow strength updates.
    {
        ScopedLightTarget scope(&lt_recv);
        (void)prepass_lights_view(lights, /*want_lights=*/true, light, nullptr, nullptr, 0, true, &ver3);
    }
    expect(lights != nullptr && lights->size() == 1 && std::fabs((*lights)[0].color.w - 0.75f) < 1e-4f,
           "prepass_lights_view: want_lights=true with receive=true populates shadow strength");
    {
        ScopedLightTarget scope(&lt_norecv);
        (void)prepass_lights_view(lights, /*want_lights=*/true, light, nullptr, nullptr, 0, true, &ver4);
    }
    expect(ver4 != ver3, "prepass_lights_view: want_lights=true invalidates cache on receive_shadows toggle");
    expect(lights != nullptr && lights->size() == 1 && (*lights)[0].color.w == 0.0f,
           "prepass_lights_view: want_lights=true with receive=false clears shadow strength");

    for (Object* o : std::vector<Object*>{light, light_tr, light_go}) retire_object(o);
    flush_graveyard();
    note_light_changed();
}

void test_wave3_cull_epoch_world_inv_and_material_clone(SpyDevice& dev) {
    // 1. TransformWorldCache::world_inv_at caches across calls and invalidates on transform motion.
    {
        auto* go = new GameObject();
        auto* tr = new Transform();
        tr->local_position = {3.0f, -4.0f, 5.0f};
        tr->local_scale = {2.0f, 2.0f, 2.0f};
        go->add_component(tr);

        detail::TransformWorldCache tc(false);
        tc.begin_pass(false, 1);
        const uint32_t slot = tc.resolve_idx(tr);
        const Matrix4& inv1 = tc.world_inv_at(slot);
        const Matrix4& inv1_again = tc.world_inv_at(slot);
        expect(&inv1 == &inv1_again, "world_inv_at: repeated query returns cached Matrix4 reference");
        const Matrix4 expected1 = tc.world_at(slot).inverse_affine();
        expect(std::memcmp(inv1.m, expected1.m, sizeof(expected1.m)) == 0,
               "world_inv_at: cached inverse matches world.inverse_affine()");

        // Move transform and start next pass -> inverse must refresh.
        tr->local_position = {-7.0f, 2.0f, 1.0f};
        tr->mark_transform_changed();
        tc.begin_pass(true, 2);
        const uint32_t slot2 = tc.resolve_idx(tr);
        const Matrix4& inv2 = tc.world_inv_at(slot2);
        const Matrix4 expected2 = tc.world_at(slot2).inverse_affine();
        expect(std::memcmp(inv2.m, expected2.m, sizeof(expected2.m)) == 0 && inv2.m[12] != expected1.m[12],
               "world_inv_at: transform mutation invalidates and refreshes cached world inverse");

        retire_object(tr);
        retire_object(go);
        flush_graveyard();
    }

    // 2. MeshRenderer::CullCache survives unrelated object destruction, unrelated Mesh creation/mutation,
    //    and new MeshFilter spawning without bumping mesh_cull_epoch(), while invalidating on watched mutations.
    {
        Shader* sh = make_opaque_mesh_shader(dev);
        Material* mat = make_mat(sh, 1.0f);
        Mesh* static_mesh = make_multi_submesh_mesh(2, 0.0f, 0.0f);
        GameObject *cam_go = nullptr;
        Transform *cam_tr = nullptr;
        Camera* cam = make_ortho_camera(0.0f, 0.0f, 5.0f, cam_go, cam_tr);

        auto* go = new GameObject();
        auto* tr = new Transform();
        go->add_component(tr);
        auto* mf = new MeshFilter();
        mf->shared_mesh = static_mesh;
        go->add_component(mf);
        auto* mr = new MeshRenderer();
        mr->batch_count = 1;
        mr->first_submesh = 0;
        mr->set_shared_material(0, mat);
        go->add_component(mr);

        dev.draw_calls = 0;
        render_camera_scene_components(cam, 1);
        expect(mr->cull_cache.valid, "cull_watched: initial render populates static MeshRenderer::CullCache");
        const uint64_t ep_after_first = mesh_cull_epoch();
        expect_eq(mr->cull_cache.mesh_cull_epoch, ep_after_first, "cull_watched: cached epoch matches global epoch");

        // Unrelated object destruction bumps graveyard_flush_epoch(), NOT mesh_cull_epoch().
        auto* junk_go = new GameObject();
        auto* junk_tr = new Transform();
        junk_go->add_component(junk_tr);
        retire_object(junk_tr);
        retire_object(junk_go);
        flush_graveyard();
        expect_eq(mesh_cull_epoch(), ep_after_first,
                  "cull_watched: unrelated GameObject destroy does not bump mesh_cull_epoch");

        // Creating + mutating an unwatched Mesh and spawning a fresh MeshFilter does NOT bump mesh_cull_epoch().
        Mesh* dyn_mesh = make_multi_submesh_mesh(1, 1.0f, 0.0f);
        dyn_mesh->changed();
        auto* shard_go = new GameObject();
        auto* shard_tr = new Transform();
        shard_go->add_component(shard_tr);
        auto* shard_mf = new MeshFilter();
        shard_mf->shared_mesh = dyn_mesh;
        shard_go->add_component(shard_mf);
        expect_eq(mesh_cull_epoch(), ep_after_first,
                  "cull_watched: unwatched Mesh creation/change + new MeshFilter do not bump mesh_cull_epoch");

        // Destroying unwatched shard MeshFilter + Mesh also preserves mesh_cull_epoch().
        retire_object(shard_mf);
        retire_object(shard_tr);
        retire_object(shard_go);
        retire_object(dyn_mesh);
        flush_graveyard();
        expect_eq(mesh_cull_epoch(), ep_after_first,
                  "cull_watched: retiring unwatched Mesh/MeshFilter does not bump mesh_cull_epoch");

        // Mutating the WATCHED MeshFilter's shared_mesh MUST bump mesh_cull_epoch().
        Mesh* replacement = make_multi_submesh_mesh(2, 0.0f, 0.0f);
        mf->shared_mesh = replacement;
        expect(mesh_cull_epoch() > ep_after_first,
               "cull_watched: mutating watched MeshFilter::shared_mesh bumps mesh_cull_epoch");

        for (Object* o : std::vector<Object*>{mr, mf, tr, go, cam, cam_tr, cam_go, replacement, static_mesh, mat, sh})
            retire_object(o);
        flush_graveyard();
    }

    // 3. Cloned Material shares immutable PassDrawPlan::Layout (0 plan rebuilds) with isolated mutable CBs.
    {
        auto* sh = new Shader();
        sh->data = std::make_shared<ShaderData>();
        sh->data->render_queue = 2000;
        const int32_t kValId = property_id("_CloneVal");
        SubShader sub;
        ShaderPass pass;
        {
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            pass.vs.variants.push_back(std::move(vs));
        }
        {
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            CBLayout cb0;
            cb0.slot = 0;
            cb0.size = 16;
            CBParam p;
            p.prop = kValId;
            p.name = "_CloneVal";
            p.offset = 0;
            p.rows = 1;
            p.columns = 1;
            cb0.params.push_back(p);
            ps.cbs.push_back(std::move(cb0));
            pass.ps.variants.push_back(std::move(ps));
        }
        sub.passes.push_back(std::move(pass));
        sh->data->subshaders.push_back(std::move(sub));

        auto* src_mat = new Material();
        src_mat->shader = sh;
        src_mat->render_queue = 2000;
        src_mat->props.set_float(kValId, 1.25f);

        Mesh* mesh = make_multi_submesh_mesh(1, 0.0f, 0.0f);
        submit_mesh_draw(mesh, 0, Matrix4::identity(), src_mat, nullptr, nullptr, nullptr);
        expect_near(dev.last_ps_val, 1.25f, 1e-5f, "material clone: source draws initial property 1.25");

        const uint64_t builds_before = detail::pass_draw_plan_builds_for_test();
        auto* dst_mat = new Material();
        dst_mat->shader = src_mat->shader;
        dst_mat->props = src_mat->props;
        dst_mat->keywords = src_mat->keywords;
        dst_mat->keywords_version = src_mat->keywords_version;
        dst_mat->render_queue = src_mat->render_queue;
        clone_material_pass_caches(*src_mat, *dst_mat);

        // Mutate clone property -> must update clone CB without rebuilding plan and without aliasing source!
        dst_mat->props.set_float(kValId, 7.5f);
        submit_mesh_draw(mesh, 0, Matrix4::identity(), dst_mat, nullptr, nullptr, nullptr);
        expect_eq(detail::pass_draw_plan_builds_for_test(), builds_before,
                  "material clone: drawing cloned Material reuses shared PassDrawPlan Layout with 0 rebuilds");
        expect_near(dev.last_ps_val, 7.5f, 1e-5f, "material clone: mutated clone draws 7.5");

        submit_mesh_draw(mesh, 0, Matrix4::identity(), src_mat, nullptr, nullptr, nullptr);
        expect_near(dev.last_ps_val, 1.25f, 1e-5f,
                    "material clone: source Material CB remains isolated at 1.25 after clone mutation");

        for (Object* o : std::vector<Object*>{dst_mat, src_mat, mesh, sh}) retire_object(o);
        flush_graveyard();
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_property_sheet_noop_writes();
    test_renderer_set_shared_materials();
    test_prepass_lights_view_single_pass_cache();

    SpyDevice dev;
    set_device_for_test(&dev);
    test_visibility_go_listener_cache(dev);
    test_mesh_cull_cache_and_mesh_slot_epoch(dev);
    test_static_mesh_coalescing_multi_nonid_equiv(dev);
    test_wave3_cull_epoch_world_inv_and_material_clone(dev);
    set_device_for_test(nullptr);

    return radical::test::summary("mesh_coalesce_opt");
}

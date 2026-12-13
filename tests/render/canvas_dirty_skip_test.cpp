// Headless tests of Canvas dirty-skip, SkippedRenderer classification, Transform version fast-path,
// Screen Space - Camera camera-move cache hits, Animator/script dirty invalidation, and RADICAL_CANVAS_CACHE=0.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/ui.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        g_failures++;
    }
}

struct DummyTex : gfx::Texture {};
struct DummyBuf : gfx::Buffer {
    std::vector<uint8_t> bytes;
};
struct DummyProg : gfx::Program {};

class UiTrackingDevice final : public gfx::Device {
public:
    int draw_calls = 0;
    uint32_t total_indices = 0;
    std::vector<uint8_t> last_vs_cb;
    std::vector<uint8_t> last_vb_bytes;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& desc, const void*, size_t) override {
        auto t = std::make_unique<DummyTex>();
        t->desc = desc;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void* init,
                                               gfx::BufferUsage u) override {
        auto b = std::make_unique<DummyBuf>();
        b->kind = k;
        b->size = sz;
        b->usage = u;
        b->bytes.resize(sz, 0);
        if (init && sz) std::memcpy(b->bytes.data(), init, sz);
        return b;
    }
    bool update_buffer(gfx::Buffer* b, const void* data, size_t sz) override {
        auto* db = static_cast<DummyBuf*>(b);
        if (!db || sz > db->bytes.size()) return false;
        if (data && sz) std::memcpy(db->bytes.data(), data, sz);
        return true;
    }
    bool write_buffer(gfx::Buffer* b, size_t off, const void* data, size_t sz) override {
        auto* db = static_cast<DummyBuf*>(b);
        if (!db || off + sz > db->bytes.size()) return false;
        if (data && sz) std::memcpy(db->bytes.data() + off, data, sz);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        return std::make_unique<DummyProg>();
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override {
        w = 960;
        h = 544;
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void set_constants(gfx::Stage s, int slot, const void* data, size_t sz) override {
        if (s == gfx::Stage::Vertex && slot == 0 && data && sz) {
            last_vs_cb.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + sz);
        }
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void draw(const gfx::DrawCall& call) override {
        draw_calls++;
        total_indices += call.index_count;
        if (call.stream_count > 0 && call.streams[0].buffer) {
            auto* vb = static_cast<DummyBuf*>(call.streams[0].buffer);
            const size_t off = call.streams[0].offset;
            const size_t avail = off < vb->bytes.size() ? vb->bytes.size() - off : 0;
            const size_t take = std::min<size_t>(avail, size_t(call.streams[0].stride) * 4u);
            last_vb_bytes.assign(vb->bytes.data() + off, vb->bytes.data() + off + take);
        }
    }
    void backbuffer_size(int& w, int& h) const override {
        w = 960;
        h = 544;
    }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Material* make_ui_material(UiTrackingDevice& dev) {
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    SubShader sub;
    ShaderPass pass;
    pass.type = 0;
    ProgramVariant vs;
    vs.materialized = true;
    vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
    CBLayout cb;
    cb.slot = 0;
    cb.size = 64;
    CBParam mvp;
    mvp.prop = property_id("unity_ObjectToWorld");
    mvp.name = "unity_ObjectToWorld";
    mvp.offset = 0;
    mvp.rows = 4;
    mvp.columns = 4;
    mvp.matrix = true;
    cb.params.push_back(mvp);
    vs.cbs.push_back(cb);
    pass.vs.variants.push_back(std::move(vs));
    ProgramVariant ps;
    ps.materialized = true;
    ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
    pass.ps.variants.push_back(std::move(ps));
    sub.passes.push_back(std::move(pass));
    sh->data->subshaders.push_back(std::move(sub));

    auto* mat = new Material();
    mat->shader = sh;
    return mat;
}

Mesh* make_quad_mesh(float x0, float y0, float x1, float y1) {
    auto* m = new Mesh();
    const float pos[12] = {x0, y0, 0, x1, y0, 0, x1, y1, 0, x0, y1, 0};
    const uint8_t col[16] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, false);
    m->set_channel(3, gfx::AttribFormat::UNorm8, 4, col, 4, false);
    m->set_indices(0, 0, idx, 6, false, 0);
    return m;
}

struct UiNode {
    GameObject* go = nullptr;
    RectTransform* rt = nullptr;
    CanvasRenderer* cr = nullptr;
};

UiNode make_ui_node(Transform* parent, const char* name, Mesh* mesh, Material* mat) {
    UiNode n;
    n.go = new GameObject();
    n.go->name = name;
    n.rt = new RectTransform();
    n.go->add_component(n.rt, false);
    n.cr = new CanvasRenderer();
    n.go->add_component(n.cr, false);
    if (parent) n.rt->set_parent(parent, false);
    if (mat) n.cr->ensure_data().materials.push_back(mat);
    if (mesh) n.cr->set_mesh(mesh);
    return n;
}

float read_f32(const std::vector<uint8_t>& buf, size_t byte_off) {
    float v = 0.0f;
    if (byte_off + 4 <= buf.size()) std::memcpy(&v, buf.data() + byte_off, 4);
    return v;
}

}  // namespace

int main() {
    UiTrackingDevice dev;
    set_device_for_test(&dev);
    set_canvas_cache_for_test(1);

    Material* mat1 = make_ui_material(dev);
    Material* mat2 = make_ui_material(dev);
    Mesh* quad = make_quad_mesh(-10, -10, 10, 10);
    Mesh* big_quad = make_quad_mesh(-50, -50, 50, 50);

    // Camera for Screen Space - Camera canvas tests.
    auto* cam_go = new GameObject();
    cam_go->name = "MainCam";
    auto* cam_t = new Transform();
    cam_go->add_component(cam_t, false);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 5.0f;
    cam_go->add_component(cam, false);
    cam_t->set_local_position({0.0f, 0.0f, -10.0f});

    // Screen Space - Camera HUD root with drawn child + skipped children.
    auto* root_go = new GameObject();
    root_go->name = "HudCanvas";
    auto* root_rt = new RectTransform();
    root_go->add_component(root_rt, false);
    auto* canvas = new Canvas();
    canvas->render_mode = 1;  // ScreenSpaceCamera
    canvas->world_camera = cam;
    canvas->plane_distance = 10.0f;
    root_go->add_component(canvas, false);

    UiNode drawn = make_ui_node(root_rt, "HealthBar", quad, mat1);

    // Panel hidden by CanvasGroup.alpha == 0 (ParentAlphaZero).
    auto* fade_go = new GameObject();
    fade_go->name = "FadePanel";
    auto* fade_rt = new RectTransform();
    fade_go->add_component(fade_rt, false);
    auto* fade_cg = new CanvasGroup();
    fade_cg->alpha = 0.0f;
    fade_go->add_component(fade_cg, false);
    fade_rt->set_parent(root_rt, false);
    UiNode fade_child = make_ui_node(fade_rt, "FadeIcon", quad, mat1);

    // Renderer with cr->cull == true (Culled).
    UiNode culled_node = make_ui_node(root_rt, "CulledIcon", quad, mat1);
    culled_node.cr->cull = true;

    // Renderer with no data_ at all (NoData).
    UiNode nodata_node = make_ui_node(root_rt, "EmptyContainer", nullptr, nullptr);

    // Renderer with data_ allocated (material set) but empty mesh (EmptyMeshOrMat).
    UiNode nomesh_node = make_ui_node(root_rt, "EmptyMesh", nullptr, mat1);

    // Renderer with color.a == 0 (SelfAlphaZero).
    UiNode self_zero_node = make_ui_node(root_rt, "InvisibleGraphic", quad, mat1);
    self_zero_node.cr->color = {1.0f, 1.0f, 1.0f, 0.0f};

    // Unrelated world object whose transform moves during gameplay.
    auto* enemy_go = new GameObject();
    enemy_go->name = "Enemy";
    auto* enemy_t = new Transform();
    enemy_go->add_component(enemy_t, false);

    auto draw_once = [&]() {
        dev.draw_calls = 0;
        dev.total_indices = 0;
        prepare_canvases();
        set_render_matrices(Matrix4::identity(), Matrix4::ortho(-10, 10, -10, 10, -100, 100), Matrix4::identity());
        draw_canvas_tree(canvas, false, 0xffffffffu);
    };

    // 1. Initial build draws only the 1 visible quad, classifies the 5 skipped renderers, and drives root RT.
    reset_canvas_cache_stats_for_test();
    draw_once();
    CanvasCacheStats st = canvas_cache_stats_for_test();
    expect(dev.draw_calls == 1 && dev.total_indices == 6, "initial frame draws only the 1 visible quad");
    expect(st.misses == 1 && st.hits == 0, "initial frame builds canvas cache");
    expect(st.skipped_renderers_watched == 5, "all 5 non-drawing renderers classified into SkippedRenderer");
    expect(st.rect_drive_fast_skips >= 2, "prepare_canvases passes 2 and 3 hit O(1) driven_global_t_gen fast skip");

    // 2. Static second frame: cache hits, O(1) transform_gen skip, all 3 prepare_canvases passes fast-skip.
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(dev.draw_calls == 1 && dev.total_indices == 6, "static frame replays 1 quad");
    expect(st.hits == 1 && st.misses == 0, "static frame hits canvas cache");
    expect(st.xform_gen_skips == 1, "static frame skips transform scan via global transform_change_generation");
    expect(st.rect_drive_fast_skips == 3, "static frame fast-skips all 3 prepare_canvases root RT drives");

    // 3. Unrelated world Transform moves: global transform_gen ticks, yet HUD hits cache via per-node transform_version!
    enemy_t->set_local_position({42.0f, 3.0f, 0.0f});
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.misses == 0, "unrelated enemy move keeps HUD cache valid");
    expect(st.xform_version_skips >= 1, "HUD child transform skipped via transform_version compare");
    expect(st.rect_drive_fast_skips == 3, "HUD root RT fast-skipped across all 3 passes despite enemy move");

    // 4. Camera moves on Screen Space - Camera canvas: root RT moves with camera, yet CanvasDrawCache STILL HITS!
    cam_t->set_local_position({25.0f, 7.0f, -10.0f});
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(dev.draw_calls == 1 && dev.total_indices == 6, "camera move replays cached draw");
    expect(st.hits == 1 && st.misses == 0, "camera move on ScreenSpaceCamera canvas does NOT rebuild cache");
    expect(std::fabs(root_rt->position().x - 25.0f) < 1e-3f && std::fabs(root_rt->position().y - 7.0f) < 1e-3f,
           "ScreenSpaceCamera root RectTransform followed moved camera");
    expect(std::fabs(read_f32(dev.last_vs_cb, 12 * 4) - 25.0f) < 1e-3f,
           "replayed draw received updated canvas_to_world matrix");

    // 5. Animator-style direct write to CanvasGroup.alpha (0 -> 0.5): invalidates ParentAlphaZero skip immediately!
    fade_cg->alpha = 0.5f;
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(st.misses == 1 && dev.total_indices == 12,
           "direct CanvasGroup.alpha 0->0.5 (Animator FloatField) invalidates cache and draws faded panel");
    fade_cg->alpha = 0.0f;
    draw_once();
    expect(dev.total_indices == 6, "CanvasGroup.alpha 0.5->0 returns to 1 visible quad");

    // 6. CanvasGroup.enabled=false and cull_transparent_mesh=false on alpha=0 group invalidate and draw child.
    fade_cg->enabled = false;
    draw_once();
    expect(dev.total_indices == 12, "disabling alpha=0 CanvasGroup invalidates cache and draws child");
    fade_cg->enabled = true;
    draw_once();
    expect(dev.total_indices == 6, "re-enabling alpha=0 CanvasGroup hides child again");

    fade_child.cr->cull_transparent_mesh = false;
    draw_once();
    expect(dev.total_indices == 12,
           "clearing cull_transparent_mesh under alpha=0 CanvasGroup invalidates ParentAlphaZero skip");
    fade_child.cr->cull_transparent_mesh = true;
    draw_once();
    expect(dev.total_indices == 6, "restoring cull_transparent_mesh hides child again");

    // 7. CanvasRenderer.cull true->false invalidates Culled skip immediately.
    culled_node.cr->cull = false;
    draw_once();
    expect(dev.total_indices == 12, "clearing CanvasRenderer.cull invalidates Culled skip and draws quad");
    culled_node.cr->cull = true;
    draw_once();
    expect(dev.total_indices == 6, "re-setting CanvasRenderer.cull hides quad");

    // 8. CanvasRenderer.color.a 0->1 invalidates SelfAlphaZero skip immediately.
    self_zero_node.cr->color.a = 1.0f;
    draw_once();
    expect(dev.total_indices == 12, "CanvasRenderer.color.a 0->1 invalidates SelfAlphaZero skip and draws quad");
    self_zero_node.cr->color.a = 0.0f;
    draw_once();
    expect(dev.total_indices == 6, "CanvasRenderer.color.a 1->0 hides quad");

    // 9. EmptyMeshOrMat -> set_mesh invalidates immediately; NoData -> set_mesh+mat invalidates immediately.
    nomesh_node.cr->set_mesh(quad);
    draw_once();
    expect(dev.total_indices == 12, "set_mesh on EmptyMeshOrMat invalidates skip and draws quad");
    nomesh_node.cr->set_mesh(nullptr);
    draw_once();
    expect(dev.total_indices == 6, "clearing mesh returns to 1 visible quad");

    nodata_node.cr->ensure_data().materials.push_back(mat1);
    nodata_node.cr->set_mesh(quad);
    draw_once();
    expect(dev.total_indices == 12, "populating NoData CanvasRenderer invalidates skip and draws quad");
    nodata_node.cr->clear();
    draw_once();
    expect(dev.total_indices == 6, "CanvasRenderer::clear returns to NoData");

    // 10. Animator Transform write (mark_transform_changed_from_animator) and RectTransform write update vertices!
    draw_once();  // ensure valid cache
    const float vx_before = read_f32(dev.last_vb_bytes, 0);
    drawn.rt->anchored_position.x = 123.0f;
    drawn.rt->mark_transform_changed();
    draw_once();
    const float vx_after_rt = read_f32(dev.last_vb_bytes, 0);
    expect(std::fabs((vx_after_rt - vx_before) - 123.0f) < 1e-2f,
           "RectTransform anchored_position write updates rendered vertices");

    drawn.rt->local_scale = {2.0f, 2.0f, 1.0f};
    drawn.rt->mark_transform_changed_from_animator();
    draw_once();
    const float vx_after_anim = read_f32(dev.last_vb_bytes, 0);
    expect(std::fabs(vx_after_anim - vx_after_rt) > 1.0f,
           "Animator mark_transform_changed_from_animator updates rendered vertices");

    // 11. CanvasRenderer color mutation, mesh mutation, material swap, and SetActive invalidation.
    drawn.cr->color = {0.25f, 0.5f, 0.75f, 1.0f};
    draw_once();
    expect(std::fabs(read_f32(dev.last_vb_bytes, 12) - 0.25f) < 1e-3f,
           "CanvasRenderer color change updates vertex color");

    drawn.cr->set_mesh(big_quad);
    draw_once();
    expect(std::fabs(read_f32(dev.last_vb_bytes, 0) - vx_after_anim) > 10.0f,
           "CanvasRenderer set_mesh updates vertex positions");

    drawn.cr->ensure_data().materials[0] = mat2;
    reset_canvas_cache_stats_for_test();
    draw_once();
    expect(canvas_cache_stats_for_test().misses == 1 && dev.total_indices == 6,
           "material swap invalidates cache cleanly");

    // GameObject.SetActive(false) / (true) invalidates via root->structure_gen.
    drawn.go->set_active_self(false);
    reset_canvas_cache_stats_for_test();
    draw_once();
    expect(dev.draw_calls == 0 && dev.total_indices == 0, "SetActive(false) hides child and emits 0 draws");

    // 12. All-empty cached root canvas hits empty_fast_skips on subsequent frame!
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(dev.draw_calls == 0 && st.hits == 1 && st.empty_fast_skips == 1,
           "cached empty root canvas takes O(1) empty_fast_skips path");

    drawn.go->set_active_self(true);
    draw_once();
    expect(dev.draw_calls == 1 && dev.total_indices == 6, "SetActive(true) invalidates empty cache and restores draw");

    // 13. RADICAL_CANVAS_CACHE=0 disables caching cleanly while drawing identically.
    set_canvas_cache_for_test(0);
    reset_canvas_cache_stats_for_test();
    draw_once();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(dev.draw_calls == 1 && dev.total_indices == 6 && st.hits == 0 && st.misses == 0,
           "RADICAL_CANVAS_CACHE=0 draws cleanly with 0 cache hits");

    set_canvas_cache_for_test(-1);
    set_device_for_test(nullptr);

    if (g_failures) {
        std::fprintf(stderr, "canvas_dirty_skip_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: canvas_dirty_skip_test\n");
    return 0;
}

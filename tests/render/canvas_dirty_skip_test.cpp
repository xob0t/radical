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

    // 3. Unrelated world Transform moves: global transform_gen ticks, yet HUD skips the entire
    //    cached transform array in O(1) via scoped Canvas::transform_gen (0 per-node checks)!
    enemy_t->set_local_position({42.0f, 3.0f, 0.0f});
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.misses == 0, "unrelated enemy move keeps HUD cache valid");
    expect(st.xform_gen_skips == 1 && st.xform_version_skips == 0,
           "unrelated enemy move skips HUD transform array walk in O(1)");
    expect(st.rect_drive_fast_skips == 3, "HUD root RT fast-skipped across all 3 passes despite enemy move");

    // 4. Camera moves on Screen Space - Camera canvas: root RT moves with camera, yet CanvasDrawCache STILL HITS
    //    and skips walking child transforms in O(1) because root_rt is not in cache.transforms!
    cam_t->set_local_position({25.0f, 7.0f, -10.0f});
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(dev.draw_calls == 1 && dev.total_indices == 6, "camera move replays cached draw");
    expect(st.hits == 1 && st.misses == 0, "camera move on ScreenSpaceCamera canvas does NOT rebuild cache");
    expect(st.xform_gen_skips == 1 && st.xform_version_skips == 0,
           "camera move on ScreenSpaceCamera canvas skips child transform walk in O(1)");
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
    // Drain any miss-streak cooldown left by steps 5-9 so the cache is genuinely warm before testing in-place updates.
    for (int i = 0; i < 6; ++i) {
        reset_canvas_cache_stats_for_test();
        draw_once();
        if (canvas_cache_stats_for_test().hits > 0) break;
    }
    expect(canvas_cache_stats_for_test().hits == 1, "cache is warm before Animator/RectTransform write checks");
    const float vx_before = read_f32(dev.last_vb_bytes, 0);
    drawn.rt->anchored_position.x = 123.0f;
    drawn.rt->mark_transform_changed();
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    const float vx_after_rt = read_f32(dev.last_vb_bytes, 0);
    expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs((vx_after_rt - vx_before) - 123.0f) < 1e-2f,
           "RectTransform anchored_position write wakes transform validation and updates rendered vertices");

    drawn.rt->local_scale = {2.0f, 2.0f, 1.0f};
    drawn.rt->mark_transform_changed_from_animator();
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    const float vx_after_anim = read_f32(dev.last_vb_bytes, 0);
    expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(vx_after_anim - vx_after_rt) > 1.0f,
           "Animator mark_transform_changed_from_animator wakes transform validation and updates vertices");
    enemy_t->set_local_position({99.0f, 1.0f, 0.0f});
    reset_canvas_cache_stats_for_test();
    draw_once();
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
           "following frame after Animator write returns to O(1) transform skip on unrelated world move");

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

    // 13. Scoped transform invalidation: sibling move, multi-canvas isolation, nested canvases,
    //     reparenting, destroy, WorldSpace ancestor movement, and same-frame repeated rendering.
    {
        auto draw_canvas_only = [&](Canvas* cv, bool overlay) {
            dev.draw_calls = 0;
            dev.total_indices = 0;
            set_render_matrices(Matrix4::identity(), Matrix4::ortho(-100, 100, -100, 100, -100, 100),
                                Matrix4::identity());
            draw_canvas_tree(cv, overlay, 0xffffffffu);
        };

        Material* mat3 = make_ui_material(dev);
        // 13a. Sibling move in same canvas wakes transform walk (unchanged sibling still uses xform_version_skips),
        //      while an independent second canvas stays on O(1) xform_gen_skips.
        auto* cv1_go = new GameObject();
        auto* cv1_rt = new RectTransform();
        cv1_go->add_component(cv1_rt, false);
        auto* cv1 = new Canvas();
        cv1->render_mode = 0;
        cv1_go->add_component(cv1, false);
        UiNode c1_a = make_ui_node(cv1_rt, "C1_A", quad, mat1);
        UiNode c1_b = make_ui_node(cv1_rt, "C1_B", quad, mat2);
        (void)c1_a;

        auto* cv2_go = new GameObject();
        auto* cv2_rt = new RectTransform();
        cv2_go->add_component(cv2_rt, false);
        auto* cv2 = new Canvas();
        cv2->render_mode = 0;
        cv2_go->add_component(cv2, false);
        UiNode c2_a = make_ui_node(cv2_rt, "C2_A", quad, mat1);
        UiNode c2_b = make_ui_node(cv2_rt, "C2_B", quad, mat3);
        (void)c2_a;

        draw_canvas_only(cv1, true);
        draw_canvas_only(cv2, true);

        const float c1_b_vx0 = read_f32(dev.last_vb_bytes, 0);
        (void)c1_b_vx0;
        // Move only c1_b inside cv1: cv1 validates transforms (c1_a hits xform_version_skips), cv2 skips in O(1).
        c1_b.rt->anchored_position.x = 77.0f;
        c1_b.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        const float c1_b_vx1 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && st.xform_version_skips == 1,
               "sibling move inside canvas wakes transform loop and skips unchanged sibling by version");
        expect(std::fabs(c1_b_vx1 - 67.0f) < 1e-2f, "moved sibling renders updated vertex position");

        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv2, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "transform change in canvas 1 does not force transform walk in unrelated canvas 2");

        // 13b. Same-frame repeated rendering: 1st draw updates, 2nd draw skips in O(1), mid-frame move wakes 3rd draw.
        c2_b.rt->anchored_position.x = 33.0f;
        c2_b.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv2, true);
        st = canvas_cache_stats_for_test();
        const float c2_pass1 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(c2_pass1 - 23.0f) < 1e-2f,
               "same-frame pass 1 after move updates vertices");

        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv2, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "same-frame pass 2 without changes skips transform walk in O(1)");

        c2_b.rt->anchored_position.x = 55.0f;
        c2_b.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv2, true);
        st = canvas_cache_stats_for_test();
        const float c2_pass3 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(c2_pass3 - 45.0f) < 1e-2f,
               "same-frame pass 3 after second move updates vertices again");

        // 13c. Nested canvas (override_sorting=false and override_sorting=true) + same-frame override_sorting toggle.
        auto* parent_go = new GameObject();
        auto* parent_rt = new RectTransform();
        parent_go->add_component(parent_rt, false);
        auto* parent_cv = new Canvas();
        parent_cv->render_mode = 0;
        parent_go->add_component(parent_cv, false);
        UiNode root_sib = make_ui_node(parent_rt, "RootSib", quad, mat1);

        auto* holder_go = new GameObject();
        auto* holder_rt = new RectTransform();
        holder_go->add_component(holder_rt, false);
        holder_rt->set_parent(parent_rt, false);

        auto* sub_go = new GameObject();
        auto* sub_rt = new RectTransform();
        sub_go->add_component(sub_rt, false);
        auto* sub_cv = new Canvas();
        sub_cv->render_mode = 0;
        sub_cv->override_sorting = false;
        sub_go->add_component(sub_cv, false);
        sub_rt->set_parent(holder_rt, false);
        UiNode sub_child = make_ui_node(sub_rt, "SubChild", quad, mat2);

        draw_canvas_only(parent_cv, true);
        // Move sub_child while override_sorting=false.
        sub_child.rt->anchored_position.x = 40.0f;
        sub_child.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(read_f32(dev.last_vb_bytes, 0) - 30.0f) < 1e-2f,
               "nested non-overrideSorting child move updates parent canvas vertices");

        // Same-frame toggle override_sorting false->true->false around sub_child move must still update parent canvas!
        sub_cv->override_sorting = true;
        sub_child.rt->anchored_position.x = 60.0f;
        sub_child.rt->mark_transform_changed();
        sub_cv->override_sorting = false;
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(read_f32(dev.last_vb_bytes, 0) - 50.0f) < 1e-2f,
               "same-frame overrideSorting toggle cannot hide nested child move from parent canvas");

        // Now enable override_sorting=true on sub_cv so sub_cv owns its own draw_cache.
        sub_cv->override_sorting = true;
        draw_canvas_only(parent_cv, true);
        draw_canvas_only(sub_cv, true);

        // Moving RootSib in parent_cv must NOT force sub_cv to walk its transforms.
        root_sib.rt->anchored_position.x = 15.0f;
        root_sib.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(sub_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "moving sibling in parent canvas does not wake overrideSorting nested canvas transform walk");

        // Moving sub_child updates sub_cv vertices.
        sub_child.rt->anchored_position.x = 80.0f;
        sub_child.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(sub_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(read_f32(dev.last_vb_bytes, 0) - 70.0f) < 1e-2f,
               "child move under overrideSorting nested canvas updates its vertices");

        // Moving ancestor holder_rt above sub_cv updates sub_cv via start_to_canvas invalidation.
        holder_rt->anchored_position.x = 20.0f;
        holder_rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(sub_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && std::fabs(read_f32(dev.last_vb_bytes, 0) - 90.0f) < 1e-2f,
               "moving ancestor above overrideSorting nested canvas invalidates start_to_canvas and updates vertices");

        // 13d. Reparenting UI -> other Canvas, UI -> world (clears watch bit), world -> UI, and retire.
        c2_b.rt->set_parent(cv1_rt, false);
        draw_canvas_only(cv1, true);
        draw_canvas_only(cv2, true);
        c2_b.rt->anchored_position.x = 12.0f;
        c2_b.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv2, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "moving node after reparenting out of canvas 2 does not wake canvas 2");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(read_f32(dev.last_vb_bytes, 0) - 2.0f) < 1e-2f,
               "moving reparented node wakes new owning canvas 1 and updates vertices");

        // Detach c2_b to world space: watch bit clears lazily and moving it in world does not wake cv1.
        c2_b.rt->set_parent(nullptr, false);
        draw_canvas_only(cv1, true);
        expect(!c2_b.rt->ui_transform_watched, "detaching watched UI transform to world clears ui_transform_watched");
        c2_b.rt->set_local_position({300.0f, 0.0f, 0.0f});
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "moving former UI node in world space keeps canvas 1 on O(1) skip");

        // Re-attach c2_b to cv1: cache rebuilds and re-watches c2_b.
        c2_b.rt->set_parent(cv1_rt, false);
        draw_canvas_only(cv1, true);
        expect(c2_b.rt->ui_transform_watched, "re-attaching node to canvas restores ui_transform_watched on build");
        c2_b.rt->anchored_position.x = 44.0f;
        c2_b.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(read_f32(dev.last_vb_bytes, 0) - 34.0f) < 1e-2f,
               "re-attached UI node updates vertices on subsequent move");

        // Retire watched UI node: invalidates cv1 via structure_gen and subsequent world move still O(1)-skips.
        retire_object(c2_b.go);
        retire_object(c2_b.rt);
        retire_object(c2_b.cr);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && dev.total_indices == 12,
               "retiring watched UI node invalidates canvas cache and stops drawing it");
        enemy_t->set_local_position({123.0f, 4.0f, 0.0f});
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "after retiring child, unrelated world move still O(1)-skips remaining transforms");

        // 13e. WorldSpace canvas under a moving world ancestor updates canvas_to_world while skipping child walk.
        auto* world_parent_go = new GameObject();
        auto* world_parent_t = new Transform();
        world_parent_go->add_component(world_parent_t, false);
        auto* wcv_go = new GameObject();
        auto* wcv_rt = new RectTransform();
        wcv_go->add_component(wcv_rt, false);
        auto* wcv = new Canvas();
        wcv->render_mode = 2;  // WorldSpace
        wcv_go->add_component(wcv, false);
        wcv_rt->set_parent(world_parent_t, false);
        UiNode wchild = make_ui_node(wcv_rt, "WorldUiChild", quad, mat1);
        (void)wchild;

        draw_canvas_only(wcv, false);
        const float wchild_vx0 = read_f32(dev.last_vb_bytes, 0);
        // P2 regression: same-frame round trip through a temporary outer Canvas (cv1) where a watched child
        // detaches to world space (clearing ui_transform_watched) and reattaches before returning to wcv root.
        world_parent_t->set_parent(cv1_rt, false);
        wchild.rt->set_parent(nullptr, false);
        wchild.rt->set_parent(wcv_rt, false);
        world_parent_t->set_parent(nullptr, false);
        wchild.rt->anchored_position.x += 42.0f;
        wchild.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(wcv, false);
        const float wchild_vx1 = read_f32(dev.last_vb_bytes, 0);
        expect(wchild.rt->ui_transform_watched && std::fabs(wchild_vx1 - (wchild_vx0 + 42.0f)) < 1e-2f,
               "same-frame round trip through temporary outer canvas updates vertex position");
        wchild.rt->anchored_position.x += 18.0f;
        wchild.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(wcv, false);
        st = canvas_cache_stats_for_test();
        const float wchild_vx2 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 &&
                   std::fabs(wchild_vx2 - (wchild_vx0 + 60.0f)) < 1e-2f,
               "subsequent leaf movement after same-frame round trip updates vertex position on cache replay");

        world_parent_t->set_local_position({50.0f, -12.0f, 0.0f});
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(wcv, false);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "moving ancestor above WorldSpace canvas skips child transform walk in O(1)");
        expect(std::fabs(read_f32(dev.last_vs_cb, 12 * 4) - 50.0f) < 1e-3f &&
                   std::fabs(read_f32(dev.last_vs_cb, 13 * 4) - (-12.0f)) < 1e-3f,
               "WorldSpace canvas replay receives updated canvas_to_world from moved ancestor");

        // 13f. Conservative fallback (notify_ui_transform_changed(nullptr)) forces a transform scan once,
        //      then returns to O(1) skips on subsequent frames.
        notify_ui_transform_changed(nullptr);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(wcv, false);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 && st.xform_version_skips >= 1,
               "conservative global UI transform fallback forces transform validation scan");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(wcv, false);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "following frame after conservative fallback returns to O(1) transform skip");

        // 13g. render_overlay_canvases() multi-canvas path: world move skips all overlays in O(1);
        //      moving a child in cv1 wakes only cv1 while cv2 still skips its transform array.
        parent_go->set_active_self(false);
        cv1->sorting_order = 0;
        cv2->sorting_order = 1;
        render_overlay_canvases();
        enemy_t->set_local_position({210.0f, 5.0f, 0.0f});
        reset_canvas_cache_stats_for_test();
        render_overlay_canvases();
        st = canvas_cache_stats_for_test();
        expect(st.hits == 2 && st.xform_gen_skips == 2 && st.xform_version_skips == 0,
               "render_overlay_canvases skips all unchanged overlay transform arrays on unrelated world move");

        c1_b.rt->anchored_position.x = 88.0f;
        c1_b.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        render_overlay_canvases();
        st = canvas_cache_stats_for_test();
        expect(st.hits == 2 && st.xform_gen_skips == 1 && st.xform_version_skips == 1,
               "render_overlay_canvases wakes only mutated cv1 while cv2 keeps O(1) transform skip");

        // 13h. Nested overrideSorting Canvas round trip through non-UI intermediate ancestors:
        //      detaching an unobserved intermediate ancestor cannot hide a child detach/reattach from sub_wcv.
        auto* outer_cv_go = new GameObject();
        auto* outer_cv_rt = new RectTransform();
        outer_cv_go->add_component(outer_cv_rt, false);
        auto* outer_cv = new Canvas();
        outer_cv->render_mode = 0;
        outer_cv_go->add_component(outer_cv, false);
        auto* grand_go = new GameObject();
        auto* grand_t = new Transform();
        grand_go->add_component(grand_t, false);
        grand_t->set_parent(outer_cv_rt, false);
        auto* mid_go = new GameObject();
        auto* mid_t = new Transform();
        mid_go->add_component(mid_t, false);
        mid_t->set_parent(grand_t, false);
        auto* nested_cv_go = new GameObject();
        auto* nested_cv_rt = new RectTransform();
        nested_cv_go->add_component(nested_cv_rt, false);
        auto* nested_cv = new Canvas();
        nested_cv->render_mode = 0;
        nested_cv->override_sorting = true;
        nested_cv_go->add_component(nested_cv, false);
        nested_cv_rt->set_parent(mid_t, false);
        UiNode nested_leaf = make_ui_node(nested_cv_rt, "NestedRoundTripLeaf", quad, mat1);

        draw_canvas_only(nested_cv, true);
        const float nested_vx0 = read_f32(dev.last_vb_bytes, 0);
        mid_t->set_parent(nullptr, false);
        nested_leaf.rt->set_parent(nullptr, false);
        nested_leaf.rt->set_parent(nested_cv_rt, false);
        mid_t->set_parent(grand_t, false);
        nested_leaf.rt->anchored_position.x += 25.0f;
        nested_leaf.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(nested_cv, true);
        const float nested_vx1 = read_f32(dev.last_vb_bytes, 0);
        expect(nested_leaf.rt->ui_transform_watched && std::fabs(nested_vx1 - (nested_vx0 + 25.0f)) < 1e-2f,
               "nested overrideSorting canvas round trip through non-UI ancestors updates vertex position");
        nested_leaf.rt->anchored_position.x += 15.0f;
        nested_leaf.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(nested_cv, true);
        st = canvas_cache_stats_for_test();
        const float nested_vx2 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(nested_vx2 - (nested_vx0 + 40.0f)) < 1e-2f,
               "subsequent move after nested overrideSorting round trip updates on cache replay");

        // 13i. P3 regression: visible -> culled -> animate -> visible releases watches on pruned branches
        //      so animating a culled branch does not wake the owning Canvas, and restores watches when visible.
        auto* p3_cv_go = new GameObject();
        auto* p3_cv_rt = new RectTransform();
        p3_cv_go->add_component(p3_cv_rt, false);
        auto* p3_cv = new Canvas();
        p3_cv->render_mode = 0;
        p3_cv_go->add_component(p3_cv, false);
        UiNode p3_vis = make_ui_node(p3_cv_rt, "P3VisibleSib", quad, mat1);
        auto* p3_branch_go = new GameObject();
        auto* p3_branch_rt = new RectTransform();
        p3_branch_go->add_component(p3_branch_rt, false);
        p3_branch_rt->set_parent(p3_cv_rt, false);
        UiNode p3_leaf = make_ui_node(p3_branch_rt, "P3ToggleLeaf", quad, mat2);

        draw_canvas_only(p3_cv, true);
        const float p3_leaf_vx0 = read_f32(dev.last_vb_bytes, 0);
        expect(p3_vis.rt->ui_transform_watched && p3_branch_rt->ui_transform_watched &&
                   p3_leaf.rt->ui_transform_watched,
               "visible sibling and branch nodes start watched after initial cache build");

        // Cull the branch: rebuild prunes p3_branch_rt and p3_leaf.rt and releases their watch bits.
        p3_leaf.cr->cull = true;
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && p3_vis.rt->ui_transform_watched && !p3_branch_rt->ui_transform_watched &&
                   !p3_leaf.rt->ui_transform_watched,
               "pruning a culled branch releases ui_transform_watched while keeping visible sibling watched");

        // Animate the culled branch: owning canvas stays on O(1) xform_gen_skips without walking p3_vis.
        p3_branch_rt->anchored_position.x += 30.0f;
        p3_branch_rt->mark_transform_changed();
        p3_leaf.rt->anchored_position.x += 20.0f;
        p3_leaf.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "animating culled branch nodes does not wake owning canvas transform validation");

        // Un-cull the branch: cache rebuilds with the animated position (+50) and re-watches the branch.
        p3_leaf.cr->cull = false;
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        const float p3_leaf_vx1 = read_f32(dev.last_vb_bytes, 0);
        expect(st.misses == 1 && p3_branch_rt->ui_transform_watched && p3_leaf.rt->ui_transform_watched &&
                   std::fabs(p3_leaf_vx1 - (p3_leaf_vx0 + 50.0f)) < 1e-2f,
               "un-culling branch rebuilds with accumulated animation and restores ui_transform_watched");

        // Subsequent visible animation wakes p3_cv on cache replay.
        p3_leaf.rt->anchored_position.x += 10.0f;
        p3_leaf.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        const float p3_leaf_vx2 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(p3_leaf_vx2 - (p3_leaf_vx0 + 60.0f)) < 1e-2f,
               "subsequent move after visible->culled->animate->visible updates on cache replay");

        // 13j. P3 inactive branch: SetActive(false) -> animate -> SetActive(true), plus same-frame toggle.
        p3_branch_go->set_active_self(false);
        draw_canvas_only(p3_cv, true);
        p3_leaf.rt->anchored_position.x += 15.0f;
        p3_leaf.rt->mark_transform_changed();
        expect(!p3_leaf.rt->ui_transform_watched,
               "moving inactive UI branch lazily clears ui_transform_watched");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "animating inactive branch keeps owning canvas on O(1) transform skip");

        p3_branch_go->set_active_self(true);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        const float p3_leaf_vx3 = read_f32(dev.last_vb_bytes, 0);
        expect(st.misses == 1 && p3_leaf.rt->ui_transform_watched &&
                   std::fabs(p3_leaf_vx3 - (p3_leaf_vx0 + 75.0f)) < 1e-2f,
               "reactivating animated branch rebuilds with updated position and restores watch");

        // Same-frame deactivate -> animate -> reactivate must invalidate and render updated position.
        p3_branch_go->set_active_self(false);
        p3_leaf.rt->anchored_position.x += 12.0f;
        p3_leaf.rt->mark_transform_changed();
        p3_branch_go->set_active_self(true);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        const float p3_leaf_vx4 = read_f32(dev.last_vb_bytes, 0);
        expect(st.misses == 1 && p3_leaf.rt->ui_transform_watched &&
                   std::fabs(p3_leaf_vx4 - (p3_leaf_vx0 + 87.0f)) < 1e-2f,
               "same-frame deactivate->animate->reactivate rebuilds and restores watch");

        // 13k. Pruning in one CanvasDrawCache must NEVER clear a watch still held by another live cache.
        parent_go->set_active_self(true);
        sub_cv->override_sorting = false;
        draw_canvas_only(parent_cv, true);
        const float sub_vx_before = read_f32(dev.last_vb_bytes, 0);
        expect(sub_child.rt->ui_transform_watched, "parent_cv caches and watches sub_child");
        sub_cv->override_sorting = true;
        sub_child.cr->cull = true;
        // Build sub_cv while parent_cv's cache is still live and references sub_child.rt.
        draw_canvas_only(sub_cv, true);
        expect(sub_child.rt->ui_transform_watched,
               "pruning culled branch in sub_cv does not clear watch still held by parent_cv cache");
        // Flip back to parent_cv in the same frame and move sub_child: parent_cv must still observe the move.
        sub_cv->override_sorting = false;
        sub_child.cr->cull = false;
        sub_child.rt->anchored_position.x += 17.0f;
        sub_child.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(parent_cv, true);
        st = canvas_cache_stats_for_test();
        const float sub_vx_after = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 &&
                   std::fabs(sub_vx_after - (sub_vx_before + 17.0f)) < 1e-2f,
               "preserved cross-cache watch still wakes parent_cv after same-frame toggle back");

        retire_object(cv1);
        retire_object(cv2);
        retire_object(parent_cv);
        retire_object(sub_cv);
        retire_object(wcv);
        retire_object(outer_cv);
        retire_object(nested_cv);
        retire_object(p3_cv);
        flush_graveyard();
    }

    // 14. RADICAL_CANVAS_CACHE=0 disables caching cleanly while drawing identically.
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

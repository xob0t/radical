// Headless tests of Canvas dirty-skip, SkippedRenderer classification, Transform version fast-path,
// Screen Space - Camera camera-move cache hits, Animator/script dirty invalidation, and RADICAL_CANVAS_CACHE=0.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "core/object.h"
#include "core/profile.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "test_runner.h"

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

// Model the native side of RectMask2D.PerformClipping. A steady mask still sends
// clippingSoftness to every target in willRenderCanvases.
std::vector<intptr_t> mask_targets;
using SetSoftness = void (*)(intptr_t, const Vector2*);
SetSoftness set_softness = nullptr;

void repeat_mask_softness(int stage) {
    if (stage != 1) return;
    const Vector2 softness{2, 3};
    for (intptr_t target : mask_targets) set_softness(target, &softness);
}

int run_mask_benchmark() {
    profile::set_main_thread();
    UiTrackingDevice dev;
    set_device_for_test(&dev);
    set_canvas_cache_for_test(1);
    using SetClip = void (*)(intptr_t, const Rect*);
    using SetMaterial = void (*)(intptr_t, intptr_t, int32_t);
    auto clip = reinterpret_cast<SetClip>(icalls::registered_for_test(
        "UnityEngine.CanvasRenderer::EnableRectClipping_Injected(System.IntPtr,UnityEngine.Rect&)"));
    auto material = reinterpret_cast<SetMaterial>(icalls::registered_for_test(
        "UnityEngine.CanvasRenderer::SetMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)"));
    set_softness = reinterpret_cast<SetSoftness>(icalls::registered_for_test(
        "UnityEngine.CanvasRenderer::set_clippingSoftness_Injected(System.IntPtr,UnityEngine.Vector2&)"));
    if (!clip || !material || !set_softness) return 1;
    auto* root = new GameObject();
    auto* rt = new RectTransform();
    root->add_component(rt, false);
    auto* cv = new Canvas();
    root->add_component(cv, false);
    Material* mat = make_ui_material(dev);
    Mesh* quad = make_quad_mesh(-10, -10, 10, 10);
    std::vector<Object*> cleanup{root, rt, cv, mat, mat->shader, quad};
    const Rect bounds{-200, -200, 400, 400};
    for (int i = 0; i < 100; ++i) {
        UiNode n = make_ui_node(rt, "Image", quad, nullptr);
        n.rt->anchored_position = {float(i % 10 * 24 - 108), float(i / 10 * 24 - 108)};
        n.rt->mark_transform_changed();
        const intptr_t id = reinterpret_cast<intptr_t>(n.cr);
        material(id, reinterpret_cast<intptr_t>(mat), 0);
        clip(id, &bounds);
        mask_targets.push_back(id);
        cleanup.insert(cleanup.end(), {n.go, n.rt, n.cr});
    }
    set_prepare_canvas_callback_for_test(repeat_mask_softness);
    auto draw = [&] { draw_canvas_tree(cv, true, ~0u); };
    for (int i = 0; i < 64; ++i) {
        prepare_canvases();
        draw();
    }
    reset_canvas_cache_stats_for_test();
    dev.total_indices = 0;
    constexpr int frames = 20000;
    auto measure = [&](auto fn) {
        auto t = std::chrono::steady_clock::now();
        for (int i = 0; i < frames; ++i) fn();
        return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count() / frames;
    };
    const double prep = measure(prepare_canvases);
    const double replay = measure(draw);
    const double combined = measure([&] { prepare_canvases(); draw(); });
    const auto stats = canvas_cache_stats_for_test();
    std::printf("100 clipped quads: prepare %.3f us, draw %.3f us, combined %.3f us (%llu hits, %llu misses)\n",
                prep, replay, combined, (unsigned long long)stats.hits, (unsigned long long)stats.misses);
    expect(stats.hits == 2 * frames && !stats.misses, "all steady frames hit");
    expect(dev.total_indices == 2 * frames * 600, "all clipped quads submitted");
    set_prepare_canvas_callback_for_test(nullptr);
    for (Object* o : cleanup) retire_object(o);
    flush_graveyard();
    set_canvas_cache_for_test(-1);
    set_device_for_test(nullptr);
    return g_failures ? 1 : 0;
}

int run_synthetic_benchmark() {
    UiTrackingDevice dev;
    set_device_for_test(&dev);
    set_canvas_cache_for_test(1);

    Material* mat = make_ui_material(dev);
    Mesh* quad = make_quad_mesh(-10, -10, 10, 10);

    auto measure_prune = [&](int unrelated_canvases, int nodes_per_unrelated, int pruned_nodes, int rounds) -> double {
        std::vector<Object*> cleanup;
        auto make_canvas_go = [&]() -> std::pair<Canvas*, RectTransform*> {
            auto* go = new GameObject();
            auto* rt = new RectTransform();
            go->add_component(rt, false);
            auto* cv = new Canvas();
            cv->render_mode = 0;
            go->add_component(cv, false);
            cleanup.push_back(go);
            cleanup.push_back(rt);
            cleanup.push_back(cv);
            return {cv, rt};
        };

        for (int ci = 0; ci < unrelated_canvases; ++ci) {
            auto [ucv, urt] = make_canvas_go();
            for (int ni = 0; ni < nodes_per_unrelated; ++ni) {
                UiNode n = make_ui_node(urt, "Unrel", quad, mat);
                cleanup.push_back(n.go);
                cleanup.push_back(n.rt);
                cleanup.push_back(n.cr);
            }
            draw_canvas_tree(ucv, true, 0xffffffffu);
        }

        auto [pcv, prt] = make_canvas_go();
        UiNode keep_vis = make_ui_node(prt, "KeepVis", quad, mat);
        cleanup.push_back(keep_vis.go);
        cleanup.push_back(keep_vis.rt);
        cleanup.push_back(keep_vis.cr);

        auto* branch_go = new GameObject();
        auto* branch_rt = new RectTransform();
        branch_go->add_component(branch_rt, false);
        auto* branch_cg = new CanvasGroup();
        branch_go->add_component(branch_cg, false);
        branch_rt->set_parent(prt, false);
        cleanup.push_back(branch_go);
        cleanup.push_back(branch_rt);
        cleanup.push_back(branch_cg);

        for (int ni = 0; ni < pruned_nodes; ++ni) {
            UiNode n = make_ui_node(branch_rt, "PruneNode", quad, mat);
            cleanup.push_back(n.go);
            cleanup.push_back(n.rt);
            cleanup.push_back(n.cr);
        }

        double total_us = 0.0;
        for (int r = 0; r < rounds; ++r) {
            branch_cg->alpha = 1.0f;
            draw_canvas_tree(pcv, true, 0xffffffffu);  // visible build (watches all pruned_nodes)
            draw_canvas_tree(pcv, true, 0xffffffffu);  // steady hit resets miss_streak so next miss rebuilds cache
            branch_cg->alpha = 0.0f;
            auto t0 = std::chrono::steady_clock::now();
            draw_canvas_tree(pcv, true, 0xffffffffu);  // pruned rebuild
            auto t1 = std::chrono::steady_clock::now();
            total_us += std::chrono::duration<double, std::micro>(t1 - t0).count();
            draw_canvas_tree(pcv, true, 0xffffffffu);  // steady hit resets miss_streak before next visible build
        }

        for (Object* o : cleanup) retire_object(o);
        flush_graveyard();
        return total_us / double(rounds);
    };

    const double prune_0_us = measure_prune(0, 0, 1000, 10);
    const double prune_5k_us = measure_prune(10, 500, 1000, 10);

    // P3 benchmark: parent canvas with 200 visible siblings + disabled nested Canvas whose active child animates.
    std::vector<Object*> p3_cleanup;
    auto* pgo = new GameObject();
    auto* prt = new RectTransform();
    pgo->add_component(prt, false);
    auto* pcv = new Canvas();
    pcv->render_mode = 0;
    pgo->add_component(pcv, false);
    p3_cleanup.push_back(pgo);
    p3_cleanup.push_back(prt);
    p3_cleanup.push_back(pcv);
    for (int i = 0; i < 200; ++i) {
        UiNode n = make_ui_node(prt, "Sib", quad, mat);
        p3_cleanup.push_back(n.go);
        p3_cleanup.push_back(n.rt);
        p3_cleanup.push_back(n.cr);
    }
    auto* sgo = new GameObject();
    auto* srt = new RectTransform();
    sgo->add_component(srt, false);
    auto* scv = new Canvas();
    scv->render_mode = 0;
    scv->override_sorting = false;
    sgo->add_component(scv, false);
    srt->set_parent(prt, false);
    p3_cleanup.push_back(sgo);
    p3_cleanup.push_back(srt);
    p3_cleanup.push_back(scv);
    UiNode schild = make_ui_node(srt, "DisabledSubChild", quad, mat);
    p3_cleanup.push_back(schild.go);
    p3_cleanup.push_back(schild.rt);
    p3_cleanup.push_back(schild.cr);

    draw_canvas_tree(pcv, true, 0xffffffffu);
    player::set_behaviour_enabled(scv, false);
    draw_canvas_tree(pcv, true, 0xffffffffu);  // rebuild with sub_cv disabled

    reset_canvas_cache_stats_for_test();
    const int frames = 500;
    auto p3_t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < frames; ++f) {
        schild.rt->anchored_position.x += 1.0f;
        schild.rt->mark_transform_changed();
        draw_canvas_tree(pcv, true, 0xffffffffu);
    }
    auto p3_t1 = std::chrono::steady_clock::now();
    const double p3_us = std::chrono::duration<double, std::micro>(p3_t1 - p3_t0).count();
    const CanvasCacheStats p3_st = canvas_cache_stats_for_test();

    for (Object* o : p3_cleanup) retire_object(o);
    retire_object(mat);
    retire_object(quad);
    flush_graveyard();
    set_canvas_cache_for_test(-1);
    set_device_for_test(nullptr);

    std::printf("BENCH P2_prune_1k_with_0_unrelated:   %.1f us/rebuild\n", prune_0_us);
    std::printf("BENCH P2_prune_1k_with_5k_unrelated:  %.1f us/rebuild (ratio=%.2fx)\n",
                prune_5k_us, prune_0_us > 0.0 ? prune_5k_us / prune_0_us : 0.0);
    std::printf("BENCH P3_disabled_nested_500_frames:  %.1f us total (hits=%llu gen_skips=%llu ver_skips=%llu)\n",
                p3_us, (unsigned long long)p3_st.hits, (unsigned long long)p3_st.xform_gen_skips,
                (unsigned long long)p3_st.xform_version_skips);
    return 0;
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench-mask") == 0) return run_mask_benchmark();
        if (std::strcmp(argv[i], "--bench") == 0) return run_synthetic_benchmark();
    }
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

    // Renderer with cr->cull() == true (Culled).
    UiNode culled_node = make_ui_node(root_rt, "CulledIcon", quad, mat1);
    culled_node.cr->set_cull(true);

    // Renderer with no data_ at all (NoData).
    UiNode nodata_node = make_ui_node(root_rt, "EmptyContainer", nullptr, nullptr);

    // Renderer with data_ allocated (material set) but empty mesh (EmptyMeshOrMat).
    UiNode nomesh_node = make_ui_node(root_rt, "EmptyMesh", nullptr, mat1);

    // Renderer with color.a == 0 (SelfAlphaZero).
    UiNode self_zero_node = make_ui_node(root_rt, "InvisibleGraphic", quad, mat1);
    self_zero_node.cr->set_color({1.0f, 1.0f, 1.0f, 0.0f});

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

    fade_child.cr->set_cull_transparent_mesh(false);
    draw_once();
    expect(dev.total_indices == 12,
           "clearing cull_transparent_mesh under alpha=0 CanvasGroup invalidates ParentAlphaZero skip");
    fade_child.cr->set_cull_transparent_mesh(true);
    draw_once();
    expect(dev.total_indices == 6, "restoring cull_transparent_mesh hides child again");

    // 7. CanvasRenderer.cull true->false invalidates Culled skip immediately.
    culled_node.cr->set_cull(false);
    draw_once();
    expect(dev.total_indices == 12, "clearing CanvasRenderer.cull invalidates Culled skip and draws quad");
    culled_node.cr->set_cull(true);
    draw_once();
    expect(dev.total_indices == 6, "re-setting CanvasRenderer.cull hides quad");

    // 8. CanvasRenderer.color.a 0->1 invalidates SelfAlphaZero skip immediately.
    self_zero_node.cr->set_color({1, 1, 1, 1.0f});
    draw_once();
    expect(dev.total_indices == 12, "CanvasRenderer.color.a 0->1 invalidates SelfAlphaZero skip and draws quad");
    self_zero_node.cr->set_color({1, 1, 1, 0.0f});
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
    drawn.cr->set_color({0.25f, 0.5f, 0.75f, 1.0f});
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

        // A renderer edit must wake just its owner, independently of the transform watches.
        c1_a.cr->enable_rect_clipping({0, 0, 50, 50});
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(cv2, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.renderer_scan_skips == 1,
               "clip change in canvas 1 leaves canvas 2 on the renderer fast path");
        draw_canvas_only(cv1, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && st.renderer_scan_skips == 1,
               "canvas 1 rebuilds its changed clip in the same frame");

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

        // Cull the branch: rebuild prunes p3_branch_rt and p3_leaf.rt from p3_cv's watched set.
        p3_leaf.cr->set_cull(true);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && p3_vis.rt->ui_transform_watched,
               "pruning a culled branch rebuilds while keeping visible sibling watched");

        // Animate the culled branch: first write lazily clears ui_transform_watched via owner-local
        // lookup without waking p3_cv, and subsequent writes bypass the hook completely.
        p3_branch_rt->anchored_position.x += 30.0f;
        p3_branch_rt->mark_transform_changed();
        p3_leaf.rt->anchored_position.x += 20.0f;
        p3_leaf.rt->mark_transform_changed();
        expect(!p3_branch_rt->ui_transform_watched && !p3_leaf.rt->ui_transform_watched,
               "animating pruned culled branch lazily clears ui_transform_watched");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(p3_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "animating culled branch nodes does not wake owning canvas transform validation");

        // Un-cull the branch: cache rebuilds with the animated position (+50) and re-watches the branch.
        p3_leaf.cr->set_cull(false);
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
        sub_child.cr->set_cull(true);
        // Build sub_cv while parent_cv's cache is still live and references sub_child.rt.
        draw_canvas_only(sub_cv, true);
        expect(sub_child.rt->ui_transform_watched,
               "pruning culled branch in sub_cv does not clear watch still held by parent_cv cache");
        // Flip back to parent_cv in the same frame and move sub_child: parent_cv must still observe the move.
        sub_cv->override_sorting = false;
        sub_child.cr->set_cull(false);
        sub_child.rt->anchored_position.x += 17.0f;
        sub_child.rt->mark_transform_changed();
        expect(sub_child.rt->ui_transform_watched,
               "moving node watched by parent_cv keeps ui_transform_watched even after sub_cv pruned it");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(parent_cv, true);
        st = canvas_cache_stats_for_test();
        const float sub_vx_after = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 &&
                   std::fabs(sub_vx_after - (sub_vx_before + 17.0f)) < 1e-2f,
               "preserved cross-cache watch still wakes parent_cv after same-frame toggle back");

        // 13l. P3 disabled nested Canvas component:
        //      component disable -> rebuild -> child motion -> enable, same-frame off/on, and overrideSorting isolation.
        auto* dnc_parent_go = new GameObject();
        auto* dnc_parent_rt = new RectTransform();
        dnc_parent_go->add_component(dnc_parent_rt, false);
        auto* dnc_parent_cv = new Canvas();
        dnc_parent_cv->render_mode = 0;
        dnc_parent_go->add_component(dnc_parent_cv, false);
        UiNode dnc_vis = make_ui_node(dnc_parent_rt, "DncVisibleSib", quad, mat1);

        auto* dnc_sub_go = new GameObject();
        auto* dnc_sub_rt = new RectTransform();
        dnc_sub_go->add_component(dnc_sub_rt, false);
        auto* dnc_sub_cv = new Canvas();
        dnc_sub_cv->render_mode = 0;
        dnc_sub_cv->override_sorting = false;
        dnc_sub_go->add_component(dnc_sub_cv, false);
        dnc_sub_rt->set_parent(dnc_parent_rt, false);
        UiNode dnc_child = make_ui_node(dnc_sub_rt, "DncNestedChild", quad, mat2);

        draw_canvas_only(dnc_parent_cv, true);
        const float dnc_vx0 = read_f32(dev.last_vb_bytes, 0);
        expect(dnc_vis.rt->ui_transform_watched && dnc_sub_rt->ui_transform_watched &&
                   dnc_child.rt->ui_transform_watched,
               "nested enabled Canvas subtree nodes start watched");

        // Disable nested Canvas component (GameObject stays active_in_hierarchy!) and rebuild parent.
        player::set_behaviour_enabled(dnc_sub_cv, false);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && dnc_vis.rt->ui_transform_watched,
               "disabling nested Canvas component invalidates and rebuilds parent cache");

        // Active child motion under disabled nested Canvas clears watches lazily and NEVER wakes parent_cv.
        dnc_sub_rt->anchored_position.x += 14.0f;
        dnc_sub_rt->mark_transform_changed();
        dnc_child.rt->anchored_position.x += 21.0f;
        dnc_child.rt->mark_transform_changed();
        expect(!dnc_sub_rt->ui_transform_watched && !dnc_child.rt->ui_transform_watched,
               "moving active nodes under disabled nested Canvas clears ui_transform_watched");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "first motion under disabled nested Canvas keeps parent visible sibling on O(1) skip");

        // Repeated motion stays on O(1) skip without entering hook.
        dnc_child.rt->anchored_position.x += 9.0f;
        dnc_child.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "repeated motion under disabled nested Canvas keeps parent on O(1) skip");

        // Re-enable nested Canvas component: parent rebuilds with accumulated position (+44) and restores watches.
        player::set_behaviour_enabled(dnc_sub_cv, true);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        const float dnc_vx1 = read_f32(dev.last_vb_bytes, 0);
        expect(st.misses == 1 && dnc_sub_rt->ui_transform_watched && dnc_child.rt->ui_transform_watched &&
                   std::fabs(dnc_vx1 - (dnc_vx0 + 44.0f)) < 1e-2f,
               "re-enabling nested Canvas rebuilds with accumulated child motion and restores watches");

        // Subsequent child motion wakes parent_cv on cache replay (+50).
        dnc_child.rt->anchored_position.x += 6.0f;
        dnc_child.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        const float dnc_vx2 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(dnc_vx2 - (dnc_vx0 + 50.0f)) < 1e-2f,
               "child motion after re-enabling nested Canvas updates vertices on cache replay");

        // Same-frame nested Canvas disable -> child motion -> re-enable (no rebuild in between) must still wake parent.
        player::set_behaviour_enabled(dnc_sub_cv, false);
        dnc_child.rt->anchored_position.x += 13.0f;
        dnc_child.rt->mark_transform_changed();
        player::set_behaviour_enabled(dnc_sub_cv, true);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        const float dnc_vx3 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && dnc_child.rt->ui_transform_watched &&
                   std::fabs(dnc_vx3 - (dnc_vx0 + 63.0f)) < 1e-2f,
               "same-frame nested Canvas off->move->on preserves watch and updates parent vertices");

        // Nested overrideSorting=true isolation: moving child wakes ONLY dnc_sub_cv, NOT dnc_parent_cv;
        // disabling dnc_sub_cv clears its stale cache on parent rebuild so child motion stops waking both.
        dnc_sub_cv->override_sorting = true;
        draw_canvas_only(dnc_parent_cv, true);
        draw_canvas_only(dnc_sub_cv, true);
        dnc_child.rt->anchored_position.x += 7.0f;
        dnc_child.rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "moving child inside overrideSorting nested Canvas does not wake parent Canvas");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_sub_cv, true);
        st = canvas_cache_stats_for_test();
        const float dnc_vx4 = read_f32(dev.last_vb_bytes, 0);
        expect(st.hits == 1 && st.xform_gen_skips == 0 && std::fabs(dnc_vx4 - (dnc_vx0 + 70.0f)) < 1e-2f,
               "moving child inside overrideSorting nested Canvas still updates nested Canvas");

        player::set_behaviour_enabled(dnc_sub_cv, false);
        draw_canvas_only(dnc_parent_cv, true);  // clears stale dnc_sub_cv->draw_cache on disabled nested Canvas
        dnc_child.rt->anchored_position.x += 11.0f;
        dnc_child.rt->mark_transform_changed();
        expect(!dnc_child.rt->ui_transform_watched,
               "disabling overrideSorting nested Canvas clears child watch on next move");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_parent_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "child motion under disabled overrideSorting nested Canvas keeps parent on O(1) skip");
        player::set_behaviour_enabled(dnc_sub_cv, true);
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(dnc_sub_cv, true);
        st = canvas_cache_stats_for_test();
        const float dnc_vx5 = read_f32(dev.last_vb_bytes, 0);
        expect(st.misses == 1 && dnc_child.rt->ui_transform_watched &&
                   std::fabs(dnc_vx5 - (dnc_vx0 + 81.0f)) < 1e-2f,
               "re-enabling overrideSorting nested Canvas rebuilds with accumulated motion and restores watch");

        // 13m. Destruction and flush_graveyard() safety with hash-table WatchedTransformSet (> 8 nodes):
        //      retiring & freeing watched Transforms while a CanvasDrawCache is still live never dereferences
        //      freed pointers during on_ui_transform_changed(), clear(), rebuild, or ~CanvasDrawCache().
        auto* gy_go = new GameObject();
        auto* gy_rt = new RectTransform();
        gy_go->add_component(gy_rt, false);
        auto* gy_cv = new Canvas();
        gy_cv->render_mode = 0;
        gy_go->add_component(gy_cv, false);
        std::vector<UiNode> gy_nodes;
        gy_nodes.reserve(24);
        for (int i = 0; i < 24; ++i) {
            gy_nodes.push_back(make_ui_node(gy_rt, "GyNode", quad, (i & 1) ? mat1 : mat2));
        }
        draw_canvas_only(gy_cv, true);
        expect(gy_nodes[0].rt->ui_transform_watched && gy_nodes[23].rt->ui_transform_watched,
               "hash-table canvas (>8 transforms) marks all children watched");

        // Retire half the children and flush_graveyard() while gy_cv->draw_cache still holds their addresses.
        for (int i = 0; i < 12; ++i) {
            retire_object(gy_nodes[i].go);
            retire_object(gy_nodes[i].rt);
            retire_object(gy_nodes[i].cr);
        }
        flush_graveyard();

        // Trigger on_ui_transform_changed() -> watched_set.contains() on a surviving child while freed pointers
        // remain inside gy_cv->draw_cache's hash slots, then rebuild gy_cv.
        gy_nodes[23].rt->anchored_position.x = 31.0f;
        gy_nodes[23].rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(gy_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && dev.total_indices == 12 * 6 &&
                   std::fabs(read_f32(dev.last_vb_bytes, 0) - 21.0f) < 1e-2f,
               "canvas rebuilds safely after watched Transforms were freed by flush_graveyard()");

        // Surviving child moves still update on cache replay via rebuilt hash-table WatchedTransformSet.
        gy_nodes[23].rt->anchored_position.x = 45.0f;
        gy_nodes[23].rt->mark_transform_changed();
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(gy_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 0 &&
                   std::fabs(read_f32(dev.last_vb_bytes, 0) - 35.0f) < 1e-2f,
               "surviving child updates via rebuilt hash-table WatchedTransformSet");

        // Free more watched children before retiring gy_cv itself so ~CanvasDrawCache runs with freed slots.
        for (int i = 12; i < 16; ++i) {
            retire_object(gy_nodes[i].go);
            retire_object(gy_nodes[i].rt);
            retire_object(gy_nodes[i].cr);
        }
        flush_graveyard();
        retire_object(gy_cv);
        retire_object(gy_go);
        retire_object(gy_rt);
        for (int i = 16; i < 24; ++i) {
            retire_object(gy_nodes[i].go);
            retire_object(gy_nodes[i].rt);
            retire_object(gy_nodes[i].cr);
        }
        flush_graveyard();

        // 13n. P2 mass pruning with large unrelated cached canvases:
        //      pruning 500 nodes while 2,000 unrelated transforms sit in other live caches stays O(P),
        //      leaves unrelated caches untouched, and stops waking the pruning canvas on culled-branch motion.
        std::vector<Object*> mp_cleanup;
        std::vector<Canvas*> mp_unrel_cvs;
        for (int ci = 0; ci < 5; ++ci) {
            auto* ugo = new GameObject();
            auto* urt = new RectTransform();
            ugo->add_component(urt, false);
            auto* ucv = new Canvas();
            ucv->render_mode = 0;
            ugo->add_component(ucv, false);
            mp_cleanup.push_back(ugo);
            mp_cleanup.push_back(urt);
            mp_cleanup.push_back(ucv);
            for (int ni = 0; ni < 400; ++ni) {
                UiNode n = make_ui_node(urt, "MpUnrel", quad, mat1);
                mp_cleanup.push_back(n.go);
                mp_cleanup.push_back(n.rt);
                mp_cleanup.push_back(n.cr);
            }
            draw_canvas_only(ucv, true);
            mp_unrel_cvs.push_back(ucv);
        }

        auto* mp_go = new GameObject();
        auto* mp_rt = new RectTransform();
        mp_go->add_component(mp_rt, false);
        auto* mp_cv = new Canvas();
        mp_cv->render_mode = 0;
        mp_go->add_component(mp_cv, false);
        mp_cleanup.push_back(mp_go);
        mp_cleanup.push_back(mp_rt);
        mp_cleanup.push_back(mp_cv);
        UiNode mp_vis = make_ui_node(mp_rt, "MpKeepVis", quad, mat1);
        mp_cleanup.push_back(mp_vis.go);
        mp_cleanup.push_back(mp_vis.rt);
        mp_cleanup.push_back(mp_vis.cr);

        auto* mp_br_go = new GameObject();
        auto* mp_br_rt = new RectTransform();
        mp_br_go->add_component(mp_br_rt, false);
        auto* mp_cg = new CanvasGroup();
        mp_br_go->add_component(mp_cg, false);
        mp_br_rt->set_parent(mp_rt, false);
        mp_cleanup.push_back(mp_br_go);
        mp_cleanup.push_back(mp_br_rt);
        mp_cleanup.push_back(mp_cg);

        std::vector<UiNode> mp_pruned;
        mp_pruned.reserve(500);
        for (int ni = 0; ni < 500; ++ni) {
            UiNode n = make_ui_node(mp_br_rt, "MpPruned", quad, mat2);
            mp_pruned.push_back(n);
            mp_cleanup.push_back(n.go);
            mp_cleanup.push_back(n.rt);
            mp_cleanup.push_back(n.cr);
        }

        draw_canvas_only(mp_cv, true);
        draw_canvas_only(mp_cv, true);  // steady hit resets miss_streak
        expect(mp_pruned[0].rt->ui_transform_watched && mp_pruned[499].rt->ui_transform_watched,
               "mass-prune branch nodes start watched");

        mp_cg->alpha = 0.0f;
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(mp_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && mp_vis.rt->ui_transform_watched,
               "mass pruning 500 nodes with 2,000 unrelated cached transforms rebuilds cleanly");

        // Animate pruned nodes: watches lazily clear and mp_cv stays on O(1) xform_gen_skips.
        mp_pruned[0].rt->anchored_position.x += 19.0f;
        mp_pruned[0].rt->mark_transform_changed();
        mp_pruned[499].rt->anchored_position.x += 23.0f;
        mp_pruned[499].rt->mark_transform_changed();
        expect(!mp_pruned[0].rt->ui_transform_watched && !mp_pruned[499].rt->ui_transform_watched,
               "animating mass-pruned nodes lazily clears their watch bits");
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(mp_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 1 && st.xform_gen_skips == 1 && st.xform_version_skips == 0,
               "animating mass-pruned nodes does not wake pruning canvas");

        // Unrelated canvases remain on O(1) transform skips as well.
        reset_canvas_cache_stats_for_test();
        for (Canvas* ucv : mp_unrel_cvs) draw_canvas_only(ucv, true);
        st = canvas_cache_stats_for_test();
        expect(st.hits == 5 && st.xform_gen_skips == 5 && st.xform_version_skips == 0,
               "mass pruning and pruned-node motion leave unrelated cached canvases on O(1) skips");

        // Restore visibility: mp_cv rebuilds, re-watches all 500 nodes, and renders updated leaf position.
        mp_cg->alpha = 1.0f;
        reset_canvas_cache_stats_for_test();
        draw_canvas_only(mp_cv, true);
        st = canvas_cache_stats_for_test();
        expect(st.misses == 1 && mp_pruned[0].rt->ui_transform_watched && mp_pruned[499].rt->ui_transform_watched,
               "un-pruning 500-node branch restores watches on rebuild");

        for (Object* o : mp_cleanup) retire_object(o);
        retire_object(dnc_parent_cv);
        retire_object(dnc_sub_cv);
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

// Headless tests for generic UI/Canvas CPU fast paths:
// 1. RectTransform no-op setter early-return (set_anchorMin, set_anchorMax, set_sizeDelta, set_anchoredPosition, set_pivot)
// 2. prepare_canvases() O(1) redundant drive_root_canvases pass skipping and mid-prepare invalidation
// 3. ScreenSpace-Camera CanvasDrawCache: vp * canvas_to_world invariance for MVP-only shaders vs world/MV shaders,
//    nested overrideSorting Canvas start_to_canvas invariance, and sparse dirty-transform validation on large canvases.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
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
#include "scripting/icalls.h"
#include "scripting/managed.h"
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

template <class Fn>
Fn get_icall(const char* name) {
    void* p = icalls::registered_for_test(name);
    if (!p) {
        std::fprintf(stderr, "FAIL: missing icall %s\n", name);
        g_failures++;
    }
    return reinterpret_cast<Fn>(p);
}

struct DummyTex : gfx::Texture {};
struct DummyBuf : gfx::Buffer {
    std::vector<uint8_t> bytes;
};
struct DummyProg : gfx::Program {};

class FastPathTrackingDevice final : public gfx::Device {
public:
    int draw_calls = 0;
    int buffer_writes = 0;
    int screen_width = 960, screen_height = 544;
    uint32_t total_indices = 0;
    uint64_t last_vs_cb_version = 0;
    int vs_cb_version_changes = 0;
    std::vector<uint8_t> last_vs_cb;
    std::vector<uint8_t> last_vb_bytes;
    std::vector<std::vector<uint8_t>> all_vb_bytes;
    uint32_t last_stride = 0;
    gfx::AttribFormat last_color_format = gfx::AttribFormat::Float32;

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
        ++buffer_writes;
        auto* db = static_cast<DummyBuf*>(b);
        if (!db || sz > db->bytes.size()) return false;
        if (data && sz) std::memcpy(db->bytes.data(), data, sz);
        return true;
    }
    bool write_buffer(gfx::Buffer* b, size_t off, const void* data, size_t sz) override {
        ++buffer_writes;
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
        w = screen_width;
        h = screen_height;
    }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void set_constants(gfx::Stage s, int slot, const void* data, size_t sz) override {
        if (s == gfx::Stage::Vertex && slot == 0 && data && sz) {
            last_vs_cb.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + sz);
        }
    }
    void set_constants_versioned(gfx::Stage s, int slot, const void* data, size_t sz, uint64_t version) override {
        if (s == gfx::Stage::Vertex && slot == 0 && data && sz) {
            if (version == 0 || version != last_vs_cb_version) {
                vs_cb_version_changes++;
                last_vs_cb_version = version;
            }
            last_vs_cb.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + sz);
        }
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void draw(const gfx::DrawCall& call) override {
        draw_calls++;
        total_indices += call.index_count;
        last_stride = call.stream_count > 0 ? call.streams[0].stride : 0;
        last_color_format = gfx::AttribFormat::Float32;
        for (int i = 0; i < call.attrib_count; ++i) {
            if (call.attribs[i].semantic == gfx::Semantic::Color) {
                last_color_format = call.attribs[i].format;
                break;
            }
        }
        if (call.stream_count > 0 && call.streams[0].buffer) {
            auto* vb = static_cast<DummyBuf*>(call.streams[0].buffer);
            const size_t off = call.streams[0].offset;
            const size_t avail = off < vb->bytes.size() ? vb->bytes.size() - off : 0;
            const size_t take = std::min<size_t>(avail, size_t(call.streams[0].stride) * 16u);
            last_vb_bytes.assign(vb->bytes.data() + off, vb->bytes.data() + off + take);
            all_vb_bytes.push_back(last_vb_bytes);
        }
    }
    void backbuffer_size(int& w, int& h) const override {
        w = screen_width;
        h = screen_height;
    }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Material* make_mat_with_matrix(FastPathTrackingDevice& dev, const char* mat_uniform, bool also_proj_screen = false) {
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
    cb.size = also_proj_screen ? 144 : 64;
    CBParam m;
    m.prop = property_id(mat_uniform);
    m.name = mat_uniform;
    m.offset = 0;
    m.rows = 4;
    m.columns = 4;
    m.matrix = true;
    cb.params.push_back(m);
    if (also_proj_screen) {
        CBParam p;
        p.prop = property_id("glstate_matrix_projection");
        p.name = "glstate_matrix_projection";
        p.offset = 64;
        p.rows = 4;
        p.columns = 4;
        p.matrix = true;
        cb.params.push_back(p);
        CBParam sp;
        sp.prop = property_id("_ScreenParams");
        sp.name = "_ScreenParams";
        sp.offset = 128;
        sp.rows = 4;
        sp.columns = 1;
        sp.matrix = false;
        cb.params.push_back(sp);
    }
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

// Dimension observer for Test 1 & Test 2.
std::vector<std::pair<int32_t, DimensionMessage>> g_dim_events;
void dim_observer(int32_t id, DimensionMessage msg) { g_dim_events.push_back({id, msg}); }

// Mid-prepare callback state for Test 2.
using SetFloatIcall = void (*)(intptr_t, float);
using SetPtrIcall = void (*)(intptr_t, intptr_t);
using SetRectIcall = void (*)(intptr_t, Rect*);
using SetVec2Icall = void (*)(intptr_t, Vector2*);

struct MidPrepareAction {
    int stage = -1;
    enum Kind { None, ScaleFactor, WorldCamera, CamMove, CamOrthoSize, CamFov, CamRect, PlaneDistance, UnrelatedMove };
    Kind kind = None;
    Canvas* canvas = nullptr;
    Camera* cam = nullptr;
    Transform* t = nullptr;
    float fval = 0.0f;
    Vector3 v3{0, 0, 0};
    Rect rval{0, 0, 1, 1};
    SetFloatIcall set_sf = nullptr;
    SetPtrIcall set_wcam = nullptr;
    SetFloatIcall set_ortho = nullptr;
    SetFloatIcall set_fov = nullptr;
    SetRectIcall set_cam_rect = nullptr;
    SetFloatIcall set_plane = nullptr;
} g_mid_action;

void mid_prepare_cb(int stage) {
    if (stage != g_mid_action.stage || g_mid_action.kind == MidPrepareAction::None) return;
    switch (g_mid_action.kind) {
        case MidPrepareAction::ScaleFactor:
            g_mid_action.set_sf(reinterpret_cast<intptr_t>(g_mid_action.canvas), g_mid_action.fval);
            break;
        case MidPrepareAction::WorldCamera:
            g_mid_action.set_wcam(reinterpret_cast<intptr_t>(g_mid_action.canvas),
                                  reinterpret_cast<intptr_t>(g_mid_action.cam));
            break;
        case MidPrepareAction::CamMove:
            g_mid_action.t->set_local_position(g_mid_action.v3);
            break;
        case MidPrepareAction::CamOrthoSize:
            g_mid_action.set_ortho(reinterpret_cast<intptr_t>(g_mid_action.cam), g_mid_action.fval);
            break;
        case MidPrepareAction::CamFov:
            g_mid_action.set_fov(reinterpret_cast<intptr_t>(g_mid_action.cam), g_mid_action.fval);
            break;
        case MidPrepareAction::CamRect:
            g_mid_action.set_cam_rect(reinterpret_cast<intptr_t>(g_mid_action.cam), &g_mid_action.rval);
            break;
        case MidPrepareAction::PlaneDistance:
            g_mid_action.set_plane(reinterpret_cast<intptr_t>(g_mid_action.canvas), g_mid_action.fval);
            break;
        case MidPrepareAction::UnrelatedMove:
            g_mid_action.t->set_local_position(g_mid_action.v3);
            break;
        default: break;
    }
}

void test_rect_transform_noop_setters() {
    auto set_amin = get_icall<SetVec2Icall>("UnityEngine.RectTransform::set_anchorMin_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto set_amax = get_icall<SetVec2Icall>("UnityEngine.RectTransform::set_anchorMax_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto set_sd = get_icall<SetVec2Icall>("UnityEngine.RectTransform::set_sizeDelta_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto set_ap = get_icall<SetVec2Icall>("UnityEngine.RectTransform::set_anchoredPosition_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto set_piv = get_icall<SetVec2Icall>("UnityEngine.RectTransform::set_pivot_Injected(System.IntPtr,UnityEngine.Vector2&)");
    if (!set_amin || !set_amax || !set_sd || !set_ap || !set_piv) return;

    set_dimensions_change_observer_for_test(dim_observer);

    auto* pgo = new GameObject();
    auto* prt = new RectTransform();
    pgo->add_component(prt);
    prt->size_delta = {200.0f, 100.0f};
    prt->send_child_dimensions_change = true;
    auto* pmb = new MonoBehaviour();
    pmb->did_awake = true;
    pgo->add_component(pmb);

    auto* cgo = new GameObject();
    auto* crt = new RectTransform();
    cgo->add_component(crt);
    crt->anchor_min = {0.25f, 0.25f};
    crt->anchor_max = {0.75f, 0.75f};
    crt->size_delta = {40.0f, 30.0f};
    crt->anchored_position = {0.0f, 0.0f};
    crt->pivot = {0.5f, 0.5f};
    crt->set_parent(prt, false);
    auto* cmb = new MonoBehaviour();
    cmb->did_awake = true;
    cgo->add_component(cmb);

    const intptr_t c_ptr = reinterpret_cast<intptr_t>(crt);

    // Identical values must not bump transform_version, global transform_change_generation, or fire messages.
    g_dim_events.clear();
    const uint64_t tv0 = crt->transform_version;
    const uint64_t tg0 = transform_change_generation();
    Vector2 same_amin{0.25f, 0.25f};
    Vector2 same_amax{0.75f, 0.75f};
    Vector2 same_sd{40.0f, 30.0f};
    Vector2 neg_zero_ap{-0.0f, -0.0f};
    Vector2 same_piv{0.5f, 0.5f};
    set_amin(c_ptr, &same_amin);
    set_amax(c_ptr, &same_amax);
    set_sd(c_ptr, &same_sd);
    set_ap(c_ptr, &neg_zero_ap);
    set_piv(c_ptr, &same_piv);
    expect(crt->transform_version == tv0, "no-op RectTransform setters do not bump transform_version");
    expect(transform_change_generation() == tg0, "no-op RectTransform setters do not bump global transform_change_generation");
    expect(g_dim_events.empty(), "no-op RectTransform setters emit no dimension messages");

    // Changed sizeDelta must bump version, update rect immediately, and emit Self + Child messages.
    g_dim_events.clear();
    Vector2 new_sd{80.0f, 30.0f};
    set_sd(c_ptr, &new_sd);
    expect(crt->transform_version != tv0, "changed sizeDelta bumps transform_version");
    expect(std::fabs(crt->rect().width - 180.0f) < 1e-3f, "changed sizeDelta updates rect immediately");
    expect(g_dim_events.size() == 2 && g_dim_events[0].first == cmb->instance_id &&
               g_dim_events[0].second == DimensionMessage::Self && g_dim_events[1].first == pmb->instance_id &&
               g_dim_events[1].second == DimensionMessage::Child,
           "changed sizeDelta emits Self then parent Child dimension message");

    // Changed anchorMin / anchorMax must update layout and emit messages.
    g_dim_events.clear();
    Vector2 new_amin{0.0f, 0.25f};
    set_amin(c_ptr, &new_amin);
    expect(std::fabs(crt->rect().width - 230.0f) < 1e-3f, "changed anchorMin updates rect immediately");
    expect(g_dim_events.size() == 2, "changed anchorMin emits dimension messages");

    g_dim_events.clear();
    Vector2 new_amax{1.0f, 0.75f};
    set_amax(c_ptr, &new_amax);
    expect(std::fabs(crt->rect().width - 280.0f) < 1e-3f, "changed anchorMax updates rect immediately");
    expect(g_dim_events.size() == 2, "changed anchorMax emits dimension messages");

    // NaN must NOT be skipped by == early-return.
    const uint64_t tv_before_nan = crt->transform_version;
    Vector2 nan_sd{std::numeric_limits<float>::quiet_NaN(), 30.0f};
    set_sd(c_ptr, &nan_sd);
    expect(crt->transform_version != tv_before_nan && std::isnan(crt->size_delta.x),
           "NaN sizeDelta is not skipped by no-op early-return");

    set_dimensions_change_observer_for_test(nullptr);
    retire_object(cgo);
    retire_object(crt);
    retire_object(cmb);
    retire_object(pgo);
    retire_object(prt);
    retire_object(pmb);
    flush_graveyard();
}

void test_prepare_canvases_skip_and_invalidation(FastPathTrackingDevice& dev) {
    (void)dev;
    auto set_sf = get_icall<SetFloatIcall>("UnityEngine.Canvas::set_scaleFactor_Injected(System.IntPtr,System.Single)");
    auto set_wcam = get_icall<SetPtrIcall>("UnityEngine.Canvas::set_worldCamera_Injected(System.IntPtr,System.IntPtr)");
    auto set_ortho = get_icall<SetFloatIcall>("UnityEngine.Camera::set_orthographicSize_Injected(System.IntPtr,System.Single)");
    auto set_fov = get_icall<SetFloatIcall>("UnityEngine.Camera::set_fieldOfView_Injected(System.IntPtr,System.Single)");
    auto set_cam_rect = get_icall<SetRectIcall>("UnityEngine.Camera::set_rect_Injected(System.IntPtr,UnityEngine.Rect&)");
    auto set_plane = get_icall<SetFloatIcall>("UnityEngine.Canvas::set_planeDistance_Injected(System.IntPtr,System.Single)");
    if (!set_sf || !set_wcam || !set_ortho || !set_fov || !set_cam_rect || !set_plane) return;

    auto* cam1_go = new GameObject();
    auto* cam1_t = new Transform();
    cam1_go->add_component(cam1_t, false);
    auto* cam1 = new Camera();
    cam1->orthographic = true;
    cam1->orthographic_size = 5.0f;
    cam1_go->add_component(cam1, false);
    cam1_t->set_local_position({0.0f, 0.0f, -10.0f});

    auto* cam2_go = new GameObject();
    auto* cam2_t = new Transform();
    cam2_go->add_component(cam2_t, false);
    auto* cam2 = new Camera();
    cam2->orthographic = true;
    cam2->orthographic_size = 10.0f;
    cam2_go->add_component(cam2, false);
    cam2_t->set_local_position({100.0f, 50.0f, -20.0f});

    auto* cv_go = new GameObject();
    auto* cv_rt = new RectTransform();
    cv_go->add_component(cv_rt, false);
    auto* cv = new Canvas();
    cv->render_mode = 1;  // ScreenSpaceCamera
    cv->world_camera = cam1;
    cv->plane_distance = 10.0f;
    cv_go->add_component(cv, false);
    auto* cv_mb = new MonoBehaviour();
    cv_mb->did_awake = true;
    cv_go->add_component(cv_mb, false);

    auto* unrel_go = new GameObject();
    auto* unrel_t = new Transform();
    unrel_go->add_component(unrel_t, false);

    g_mid_action = {};
    g_mid_action.set_sf = set_sf;
    g_mid_action.set_wcam = set_wcam;
    g_mid_action.set_ortho = set_ortho;
    g_mid_action.set_fov = set_fov;
    g_mid_action.set_cam_rect = set_cam_rect;
    g_mid_action.set_plane = set_plane;
    set_prepare_canvas_callback_for_test(mid_prepare_cb);

    // Warm up pass 1.
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    CanvasCacheStats st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 2, "clean prepare_canvases skips passes 2 and 3 in O(1)");
    expect(std::fabs(cv_rt->size_delta.x - 960.0f) < 1e-2f, "initial prepare drives root RT width to 960");

    // Moving an unrelated transform inside preWillRenderCanvases STILL skips passes 2 and 3 in O(1).
    g_mid_action.stage = 0;
    g_mid_action.kind = MidPrepareAction::UnrelatedMove;
    g_mid_action.t = unrel_t;
    g_mid_action.v3 = {12.0f, 34.0f, 0.0f};
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 2, "unrelated transform move in preWillRenderCanvases still O(1)-skips passes 2 & 3");

    // Mutating scaleFactor in preWillRenderCanvases invalidates pass 2 and notifies dimensions change.
    set_dimensions_change_observer_for_test(dim_observer);
    g_dim_events.clear();
    g_mid_action.stage = 0;
    g_mid_action.kind = MidPrepareAction::ScaleFactor;
    g_mid_action.canvas = cv;
    g_mid_action.fval = 2.0f;
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 1, "scaleFactor mutation in preWillRenderCanvases runs pass 2 and skips pass 3");
    expect(std::fabs(cv_rt->size_delta.x - 480.0f) < 1e-2f, "scaleFactor=2 halves root RT width to 480");
    expect(!g_dim_events.empty(), "scaleFactor change fires OnRectTransformDimensionsChange");
    set_dimensions_change_observer_for_test(nullptr);

    // Mutating worldCamera in preWillRenderCanvases invalidates pass 2 and aligns to cam2.
    g_mid_action.stage = 0;
    g_mid_action.kind = MidPrepareAction::WorldCamera;
    g_mid_action.canvas = cv;
    g_mid_action.cam = cam2;
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 1, "worldCamera mutation in preWillRenderCanvases runs pass 2 and skips pass 3");
    expect(std::fabs(cv_rt->position().x - 100.0f) < 1e-2f && std::fabs(cv_rt->position().y - 50.0f) < 1e-2f,
           "worldCamera swap in preWillRenderCanvases aligns root RT to cam2");

    // Mutating camera transform in willRenderCanvases invalidates pass 3 and updates root RT position.
    g_mid_action.stage = 1;
    g_mid_action.kind = MidPrepareAction::CamMove;
    g_mid_action.t = cam2_t;
    g_mid_action.v3 = {150.0f, -25.0f, -20.0f};
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 1, "camera move in willRenderCanvases skips pass 2 and runs pass 3");
    expect(std::fabs(cv_rt->position().x - 150.0f) < 1e-2f && std::fabs(cv_rt->position().y - (-25.0f)) < 1e-2f,
           "camera move in willRenderCanvases updates root RT in pass 3");

    // Mutating Camera.orthographicSize in willRenderCanvases invalidates pass 3 and updates world_scale.
    const float scale_before = cv_rt->local_scale.x;
    g_mid_action.stage = 1;
    g_mid_action.kind = MidPrepareAction::CamOrthoSize;
    g_mid_action.cam = cam2;
    g_mid_action.fval = 20.0f;
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 1, "orthographicSize mutation in willRenderCanvases runs pass 3");
    expect(std::fabs(cv_rt->local_scale.x - scale_before * 2.0f) < 1e-4f,
           "orthographicSize doubling in willRenderCanvases doubles root RT scale in pass 3");

    // Mutating Camera.rect in willRenderCanvases invalidates pass 3 and updates root RT size.
    g_mid_action.stage = 1;
    g_mid_action.kind = MidPrepareAction::CamRect;
    g_mid_action.cam = cam2;
    g_mid_action.rval = {0.0f, 0.0f, 0.5f, 1.0f};
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    st = canvas_cache_stats_for_test();
    expect(st.prepare_pass_skips == 1, "Camera.rect mutation in willRenderCanvases runs pass 3");
    expect(std::fabs(cv_rt->size_delta.x - 240.0f) < 1e-2f, "Camera.rect half-width halves root RT width in pass 3");

    // Regression: a synchronous OnRectTransformDimensionsChange callback firing during pass 1 that moves
    // the camera must NOT be swallowed into last_key; pass 2 must re-drive to pick up the new camera pose!
    {
        static Transform* s_dim_move_cam_t = nullptr;
        static bool s_dim_moved = false;
        s_dim_move_cam_t = cam2_t;
        s_dim_moved = false;
        set_dimensions_change_observer_for_test([](int32_t, DimensionMessage) {
            if (!s_dim_moved && s_dim_move_cam_t) {
                s_dim_moved = true;
                s_dim_move_cam_t->set_local_position({77.0f, -12.0f, -10.0f});
            }
        });
        g_mid_action = {};
        // Trigger a resize in pass 1 (restore full Camera.rect) so OnRectTransformDimensionsChange fires in pass 1.
        Rect full_rect{0.0f, 0.0f, 1.0f, 1.0f};
        set_cam_rect(reinterpret_cast<intptr_t>(cam2), &full_rect);
        reset_canvas_cache_stats_for_test();
        prepare_canvases();
        st = canvas_cache_stats_for_test();
        set_dimensions_change_observer_for_test(nullptr);
        expect(s_dim_moved, "pass 1 resize invoked OnRectTransformDimensionsChange callback");
        expect(std::fabs(cv_rt->local_position.x - 77.0f) < 1e-2f && std::fabs(cv_rt->local_position.y + 12.0f) < 1e-2f,
               "camera move inside pass 1 OnRectTransformDimensionsChange is re-driven in pass 2 (not swallowed)");
        expect(st.prepare_pass_skips == 1, "pass 2 ran after dimensions callback, and pass 3 skipped cleanly");
    }

    // Regression: root canvas A uses a camera parented under later-driven root canvas B; driving B in pass 1
    // moves A's camera, so pass 2 must NOT skip and A must follow the moved camera within the same prepare_canvases().
    {
        auto* cam_b_go = new GameObject();
        auto* cam_b_t = new Transform();
        cam_b_go->add_component(cam_b_t, false);
        auto* cam_b = new Camera();
        cam_b->orthographic = true;
        cam_b->orthographic_size = 5.0f;
        cam_b_go->add_component(cam_b, false);

        auto* cam_a_go = new GameObject();
        auto* cam_a_t = new Transform();
        cam_a_go->add_component(cam_a_t, false);
        auto* cam_a = new Camera();
        cam_a->orthographic = true;
        cam_a->orthographic_size = 5.0f;
        cam_a_go->add_component(cam_a, false);

        // Create root canvas A BEFORE root canvas B so A is driven first.
        auto* cv_a_go = new GameObject();
        auto* cv_a_rt = new RectTransform();
        cv_a_go->add_component(cv_a_rt, false);
        auto* cv_a = new Canvas();
        cv_a->render_mode = 1;
        cv_a->world_camera = cam_a;
        cv_a->plane_distance = 10.0f;
        cv_a_go->add_component(cv_a, false);

        auto* cv_b_go = new GameObject();
        auto* cv_b_rt = new RectTransform();
        cv_b_go->add_component(cv_b_rt, false);
        auto* cv_b = new Canvas();
        cv_b->render_mode = 1;
        cv_b->world_camera = cam_b;
        cv_b->plane_distance = 10.0f;
        cv_b_go->add_component(cv_b, false);

        // Parent A's camera under B's RectTransform.
        cam_a_t->set_parent(cv_b_rt, false);
        cam_a_t->set_local_position({0.0f, 0.0f, 0.0f});
        prepare_canvases();

        // Move cam_b so driving B moves cv_b_rt and therefore moves cam_a!
        cam_b_t->set_local_position({42.0f, 13.0f, -10.0f});
        reset_canvas_cache_stats_for_test();
        prepare_canvases();
        st = canvas_cache_stats_for_test();
        const Vector3 cam_a_world = cam_a_t->position();
        expect(std::fabs(cv_a_rt->local_position.x - cam_a_world.x) < 1e-2f &&
                   std::fabs(cv_a_rt->local_position.y - cam_a_world.y) < 1e-2f,
               "root canvas A follows camera parented under later-driven root canvas B within same prepare_canvases()");
        expect(st.prepare_pass_skips == 1, "pass 2 re-ran to catch up A, then pass 3 skipped cleanly");

        retire_object(cv_b_go);
        retire_object(cv_b_rt);
        retire_object(cv_b);
        retire_object(cv_a_go);
        retire_object(cv_a_rt);
        retire_object(cv_a);
        retire_object(cam_a_go);
        retire_object(cam_a_t);
        retire_object(cam_a);
        retire_object(cam_b_go);
        retire_object(cam_b_t);
        retire_object(cam_b);
        flush_graveyard();
    }

    set_prepare_canvas_callback_for_test(nullptr);
    g_mid_action = {};
    retire_object(unrel_go);
    retire_object(unrel_t);
    retire_object(cv_go);
    retire_object(cv_rt);
    retire_object(cv);
    retire_object(cv_mb);
    retire_object(cam1_go);
    retire_object(cam1_t);
    retire_object(cam1);
    retire_object(cam2_go);
    retire_object(cam2_t);
    retire_object(cam2);
    flush_graveyard();
}

void test_reentrant_prepare(FastPathTrackingDevice& dev) {
    auto pixel_perfect = get_icall<void (*)(intptr_t, bool)>(
        "UnityEngine.Canvas::set_pixelPerfect_Injected(System.IntPtr,System.Boolean)");
    if (!pixel_perfect) return;
    auto* root = new GameObject();
    auto* rt = new RectTransform();
    root->add_component(rt, false);
    auto* cv = new Canvas();
    root->add_component(cv, false);
    auto child = make_ui_node(rt, "Child", nullptr, nullptr);
    auto* mb = new MonoBehaviour();
    mb->did_awake = true;
    child.go->add_component(mb, false);
    prepare_canvases();

    const int width = player::state.screen_width;
    const int device_width = dev.screen_width;
    auto restore_width = [&] {
        player::state.screen_width = width;
        dev.screen_width = device_width;
    };
    static std::function<void(int)> on_event;
    for (int stage : {0, 1}) {
        // A temporarily zero-sized backbuffer invalidates the inner drive without
        // changing any generation. The outer key matches again on callback return.
        bool entered = false;
        on_event = [&](int event) {
            if (entered || event != stage) return;
            entered = true;
            player::state.screen_width = dev.screen_width = 0;
            prepare_canvases();
            expect(!cv->driven_valid, "zero-width nested prepare invalidates the root");
            restore_width();
        };
        set_prepare_canvas_callback_for_test([](int event) { on_event(event); });
        prepare_canvases();
        set_prepare_canvas_callback_for_test(nullptr);
        expect(entered && cv->driven_valid, "outer prepare re-drives after an invalid nested pass");
        reset_canvas_cache_stats_for_test();
        prepare_canvases();
        expect(canvas_cache_stats_for_test().prepare_root_skips == 0,
               "outer prepare preserves the nested pass's invalid baseline");
    }

    const intptr_t id = reinterpret_cast<intptr_t>(cv);
    auto* other = new GameObject();
    auto* other_rt = new RectTransform();
    other->add_component(other_rt, false);
    auto* other_cv = new Canvas();
    pixel_perfect(id, true);
    prepare_canvases();
    child.rt->set_local_position({1, 0, 0});
    bool entered = false;
    on_event = [&](int target) {
        if (target != mb->instance_id || entered) return;
        entered = true;
        pixel_perfect(id, false);
        other->add_component(other_cv, false);
        prepare_canvases();
    };
    set_dimensions_change_observer_for_test([](int32_t target, DimensionMessage) { on_event(target); });
    prepare_canvases();
    expect(entered && !cv->pp_watching, "pixel-perfect movement callback prepared with pixel-perfect off");
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    const auto stats = canvas_cache_stats_for_test();
    expect(stats.prepare_root_skips == 1 && stats.rect_drive_fast_skips == 6,
           "nested prepare publishes the new drive key and both roots for all three passes");
    expect(stats.pixel_perfect_scans == 0, "outer notification cannot overwrite nested pixel-perfect state");

    // Even without re-entry, a change after the final drive must invalidate the
    // baseline. Restore the input before the next call to expose stale validity.
    pixel_perfect(id, true);
    prepare_canvases();
    child.rt->set_local_position({2, 0, 0});
    entered = false;
    on_event = [&](int target) {
        if (target != mb->instance_id) return;
        entered = true;
        player::state.screen_width = dev.screen_width = width + 1;
    };
    prepare_canvases();
    restore_width();
    set_dimensions_change_observer_for_test(nullptr);
    on_event = {};
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    expect(entered && canvas_cache_stats_for_test().prepare_root_skips == 0,
           "pixel-perfect callback changing drive inputs invalidates the final pass");

    for (Object* o : std::vector<Object*>{child.go, child.rt, child.cr, mb, root, rt, cv, other, other_rt, other_cv})
        retire_object(o);
    flush_graveyard();
}

void test_renderer_edits(FastPathTrackingDevice& dev) {
    using SetFlag = void (*)(intptr_t, bool);
    using SetCount = void (*)(intptr_t, int32_t);
    using SetMaterial = void (*)(intptr_t, intptr_t, int32_t);
    auto clip = get_icall<void (*)(intptr_t, const Rect*)>(
        "UnityEngine.CanvasRenderer::EnableRectClipping_Injected(System.IntPtr,UnityEngine.Rect&)");
    auto disable = get_icall<void (*)(intptr_t)>(
        "UnityEngine.CanvasRenderer::DisableRectClipping_Injected(System.IntPtr)");
    auto softness = get_icall<void (*)(intptr_t, const Vector2*)>(
        "UnityEngine.CanvasRenderer::set_clippingSoftness_Injected(System.IntPtr,UnityEngine.Vector2&)");
    auto color = get_icall<void (*)(intptr_t, const Color*)>(
        "UnityEngine.CanvasRenderer::SetColor_Injected(System.IntPtr,UnityEngine.Color&)");
    auto cull = get_icall<SetFlag>("UnityEngine.CanvasRenderer::set_cull_Injected(System.IntPtr,System.Boolean)");
    auto transparent = get_icall<SetFlag>(
        "UnityEngine.CanvasRenderer::set_cullTransparentMesh_Injected(System.IntPtr,System.Boolean)");
    auto pop = get_icall<SetFlag>(
        "UnityEngine.CanvasRenderer::set_hasPopInstruction_Injected(System.IntPtr,System.Boolean)");
    auto count = get_icall<SetCount>(
        "UnityEngine.CanvasRenderer::set_materialCount_Injected(System.IntPtr,System.Int32)");
    auto pop_count = get_icall<SetCount>(
        "UnityEngine.CanvasRenderer::set_popMaterialCount_Injected(System.IntPtr,System.Int32)");
    auto material = get_icall<SetMaterial>(
        "UnityEngine.CanvasRenderer::SetMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)");
    auto pop_material = get_icall<SetMaterial>(
        "UnityEngine.CanvasRenderer::SetPopMaterial_Injected(System.IntPtr,System.IntPtr,System.Int32)");
    auto texture = get_icall<SetPtrIcall>(
        "UnityEngine.CanvasRenderer::SetTexture_Injected(System.IntPtr,System.IntPtr)");
    auto alpha = get_icall<SetPtrIcall>(
        "UnityEngine.CanvasRenderer::SetAlphaTexture_Injected(System.IntPtr,System.IntPtr)");
    auto secondary_count = get_icall<SetCount>(
        "UnityEngine.CanvasRenderer::SetSecondaryTextureCount_Injected(System.IntPtr,System.Int32)");
    auto secondary = get_icall<void (*)(intptr_t, int32_t, managed::ManagedSpanWrapper*, intptr_t)>(
        "UnityEngine.CanvasRenderer::SetSecondaryTexture_Injected(System.IntPtr,System.Int32,"
        "UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr)");
    auto clear = get_icall<void (*)(intptr_t)>("UnityEngine.CanvasRenderer::Clear_Injected(System.IntPtr)");
    auto mesh = get_icall<SetPtrIcall>("UnityEngine.CanvasRenderer::SetMesh_Injected(System.IntPtr,System.IntPtr)");
    if (!clip || !disable || !softness || !color || !cull || !transparent || !pop || !count || !pop_count ||
        !material || !pop_material || !texture || !alpha || !secondary_count || !secondary || !clear || !mesh) return;

    auto* root = new GameObject();
    auto* rt = new RectTransform();
    root->add_component(rt, false);
    auto* cv = new Canvas();
    root->add_component(cv, false);
    auto* mat = make_mat_with_matrix(dev, "unity_ObjectToWorld");
    auto* alt = make_mat_with_matrix(dev, "unity_ObjectToWorld");
    auto* tex = new Texture2D();
    auto* quad = make_quad_mesh(-4, -4, 4, 4);
    auto* big = make_quad_mesh(-8, -8, 8, 8);
    auto n = make_ui_node(rt, "Graphic", quad, mat);
    const intptr_t id = reinterpret_cast<intptr_t>(n.cr);
    auto draw = [&] {
        dev.total_indices = 0;
        draw_canvas_tree(cv, cv->render_mode == 0, ~0u);
    };
    prepare_canvases();
    draw();
    draw();
    // Settle after each real change (including layout-incompatible rebuilds). Repeating
    // the exact same setter must take the scan-free path without writing new geometry.
    auto edit = [&](const char* name, auto change, int expected_indices = 6) {
        const auto before = cv->renderer_gen;
        change();
        expect(cv->renderer_gen != before, name);
        reset_canvas_cache_stats_for_test();
        draw();
        auto st = canvas_cache_stats_for_test();
        expect(!st.renderer_scan_skips && dev.total_indices == uint32_t(expected_indices), name);
        draw();
        draw();
        const auto after = cv->renderer_gen;
        const auto writes = dev.buffer_writes;
        reset_canvas_cache_stats_for_test();
        change();
        draw();
        st = canvas_cache_stats_for_test();
        expect(cv->renderer_gen == after && st.hits == 1 && st.renderer_scan_skips == 1 &&
                   dev.buffer_writes == writes && dev.total_indices == uint32_t(expected_indices), name);
    };
    const Rect a{0, 0, 40, 30}, b{0, 0, 35, 32};
    const Vector2 v{3, 4};
    const Color tint{0.2f, 0.3f, 0.4f, 1}, fade{0.2f, 0.3f, 0.4f, 0.5f};
    edit("enable clipping", [&] { clip(id, &a); });
    edit("change clipping rectangle", [&] { clip(id, &b); });
    edit("clipping softness", [&] { softness(id, &v); });
    edit("disable clipping", [&] { disable(id); });
    edit("restore retained clipping rectangle", [&] { clip(id, &b); });
    edit("tint", [&] { color(id, &tint); });
    edit("alpha only", [&] { color(id, &fade); });
    edit("mesh", [&] { mesh(id, reinterpret_cast<intptr_t>(big)); });
    expect(read_f32(dev.last_vb_bytes, 0) == -8.0f, "replacement mesh reached the GPU");
    edit("material", [&] { material(id, reinterpret_cast<intptr_t>(alt), 0); });
    edit("texture", [&] { texture(id, reinterpret_cast<intptr_t>(tex)); });
    edit("alpha texture", [&] { alpha(id, reinterpret_cast<intptr_t>(tex)); });
    edit("secondary texture count", [&] { secondary_count(id, 1); });
    char16_t label[] = u"_Extra";
    managed::ManagedSpanWrapper span{label, 6};
    edit("secondary texture", [&] { secondary(id, 0, &span, reinterpret_cast<intptr_t>(tex)); });
    label[1] = u'e';
    edit("rename secondary texture", [&] { secondary(id, 0, &span, reinterpret_cast<intptr_t>(tex)); });
    edit("cull transparent", [&] { transparent(id, false); });
    edit("cull", [&] { cull(id, true); }, 0);
    edit("uncull", [&] { cull(id, false); });
    edit("pop material", [&] { pop_material(id, reinterpret_cast<intptr_t>(mat), 0); });
    edit("enable pop", [&] { pop(id, true); }, 12);
    edit("disable pop", [&] { pop(id, false); });
    edit("clear pop material count", [&] { pop_count(id, 0); });
    edit("clear material count", [&] { count(id, 0); }, 0);
    edit("restore material", [&] { material(id, reinterpret_cast<intptr_t>(mat), 0); });

    edit("clear while retaining clipping", [&] { clear(id); }, 0);
    expect(n.cr->has_rect_clipping() && n.cr->data() && n.cr->data()->secondary_textures.empty(),
           "clear keeps clipping and drops secondary textures");
    disable(id);
    const Vector2 zero{};
    softness(id, &zero);
    clear(id);
    draw();
    draw();
    const auto no_data_gen = cv->renderer_gen;
    clear(id);
    mesh(id, 0);
    expect(!n.cr->data() && cv->renderer_gen == no_data_gen, "clear and null mesh leave NoData unchanged");
    auto* empty = new Mesh();
    edit("empty mesh invalidates NoData", [&] { mesh(id, reinterpret_cast<intptr_t>(empty)); }, 0);
    expect(n.cr->data() && n.cr->data()->source_mesh == empty, "empty mesh remains available to GetMesh");
    edit("clear empty mesh", [&] { clear(id); }, 0);

    // Compare bits without submitting non-finite values to the device.
    auto write_twice = [&](const char* name, auto write) {
        const auto before = cv->renderer_gen;
        write();
        const auto after = cv->renderer_gen;
        write();
        expect(after != before && cv->renderer_gen == after, name);
    };
    const Vector2 neg_zero{-0.0f, 0};
    write_twice("negative zero softness on NoData", [&] { softness(id, &neg_zero); });
    clear(id);
    expect(n.cr->data() && std::signbit(n.cr->data()->clipping_softness.x),
           "clear preserves negative zero softness");
    for (float x : {0.0f, -0.0f, std::numeric_limits<float>::quiet_NaN()}) {
        const Vector2 soft{x, 0};
        const Color col{x, 1, 1, 1};
        const Rect rect{x, 0, 20, 20};
        write_twice("softness distinguishes signed zero and skips identical NaN", [&] { softness(id, &soft); });
        write_twice("color distinguishes signed zero and skips identical NaN", [&] { color(id, &col); });
        write_twice("clipping distinguishes signed zero and skips identical NaN", [&] { clip(id, &rect); });
    }
    disable(id);
    softness(id, &zero);
    color(id, &tint);
    mesh(id, reinterpret_cast<intptr_t>(quad));
    material(id, reinterpret_cast<intptr_t>(mat), 0);
    draw();
    draw();

    auto pixel_perfect = get_icall<SetFlag>("UnityEngine.Canvas::set_pixelPerfect_Injected(System.IntPtr,System.Boolean)");
    if (pixel_perfect) {
        prepare_canvases();
        prepare_canvases();
        expect(!cv->pp_watching, "ordinary overlay needs no pixel-perfect watch");
        pixel_perfect(reinterpret_cast<intptr_t>(cv), true);
        prepare_canvases();
        expect(cv->pp_watching, "enabling pixel-perfect after a static frame establishes watches");
        pixel_perfect(reinterpret_cast<intptr_t>(cv), false);
        prepare_canvases();
        expect(!cv->pp_watching, "disabling pixel-perfect drops watches");
    }
    reset_canvas_cache_stats_for_test();
    dev.total_indices = 0;
    draw_canvas_tree(cv, false, 0);
    expect(dev.total_indices == 0 && canvas_cache_stats_for_test().misses == 0, "masked camera skips draw");
    // Headless preparation takes its backbuffer dimensions from player state.
    const auto old_width = player::state.screen_width;
    dev.screen_width = player::state.screen_width = 1024;
    prepare_canvases();
    draw();
    expect(rt->size_delta.x == 1024 && canvas_cache_stats_for_test().misses == 1,
           "backbuffer resize re-drives root and invalidates draw cache");
    dev.screen_width = player::state.screen_width = old_width;
    auto* cam_go = new GameObject();
    auto* cam_t = new Transform();
    cam_go->add_component(cam_t, false);
    auto* cam = new Camera();
    cam_go->add_component(cam, false);
    auto* target = new RenderTexture();
    target->width = 400;
    target->height = 300;
    cam->target_texture = target;
    cv->render_mode = 1;
    cv->world_camera = cam;
    bump_canvas_drive_generation();
    auto width = get_icall<SetCount>("UnityEngine.RenderTexture::set_width_Injected(System.IntPtr,System.Int32)");
    prepare_canvases();
    draw();
    draw();
    reset_canvas_cache_stats_for_test();
    prepare_canvases();
    expect(canvas_cache_stats_for_test().prepare_root_skips == 1 && rt->size_delta.x == 400,
           "unchanged camera target skips first drive pass");
    if (width) width(reinterpret_cast<intptr_t>(target), 640);
    prepare_canvases();
    draw();
    expect(rt->size_delta.x == 640 && canvas_cache_stats_for_test().misses == 1,
           "camera target resize invalidates drive and draw cache");

    draw();
    draw();
    n.go->set_active_self(false);
    draw();
    expect(dev.total_indices == 0, "deactivation hides a previously cached renderer");
    n.go->set_active_self(true);
    draw();
    expect(dev.total_indices == 6, "reactivation draws immediately");
    draw();
    n.rt->set_parent(nullptr, false);
    draw();
    expect(dev.total_indices == 0, "reparenting removes the renderer from the cache");
    n.rt->set_parent(rt, false);
    draw();
    expect(dev.total_indices == 6, "reparenting back restores the renderer");
    for (int i = 0; i < 6; ++i) draw();  // settle the cache after consecutive structural edits
    reset_canvas_cache_stats_for_test();
    draw();
    expect(canvas_cache_stats_for_test().renderer_scan_skips == 1, "static before renderer retirement");
    retire_object(n.cr);
    flush_graveyard();
    draw();
    expect(dev.total_indices == 0, "retired renderer absent after graveyard flush");

    for (Object* o : std::vector<Object*>{n.go, n.rt, root, rt, cv, cam_go, cam_t, cam, target, mat,
                                          mat->shader, alt, alt->shader, tex, quad, big, empty})
        retire_object(o);
    flush_graveyard();
}

void test_nested_renderer_depth(FastPathTrackingDevice& dev) {
    auto override_sorting = get_icall<void (*)(intptr_t, bool)>(
        "UnityEngine.Canvas::set_overrideSorting_Injected(System.IntPtr,System.Boolean)");
    if (!override_sorting) return;
    auto* root = new GameObject();
    auto* rt = new RectTransform();
    root->add_component(rt, false);
    auto* parent = new Canvas();
    root->add_component(parent, false);
    auto* mat = make_mat_with_matrix(dev, "unity_ObjectToWorld");
    auto* quad = make_quad_mesh(-4, -4, 4, 4);
    auto first = make_ui_node(rt, "First", quad, mat);
    auto child = make_ui_node(rt, "Nested", quad, mat);
    auto* sub = new Canvas();
    child.go->add_component(sub, false);
    auto skipped = make_ui_node(child.rt, "Empty", nullptr, nullptr);
    prepare_canvases();

    // Draw only the current owner so both caches survive the same-frame switches.
    for (int i = 0; i < 6; ++i) {
        const bool separate = i % 2 != 0;
        override_sorting(reinterpret_cast<intptr_t>(sub), separate);
        reset_canvas_cache_stats_for_test();
        draw_canvas_tree(separate ? sub : parent, true, ~0u);
        const int depth = separate ? 0 : 1;
        expect(child.cr->absolute_depth() == depth && skipped.cr->absolute_depth() == depth + 1,
               "switching canvas owner restores drawn and skipped renderer depths");
        if (i >= 2) {
            const auto stats = canvas_cache_stats_for_test();
            expect(stats.hits == 1 && !stats.renderer_scan_skips, "depth change invalidates the other owner's scan");
        }
    }
    for (Object* o : std::vector<Object*>{skipped.go, skipped.rt, skipped.cr, child.go, child.rt, child.cr, sub,
                                          first.go, first.rt, first.cr, root, rt, parent, quad, mat, mat->shader})
        retire_object(o);
    flush_graveyard();
}

void test_screenspace_camera_mvp_invariance_and_sparse_xforms(FastPathTrackingDevice& dev) {
    auto set_ortho = get_icall<SetFloatIcall>("UnityEngine.Camera::set_orthographicSize_Injected(System.IntPtr,System.Single)");
    auto set_fov = get_icall<SetFloatIcall>("UnityEngine.Camera::set_fieldOfView_Injected(System.IntPtr,System.Single)");
    auto set_sf = get_icall<SetFloatIcall>("UnityEngine.Canvas::set_scaleFactor_Injected(System.IntPtr,System.Single)");
    if (!set_ortho || !set_fov || !set_sf) return;

    Material* mvp_mat = make_mat_with_matrix(dev, "glstate_matrix_mvp", true);
    Material* world_mat = make_mat_with_matrix(dev, "unity_ObjectToWorld", false);
    Material* mv_mat = make_mat_with_matrix(dev, "unity_MatrixMV", false);
    Mesh* quad = make_quad_mesh(-10, -10, 10, 10);

    auto* cam_go = new GameObject();
    auto* cam_t = new Transform();
    cam_go->add_component(cam_t, false);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 5.0f;
    cam->near_clip = 0.3f;
    cam->far_clip = 100.0f;
    cam_go->add_component(cam, false);
    cam_t->set_local_position({0.0f, 0.0f, -10.0f});

    // A. MVP-only ScreenSpace-Camera canvas moving with camera keeps CB version unchanged (zero CB re-upload)
    //    and matches uncached draw bit-for-bit, then updates immediately on orthoSize/FOV/child change.
    auto* hud_go = new GameObject();
    auto* hud_rt = new RectTransform();
    hud_go->add_component(hud_rt, false);
    auto* hud_cv = new Canvas();
    hud_cv->render_mode = 1;
    hud_cv->world_camera = cam;
    hud_cv->plane_distance = 10.0f;
    hud_go->add_component(hud_cv, false);
    UiNode hud_item = make_ui_node(hud_rt, "HudMvpItem", quad, mvp_mat);

    auto draw_cam_canvas = [&](Canvas* c) {
        dev.draw_calls = 0;
        dev.total_indices = 0;
        prepare_canvases();
        set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());
        draw_canvas_tree(c, false, 0xffffffffu);
    };

    // Frame 1: builds cache & populates binding; Frame 2: warms replay state (last_env_key).
    set_canvas_cache_for_test(1);
    draw_cam_canvas(hud_cv);
    draw_cam_canvas(hud_cv);
    const std::vector<uint8_t> mvp_cb_at_origin = dev.last_vs_cb;
    const uint64_t ver_at_origin = dev.last_vs_cb_version;

    // Move camera (orthographic translation): vp * canvas_to_world stays bit-identical!
    cam_t->set_local_position({37.5f, -14.25f, -10.0f});
    dev.vs_cb_version_changes = 0;
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(hud_cv);
    CanvasCacheStats st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.misses == 0 && st.xform_gen_skips == 1,
           "MVP ScreenSpace-Camera canvas hits cache and O(1)-skips child transforms on camera move");
    expect(st.mvp_env_skips == 1, "MVP ScreenSpace-Camera canvas records mvp_env_skips on camera move");
    expect(dev.vs_cb_version_changes == 0 && dev.last_vs_cb_version == ver_at_origin,
           "MVP-only ScreenSpace-Camera draw keeps exact CB version (zero CB re-upload) when camera moves");
    expect(dev.last_vs_cb == mvp_cb_at_origin, "MVP CB bytes stay identical across camera translation");

    // Verify bit-for-bit agreement with uncached draw at moved camera position.
    set_canvas_cache_for_test(0);
    draw_cam_canvas(hud_cv);
    expect(dev.last_vs_cb == mvp_cb_at_origin, "cached MVP-only CB matches uncached draw bit-for-bit after camera move");
    set_canvas_cache_for_test(1);

    // Changing orthographicSize MUST update CB immediately (since canvas world_scale changes with orthoSize,
    // wait: for ScreenSpaceCamera, orthoSize changes both proj AND canvas world_scale, so proj itself changed!).
    dev.vs_cb_version_changes = 0;
    set_ortho(reinterpret_cast<intptr_t>(cam), 12.0f);
    draw_cam_canvas(hud_cv);
    expect(dev.vs_cb_version_changes > 0 && dev.last_vs_cb_version != ver_at_origin,
           "orthographicSize change immediately updates MVP/proj CB");
    const std::vector<uint8_t> cached_after_ortho = dev.last_vs_cb;
    set_canvas_cache_for_test(0);
    draw_cam_canvas(hud_cv);
    expect(dev.last_vs_cb == cached_after_ortho, "cached CB matches uncached draw after orthographicSize change");
    set_canvas_cache_for_test(1);

    // Perspective camera translation + FOV change.
    cam->orthographic = false;
    cam->field_of_view = 60.0f;
    bump_canvas_drive_generation();
    draw_cam_canvas(hud_cv);
    draw_cam_canvas(hud_cv);
    const std::vector<uint8_t> persp_cb0 = dev.last_vs_cb;
    const uint64_t persp_ver0 = dev.last_vs_cb_version;
    cam_t->set_local_position({-64.0f, 32.0f, -10.0f});
    dev.vs_cb_version_changes = 0;
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(hud_cv);
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.mvp_env_skips == 1 && dev.vs_cb_version_changes == 0 &&
               dev.last_vs_cb_version == persp_ver0 && dev.last_vs_cb == persp_cb0,
           "perspective ScreenSpace-Camera MVP-only draw skips CB re-upload on pure camera translation");

    dev.vs_cb_version_changes = 0;
    set_fov(reinterpret_cast<intptr_t>(cam), 90.0f);
    draw_cam_canvas(hud_cv);
    expect(dev.vs_cb_version_changes > 0 && dev.last_vs_cb_version != persp_ver0,
           "fieldOfView change immediately updates perspective ScreenSpace-Camera CB");
    const std::vector<uint8_t> cached_after_fov = dev.last_vs_cb;
    set_canvas_cache_for_test(0);
    draw_cam_canvas(hud_cv);
    expect(dev.last_vs_cb == cached_after_fov, "cached CB matches uncached draw after FOV change");
    set_canvas_cache_for_test(1);

    // Child RectTransform change inside ScreenSpace-Camera canvas updates rendered vertices immediately.
    const float child_vx0 = read_f32(dev.last_vb_bytes, 0);
    hud_item.rt->anchored_position.x = 45.0f;
    hud_item.rt->mark_transform_changed();
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(hud_cv);
    st = canvas_cache_stats_for_test();
    const float child_vx1 = read_f32(dev.last_vb_bytes, 0);
    expect(st.hits == 1 && std::fabs((child_vx1 - child_vx0) - 45.0f) < 1e-2f,
           "child RectTransform move inside ScreenSpace-Camera canvas updates vertices immediately");

    // B. Shaders reading unity_ObjectToWorld or unity_MatrixMV MUST still update CB when camera moves!
    cam->orthographic = true;
    cam->orthographic_size = 5.0f;
    cam_t->set_local_position({0.0f, 0.0f, -10.0f});
    bump_canvas_drive_generation();

    auto* world_cv_go = new GameObject();
    auto* world_cv_rt = new RectTransform();
    world_cv_go->add_component(world_cv_rt, false);
    auto* world_cv = new Canvas();
    world_cv->render_mode = 1;
    world_cv->world_camera = cam;
    world_cv->plane_distance = 10.0f;
    world_cv_go->add_component(world_cv, false);
    UiNode world_item = make_ui_node(world_cv_rt, "HudWorldItem", quad, world_mat);
    (void)world_item;

    draw_cam_canvas(world_cv);
    draw_cam_canvas(world_cv);
    const uint64_t world_ver0 = dev.last_vs_cb_version;
    cam_t->set_local_position({22.0f, 9.0f, -10.0f});
    dev.vs_cb_version_changes = 0;
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(world_cv);
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.mvp_env_skips == 0 && dev.vs_cb_version_changes > 0 &&
               dev.last_vs_cb_version != world_ver0,
           "unity_ObjectToWorld UI shader does NOT skip env sync when camera moves");
    expect(std::fabs(read_f32(dev.last_vs_cb, 12 * 4) - 22.0f) < 1e-3f &&
               std::fabs(read_f32(dev.last_vs_cb, 13 * 4) - 9.0f) < 1e-3f,
           "unity_ObjectToWorld UI shader receives updated canvas_to_world matrix");

    auto* mv_cv_go = new GameObject();
    auto* mv_cv_rt = new RectTransform();
    mv_cv_go->add_component(mv_cv_rt, false);
    auto* mv_cv = new Canvas();
    mv_cv->render_mode = 1;
    mv_cv->world_camera = cam;
    mv_cv->plane_distance = 10.0f;
    mv_cv_go->add_component(mv_cv, false);
    UiNode mv_item = make_ui_node(mv_cv_rt, "HudMvItem", quad, mv_mat);
    (void)mv_item;

    draw_cam_canvas(mv_cv);
    draw_cam_canvas(mv_cv);
    const uint64_t mv_ver0 = dev.last_vs_cb_version;
    cam_t->set_local_position({55.0f, -11.0f, -10.0f});
    dev.vs_cb_version_changes = 0;
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(mv_cv);
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.mvp_env_skips == 0 && dev.vs_cb_version_changes > 0 &&
               dev.last_vs_cb_version != mv_ver0,
           "unity_MatrixMV UI shader does NOT skip env sync when camera moves");

    // C. Nested overrideSorting=true Canvas under a moving ScreenSpace-Camera root Canvas stays cache-hit
    //    (bit-invariant start_to_canvas without root inverse precision drift).
    auto* holder_go = new GameObject();
    auto* holder_rt = new RectTransform();
    holder_go->add_component(holder_rt, false);
    holder_rt->set_parent(hud_rt, false);
    holder_rt->anchored_position = {17.25f, -9.5f};
    holder_rt->mark_transform_changed();

    auto* sub_go = new GameObject();
    auto* sub_rt = new RectTransform();
    sub_go->add_component(sub_rt, false);
    auto* sub_cv = new Canvas();
    sub_cv->override_sorting = true;
    sub_cv->sorting_order = 5;
    sub_go->add_component(sub_cv, false);
    sub_rt->set_parent(holder_rt, false);
    UiNode sub_item = make_ui_node(sub_rt, "NestedSubItem", quad, mvp_mat);
    (void)sub_item;

    draw_cam_canvas(sub_cv);
    draw_cam_canvas(sub_cv);
    const uint64_t sub_ver0 = dev.last_vs_cb_version;
    cam_t->set_local_position({123.4567f, -89.1234f, -10.0f});
    dev.vs_cb_version_changes = 0;
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(sub_cv);
    st = canvas_cache_stats_for_test();
    expect(st.hits == 1 && st.misses == 0 && st.xform_gen_skips == 1,
           "nested overrideSorting canvas hits cache under moving ScreenSpace-Camera root without float drift");
    expect(dev.vs_cb_version_changes == 0 && dev.last_vs_cb_version == sub_ver0,
           "nested overrideSorting MVP-only canvas skips CB re-upload on camera translation");

    // Moving intermediate holder_rt between root and nested canvas still invalidates and updates vertices.
    const float sub_vx0 = read_f32(dev.last_vb_bytes, 0);
    holder_rt->anchored_position.x += 20.0f;
    holder_rt->mark_transform_changed();
    reset_canvas_cache_stats_for_test();
    draw_cam_canvas(sub_cv);
    st = canvas_cache_stats_for_test();
    const float sub_vx1 = read_f32(dev.last_vb_bytes, 0);
    expect(st.misses == 1 && std::fabs((sub_vx1 - sub_vx0) - 20.0f) < 1e-2f,
           "moving intermediate ancestor between root and nested canvas invalidates start_to_canvas");

    // D. Sparse dirty-transform validation on a large canvas (20 watched transforms > kInlineMax=8):
    //    moving 1 child updates it in O(1) without scanning the other 19 transforms, and >4 dirty falls back cleanly.
    auto* big_go = new GameObject();
    auto* big_rt = new RectTransform();
    big_go->add_component(big_rt, false);
    auto* big_cv = new Canvas();
    big_cv->render_mode = 0;
    big_go->add_component(big_cv, false);
    std::vector<UiNode> big_nodes;
    for (int i = 0; i < 20; ++i) {
        big_nodes.push_back(make_ui_node(big_rt, "BigItem", quad, (i == 19) ? world_mat : mvp_mat));
    }
    // Add a nested child under node 5 so parent+child propagation in sparse path is exercised too.
    UiNode big_nested = make_ui_node(big_nodes[5].rt, "BigNested", quad, mv_mat);

    auto draw_overlay = [&](Canvas* c) {
        dev.draw_calls = 0;
        dev.total_indices = 0;
        dev.all_vb_bytes.clear();
        set_render_matrices(Matrix4::identity(), Matrix4::ortho(-100, 100, -100, 100, -100, 100), Matrix4::identity());
        draw_canvas_tree(c, true, 0xffffffffu);
    };

    draw_overlay(big_cv);
    const float leaf19_vx0 = read_f32(dev.last_vb_bytes, 0);
    // big_nested uses mv_mat (draw index 1: items 0..5 share mvp_mat, big_nested is mv_mat, items 6..18 share mvp_mat, item 19 is world_mat).
    expect(dev.all_vb_bytes.size() == 4, "big_cv produces 4 material batches");
    const float nested_vx0 = dev.all_vb_bytes.size() >= 2 ? read_f32(dev.all_vb_bytes[1], 0) : 0.0f;

    // Move only node 19 (1 dirty transform out of 21): sparse path skips scanning the other 20 transforms!
    big_nodes[19].rt->anchored_position.x = 64.0f;
    big_nodes[19].rt->mark_transform_changed();
    reset_canvas_cache_stats_for_test();
    draw_overlay(big_cv);
    st = canvas_cache_stats_for_test();
    const float leaf19_vx1 = read_f32(dev.last_vb_bytes, 0);
    expect(st.hits == 1 && st.xform_sparse_skips == 1 && st.xform_version_skips == 0,
           "large canvas with 1 moved child takes sparse dirty-transform fast path without scanning siblings");
    expect(std::fabs((leaf19_vx1 - leaf19_vx0) - 64.0f) < 1e-2f,
           "sparse dirty-transform fast path updates moved child vertex position");

    // Move parent node 5 AND its child big_nested together: parent subtree propagation updates child geometry cleanly.
    big_nodes[5].rt->anchored_position.x = 15.0f;
    big_nodes[5].rt->mark_transform_changed();
    big_nested.rt->anchored_position.x = 10.0f;
    big_nested.rt->mark_transform_changed();
    reset_canvas_cache_stats_for_test();
    draw_overlay(big_cv);
    st = canvas_cache_stats_for_test();
    const float nested_vx1 = dev.all_vb_bytes.size() >= 2 ? read_f32(dev.all_vb_bytes[1], 0) : 0.0f;
    expect(st.hits == 1 && st.xform_sparse_skips == 1 && st.xform_version_skips == 0,
           "moving parent + child together takes sparse dirty-transform fast path without duplicate walk");
    expect(std::fabs((nested_vx1 - nested_vx0) - 25.0f) < 1e-2f,
           "parent+child sparse update moves nested child vertices by parent(15) + child(10)");

    // Dirty a child transform and retire + flush it before validation: no UAF, cache rebuilds cleanly.
    big_nodes[18].rt->anchored_position.x = 33.0f;
    big_nodes[18].rt->mark_transform_changed();
    retire_object(big_nodes[18].go);
    retire_object(big_nodes[18].rt);
    retire_object(big_nodes[18].cr);
    big_nodes[18] = {};
    flush_graveyard();
    draw_overlay(big_cv);
    expect(dev.draw_calls > 0, "dirty-then-retire+flush before canvas validation runs without UAF");

    // Move 6 transforms (> kMaxDirtyTransforms=4): cleanly overflows to full scan and updates node 19 too.
    for (int i = 0; i < 5; ++i) {
        big_nodes[i].rt->anchored_position.x = float(i + 1) * 5.0f;
        big_nodes[i].rt->mark_transform_changed();
    }
    big_nodes[19].rt->anchored_position.x = 90.0f;
    big_nodes[19].rt->mark_transform_changed();
    reset_canvas_cache_stats_for_test();
    draw_overlay(big_cv);
    st = canvas_cache_stats_for_test();
    const float leaf19_vx2 = read_f32(dev.last_vb_bytes, 0);
    expect(st.hits == 1 && st.xform_sparse_skips == 0 && st.xform_version_skips > 0,
           "moving >4 transforms overflows cleanly to full scan");
    expect(std::fabs((leaf19_vx2 - leaf19_vx0) - 90.0f) < 1e-2f,
           "overflow fallback updates all moved transforms");

    // Cleanup.
    for (auto& n : big_nodes) {
        retire_object(n.go);
        retire_object(n.rt);
        retire_object(n.cr);
    }
    retire_object(big_nested.go);
    retire_object(big_nested.rt);
    retire_object(big_nested.cr);
    retire_object(big_go);
    retire_object(big_rt);
    retire_object(big_cv);
    retire_object(sub_item.go);
    retire_object(sub_item.rt);
    retire_object(sub_item.cr);
    retire_object(sub_go);
    retire_object(sub_rt);
    retire_object(sub_cv);
    retire_object(holder_go);
    retire_object(holder_rt);
    retire_object(mv_item.go);
    retire_object(mv_item.rt);
    retire_object(mv_item.cr);
    retire_object(mv_cv_go);
    retire_object(mv_cv_rt);
    retire_object(mv_cv);
    retire_object(world_item.go);
    retire_object(world_item.rt);
    retire_object(world_item.cr);
    retire_object(world_cv_go);
    retire_object(world_cv_rt);
    retire_object(world_cv);
    retire_object(hud_item.go);
    retire_object(hud_item.rt);
    retire_object(hud_item.cr);
    retire_object(hud_go);
    retire_object(hud_rt);
    retire_object(hud_cv);
    retire_object(cam_go);
    retire_object(cam_t);
    retire_object(cam);
    retire_object(mvp_mat);
    retire_object(world_mat);
    retire_object(mv_mat);
    retire_object(quad);
    flush_graveyard();
}

void test_ui_unorm8_vertex_color_packing(FastPathTrackingDevice& dev) {
    Material* mat = make_mat_with_matrix(dev, "glstate_matrix_mvp", false);

    // Quad mesh with UNorm8x4 color and UV0 (pos=12B, col=4B, uv0=8B -> 24B UNorm8 vs 36B Float32).
    auto make_uv_quad = [](uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        auto* m = new Mesh();
        const float pos[12] = {0, 0, 0, 10, 0, 0, 10, 10, 0, 0, 10, 0};
        const uint8_t col[16] = {r, g, b, a, r, g, b, a, r, g, b, a, r, g, b, a};
        const float uv[8] = {0, 0, 1, 0, 1, 1, 0, 1};
        const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, false);
        m->set_channel(3, gfx::AttribFormat::UNorm8, 4, col, 4, false);
        m->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4, false);
        m->set_indices(0, 0, idx, 6, false, 0);
        return m;
    };
    Mesh* quad_u8 = make_uv_quad(128, 64, 32, 200);

    auto* cv_go = new GameObject();
    auto* cv_rt = new RectTransform();
    cv_go->add_component(cv_rt, false);
    auto* cv = new Canvas();
    cv->render_mode = 0;
    cv_go->add_component(cv, false);

    UiNode n0 = make_ui_node(cv_rt, "U8Item0", quad_u8, mat);
    UiNode n1 = make_ui_node(cv_rt, "U8Item1", quad_u8, mat);

    auto draw_ov = [&]() {
        dev.draw_calls = 0;
        dev.total_indices = 0;
        dev.last_vb_bytes.clear();
        set_render_matrices(Matrix4::identity(), Matrix4::ortho(-100, 100, -100, 100, -100, 100), Matrix4::identity());
        draw_canvas_tree(cv, true, 0xffffffffu);
    };

    // 1. All-unit-tint UNorm8x4 merged batch uses compact 24-byte stride (pos 12 + UNorm8x4 4 + uv0 8).
    draw_ov();
    expect(dev.draw_calls == 1 && dev.total_indices == 12, "UNorm8 UI batch merges 2 widgets into 1 draw");
    expect(dev.last_stride == 24 && dev.last_color_format == gfx::AttribFormat::UNorm8,
           "UNorm8 UI batch uses 24-byte stride and AttribFormat::UNorm8");
    expect(dev.last_vb_bytes.size() >= 24 && dev.last_vb_bytes[12] == 128 && dev.last_vb_bytes[13] == 64 &&
               dev.last_vb_bytes[14] == 32 && dev.last_vb_bytes[15] == 200,
           "UNorm8 UI batch copies exact RGBA8 color bytes at offset 12");

    // 2. 3-widget mixed batch: untinted n0 + untinted n1 materialize batch.verts at 24B UNorm8x4 stride
    //    (8 vertices), then tinted n2 triggers the backward in-place widening loop in
    //    upgrade_canvas_batch_to_float32_color() to 36B Float32x4 WITHOUT splitting the batch (still 1 draw!).
    Mesh* quad_u8_n1 = make_uv_quad(20, 40, 60, 255);
    Mesh* quad_u8_n2 = make_uv_quad(200, 100, 50, 255);
    UiNode n2 = make_ui_node(cv_rt, "U8Item2", quad_u8_n2, mat);
    n0.rt->anchored_position = {1.0f, 2.0f};
    n0.rt->mark_transform_changed();
    n1.cr->set_mesh(quad_u8_n1);
    n1.rt->anchored_position = {30.0f, 40.0f};
    n1.rt->mark_transform_changed();
    n2.rt->anchored_position = {70.0f, 80.0f};
    n2.rt->mark_transform_changed();
    n2.cr->set_color({0.5f, 0.25f, 1.0f, 0.5f});
    cv->structure_gen++;
    draw_ov();
    expect(dev.draw_calls == 1 && dev.total_indices == 18,
           "3-widget mixed untinted+untinted+tinted UI batch stays merged in 1 draw (18 indices)");
    expect(dev.last_stride == 36 && dev.last_color_format == gfx::AttribFormat::Float32,
           "3-widget mixed UI batch upgrades in-place from 24B UNorm8x4 to 36B Float32x4");
    expect(dev.last_vb_bytes.size() >= 12u * 36u,
           "3-widget upgraded VB contains all 12 * 36 = 432 bytes");
    auto check_vert = [&](size_t vidx, float ex, float ey, float er, float eg, float eb, float ea, float eu, float ev,
                          const char* msg) {
        const size_t base = vidx * 36u;
        expect(std::fabs(read_f32(dev.last_vb_bytes, base + 0) - ex) < 1e-4f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 4) - ey) < 1e-4f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 12) - er) < 1e-5f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 16) - eg) < 1e-5f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 20) - eb) < 1e-5f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 24) - ea) < 1e-5f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 28) - eu) < 1e-5f &&
                   std::fabs(read_f32(dev.last_vb_bytes, base + 32) - ev) < 1e-5f,
               msg);
    };
    // Widget 0 (verts 0..3): anchored (1,2), color (128,64,32,200)/255, quad (0..10), uv (0..1)
    check_vert(0, 1.0f, 2.0f, 128.0f / 255.0f, 64.0f / 255.0f, 32.0f / 255.0f, 200.0f / 255.0f, 0.0f, 0.0f,
               "widened widget 0 v0 preserves pos, color, and uv");
    check_vert(2, 11.0f, 12.0f, 128.0f / 255.0f, 64.0f / 255.0f, 32.0f / 255.0f, 200.0f / 255.0f, 1.0f, 1.0f,
               "widened widget 0 v2 preserves pos, color, and uv");
    // Widget 1 (verts 4..7): anchored (30,40), color (20,40,60,255)/255, quad (0..10), uv (0..1)
    check_vert(4, 30.0f, 40.0f, 20.0f / 255.0f, 40.0f / 255.0f, 60.0f / 255.0f, 1.0f, 0.0f, 0.0f,
               "widened widget 1 v0 preserves pos, color, and uv");
    check_vert(7, 30.0f, 50.0f, 20.0f / 255.0f, 40.0f / 255.0f, 60.0f / 255.0f, 1.0f, 0.0f, 1.0f,
               "widened widget 1 v3 preserves pos, color, and uv");
    // Widget 2 (verts 8..11): anchored (70,80), color (200,100,50,255)/255 * (0.5,0.25,1.0,0.5)
    check_vert(8, 70.0f, 80.0f, (200.0f / 255.0f) * 0.5f, (100.0f / 255.0f) * 0.25f, 50.0f / 255.0f, 0.5f, 0.0f, 0.0f,
               "appended tinted widget 2 v0 has exact tinted pos, color, and uv");
    check_vert(10, 80.0f, 90.0f, (200.0f / 255.0f) * 0.5f, (100.0f / 255.0f) * 0.25f, 50.0f / 255.0f, 0.5f, 1.0f, 1.0f,
               "appended tinted widget 2 v2 has exact tinted pos, color, and uv");

    // 3. Restoring unit tint returns to 24-byte UNorm8x4 on rebuild, and switching mesh color channel to
    //    Float32x4 cleanly invalidates and falls back to 36-byte Float32x4.
    n2.cr->set_color({1.0f, 1.0f, 1.0f, 1.0f});
    cv->structure_gen++;
    draw_ov();
    expect(dev.last_stride == 24 && dev.last_color_format == gfx::AttribFormat::UNorm8,
           "restoring unit tint returns to 24-byte UNorm8x4");

    auto* quad_f32 = new Mesh();
    const float pos[12] = {0, 0, 0, 10, 0, 0, 10, 10, 0, 0, 10, 0};
    const float fcol[16] = {1.5f, 0.25f, 0.5f, 1.0f, 1.5f, 0.25f, 0.5f, 1.0f,
                            1.5f, 0.25f, 0.5f, 1.0f, 1.5f, 0.25f, 0.5f, 1.0f};
    const float uv[8] = {0, 0, 1, 0, 1, 1, 0, 1};
    const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
    quad_f32->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4, false);
    quad_f32->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(fcol), 4, false);
    quad_f32->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4, false);
    quad_f32->set_indices(0, 0, idx, 6, false, 0);
    n0.cr->set_mesh(quad_f32);
    draw_ov();
    expect(dev.draw_calls == 1 && dev.last_stride == 36 && dev.last_color_format == gfx::AttribFormat::Float32,
           "HDR Float32x4 mesh color invalidates UNorm8 layout and upgrades batch cleanly");
    expect(std::fabs(read_f32(dev.last_vb_bytes, 12) - 1.5f) < 1e-6f,
           "HDR Float32x4 vertex color value (> 1.0) preserved without clamping");

    retire_object(n0.go);
    retire_object(n0.rt);
    retire_object(n0.cr);
    retire_object(n1.go);
    retire_object(n1.rt);
    retire_object(n1.cr);
    retire_object(n2.go);
    retire_object(n2.rt);
    retire_object(n2.cr);
    retire_object(cv_go);
    retire_object(cv_rt);
    retire_object(cv);
    retire_object(mat);
    retire_object(quad_u8);
    retire_object(quad_u8_n1);
    retire_object(quad_u8_n2);
    retire_object(quad_f32);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    FastPathTrackingDevice dev;
    set_device_for_test(&dev);
    set_canvas_cache_for_test(1);

    test_rect_transform_noop_setters();
    test_prepare_canvases_skip_and_invalidation(dev);
    test_reentrant_prepare(dev);
    test_screenspace_camera_mvp_invariance_and_sparse_xforms(dev);
    test_ui_unorm8_vertex_color_packing(dev);
    test_renderer_edits(dev);
    test_nested_renderer_depth(dev);

    set_canvas_cache_for_test(-1);
    set_device_for_test(nullptr);

    if (g_failures) {
        std::fprintf(stderr, "ui_canvas_fastpath_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: ui_canvas_fastpath_test\n");
    return 0;
}

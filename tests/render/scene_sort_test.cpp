// Scene renderer sorting and SpriteMask interaction (render/sprite.cpp):
// - opaque (queue <= 2500) vs transparent (queue > 2500), including the 2500/2501 boundary, opaque queue and
//   front-to-back ordering, and real depth-buffer occlusion of further transparent renderers;
// - transparent sorting priority: sortingLayer order -> sortingOrder -> RenderQueue -> distance back-to-front
//   (orthographic and perspective) -> creation tie-breaker;
// - ParticleSystemRenderer.sortingFudge biasing transparent distance (lower draws in front, sortingOrder wins);
// - creation tie-breaker across same-type, opaque, and cross-type renderers;
// - SpriteMask mask_interaction (None, VisibleInsideMask, VisibleOutsideMask) across all six mask-interacting
//   renderer types (SpriteRenderer, SpriteShapeRenderer, LineRenderer, TrailRenderer, TilemapRenderer in Chunk
//   and Individual modes, and ParticleSystemRenderer), plus no-mask, custom sorting range (exclusive back,
//   inclusive front, cross-layer), SortingGroup isolation, and camera culling_mask isolation.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "particles/particles.h"
#include "render/camera.h"
#include "test_env.h"
#include "player/player.h"
#include "render/formats.h"
#include "render/line.h"
#include "render/material.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

#ifdef _WIN32
#include <windows.h>
#include <d3dcompiler.h>
#endif

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

bool close_to(uint8_t a, int b) { return std::abs(int(a) - b) <= 3; }

bool is_rgb(const uint8_t px[4], int r, int g, int b) {
    return close_to(px[0], r) && close_to(px[1], g) && close_to(px[2], b);
}

constexpr Color kRed{1.0f, 0.0f, 0.0f, 1.0f};
constexpr Color kGreen{0.0f, 1.0f, 0.0f, 1.0f};
constexpr Color kBlue{0.0f, 0.0f, 1.0f, 1.0f};
constexpr Color kBg{20.0f / 255.0f, 20.0f / 255.0f, 20.0f / 255.0f, 1.0f};

bool is_red(const uint8_t px[4]) { return is_rgb(px, 255, 0, 0); }
bool is_green(const uint8_t px[4]) { return is_rgb(px, 0, 255, 0); }
bool is_blue(const uint8_t px[4]) { return is_rgb(px, 0, 0, 255); }
bool is_bg(const uint8_t px[4]) { return is_rgb(px, 20, 20, 20); }

// Sorting layer unique IDs configured in assets::settings().
constexpr int32_t kLayerBg = 100;       // order 0
constexpr int32_t kLayerDefault = 0;    // order 1
constexpr int32_t kLayerMid = 200;      // order 2
constexpr int32_t kLayerFg = 300;       // order 3

struct CompiledVertexColor {
    std::shared_ptr<gfx::Program> vs;
    std::shared_ptr<gfx::Program> ps;
};

bool compile_vertex_color_programs(gfx::Device* dev, CompiledVertexColor& out) {
#ifdef _WIN32
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    if (!dc) return false;
    auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(dc, "D3DCompile")));
    if (!compile) return false;
    const char* vs_src =
        "cbuffer UnityPerDraw : register(b0) { float4x4 glstate_matrix_mvp; };"
        "struct In { float3 pos : POSITION; float4 col : COLOR; };"
        "struct Out { float4 pos : SV_Position; float4 col : COLOR; };"
        "Out main(In i) { Out o; o.pos = mul(glstate_matrix_mvp, float4(i.pos, 1)); o.col = i.col; return o; }";
    const char* ps_src =
        "float4 main(float4 pos : SV_Position, float4 col : COLOR) : SV_Target { return col; }";
    ID3DBlob *vsb = nullptr, *psb = nullptr;
    const bool built =
        SUCCEEDED(compile(vs_src, std::strlen(vs_src), nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, nullptr)) &&
        SUCCEEDED(compile(ps_src, std::strlen(ps_src), nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, nullptr));
    auto vsp = built ? dev->create_program(gfx::Stage::Vertex, vsb->GetBufferPointer(), vsb->GetBufferSize()) : nullptr;
    auto psp = built ? dev->create_program(gfx::Stage::Fragment, psb->GetBufferPointer(), psb->GetBufferSize()) : nullptr;
    if (vsb) vsb->Release();
    if (psb) psb->Release();
    if (!vsp || !psp) return false;
    out.vs = std::shared_ptr<gfx::Program>(std::move(vsp));
    out.ps = std::shared_ptr<gfx::Program>(std::move(psp));
    return true;
#else
    (void)dev;
    (void)out;
    return false;
#endif
}

render::Material* make_material(const CompiledVertexColor& prog, const char* name, int32_t queue, float ztest,
                                float zwrite) {
    auto* sh = new render::Shader();
    sh->name = name;
    auto sd = std::make_shared<render::ShaderData>();
    sd->name = name;
    sd->ok = true;
    render::SubShader sub;
    render::ShaderPass pass;
    pass.state.ztest = {ztest, -1};
    pass.state.zwrite = {zwrite, -1};
    pass.state.cull = {0, -1};  // Off

    render::ProgramVariant vv;
    vv.program = prog.vs;
    render::CBLayout cb;
    cb.name = "UnityPerDraw";
    cb.slot = 0;
    cb.size = 64;
    render::CBParam mvp;
    mvp.name = "glstate_matrix_mvp";
    mvp.prop = render::property_id("glstate_matrix_mvp");
    mvp.offset = 0;
    mvp.rows = 4;
    mvp.columns = 4;
    mvp.matrix = true;
    cb.params.push_back(mvp);
    vv.cbs.push_back(cb);
    pass.vs.variants.push_back(std::move(vv));

    render::ProgramVariant pv;
    pv.program = prog.ps;
    pass.ps.variants.push_back(std::move(pv));

    sub.passes.push_back(std::move(pass));
    sd->subshaders.push_back(std::move(sub));
    sh->data = std::move(sd);

    auto* mat = new render::Material();
    mat->name = name;
    mat->shader = sh;
    mat->render_queue = queue;
    return mat;
}

render::Sprite* make_quad_sprite(float width, float height) {
    auto* sp = new render::Sprite();
    sp->rect = {0, 0, width, height};
    sp->pixels_per_unit = 1.0f;
    sp->pivot_norm = {0.5f, 0.5f};
    sp->build_fallback_quad();
    return sp;
}

Camera* make_camera(render::RenderTexture* target, bool ortho = true) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->local_position = {0.0f, 0.0f, -10.0f};
    go->set_active_self(true);
    auto* cam = new Camera();
    go->add_component(cam);
    cam->orthographic = ortho;
    cam->orthographic_size = 5.0f;
    cam->field_of_view = 60.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam->clear_flags = 2;  // SolidColor (clears color + depth + stencil)
    cam->background = kBg;
    cam->allow_hdr = false;
    cam->target_texture = target;
    return cam;
}

struct SceneScope {
    std::vector<GameObject*> gos;
    ~SceneScope() { clear(); }
    GameObject* track(GameObject* go) {
        gos.push_back(go);
        return go;
    }
    void destroy_now(GameObject* go) {
        gos.erase(std::remove(gos.begin(), gos.end(), go), gos.end());
        if (go && !go->is_destroyed()) player::destroy_immediate(go);
        flush_graveyard();
    }
    void clear() {
        for (GameObject* go : gos) {
            if (go && !go->is_destroyed()) player::destroy_immediate(go);
        }
        gos.clear();
        flush_graveyard();
    }
};

GameObject* make_sprite_go(SceneScope& sc, render::Sprite* sp, Color color, render::Material* mat, float z,
                           int32_t layer_id = kLayerDefault, int32_t order = 0, int32_t mask_int = 0,
                           Transform* parent = nullptr) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    if (parent) t->set_parent(parent, false);
    t->local_position = {0.0f, 0.0f, z};
    auto* sr = new render::SpriteRenderer();
    sr->sprite = sp;
    sr->color = color;
    sr->set_shared_material(0, mat);
    sr->sorting_layer_id = layer_id;
    sr->sorting_order = order;
    sr->mask_interaction = mask_int;
    go->add_component(sr);
    go->set_active_self(true);
    return parent ? go : sc.track(go);
}

GameObject* make_shape_go(SceneScope& sc, Color color, render::Material* mat, float z,
                          int32_t layer_id = kLayerDefault, int32_t order = 0, int32_t mask_int = 0) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->local_position = {0.0f, 0.0f, z};
    auto* ss = new render::SpriteShapeRenderer();
    ss->color = color;
    ss->set_shared_material(0, mat);
    ss->sorting_layer_id = layer_id;
    ss->sorting_order = order;
    ss->mask_interaction = mask_int;
    ss->positions = {{-5, -5, 0}, {-5, 5, 0}, {5, 5, 0}, {5, -5, 0}};
    ss->uv0 = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
    ss->indices = {0, 1, 2, 0, 2, 3};
    ss->segments.push_back({0, 6, 4, 0});
    go->add_component(ss);
    go->set_active_self(true);
    return sc.track(go);
}

void set_solid_line_style(render::LineRenderer* lr, Color color, float width) {
    NativeKeyframe k{};
    k.time = 0.0f;
    k.value = 1.0f;
    k.in_weight = k.out_weight = 1.0f / 3.0f;
    lr->width_curve.set_keys({k});
    lr->width_multiplier = width;
    lr->color_gradient.color_count = 2;
    lr->color_gradient.alpha_count = 2;
    lr->color_gradient.colors[0] = color;
    lr->color_gradient.colors[1] = color;
    lr->color_gradient.color_times[0] = 0.0f;
    lr->color_gradient.color_times[1] = 1.0f;
    lr->color_gradient.alphas[0] = color.a;
    lr->color_gradient.alphas[1] = color.a;
    lr->color_gradient.alpha_times[0] = 0.0f;
    lr->color_gradient.alpha_times[1] = 1.0f;
}

GameObject* make_line_go(SceneScope& sc, Color color, render::Material* mat, float z,
                         int32_t layer_id = kLayerDefault, int32_t order = 0, int32_t mask_int = 0) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    auto* lr = new render::LineRenderer();
    lr->use_world_space = true;
    lr->positions = {{-5.0f, 0.0f, z}, {5.0f, 0.0f, z}};
    set_solid_line_style(lr, color, 8.0f);
    lr->set_shared_material(0, mat);
    lr->sorting_layer_id = layer_id;
    lr->sorting_order = order;
    lr->mask_interaction = mask_int;
    go->add_component(lr);
    go->set_active_self(true);
    return sc.track(go);
}

GameObject* make_trail_go(SceneScope& sc, Color color, render::Material* mat, float z,
                          int32_t layer_id = kLayerDefault, int32_t order = 0, int32_t mask_int = 0) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->local_position = {5.0f, 0.0f, z};
    auto* tr = new render::TrailRenderer();
    tr->time = 10.0f;
    tr->emitting = true;
    tr->points = {{{-5.0f, 0.0f, z}, float(player::state.time)}};
    NativeKeyframe k{};
    k.time = 0.0f;
    k.value = 1.0f;
    k.in_weight = k.out_weight = 1.0f / 3.0f;
    tr->width_curve.set_keys({k});
    tr->width_multiplier = 8.0f;
    tr->color_gradient.color_count = 2;
    tr->color_gradient.alpha_count = 2;
    tr->color_gradient.colors[0] = color;
    tr->color_gradient.colors[1] = color;
    tr->color_gradient.color_times[0] = 0.0f;
    tr->color_gradient.color_times[1] = 1.0f;
    tr->color_gradient.alphas[0] = color.a;
    tr->color_gradient.alphas[1] = color.a;
    tr->color_gradient.alpha_times[0] = 0.0f;
    tr->color_gradient.alpha_times[1] = 1.0f;
    tr->set_shared_material(0, mat);
    tr->sorting_layer_id = layer_id;
    tr->sorting_order = order;
    tr->mask_interaction = mask_int;
    go->add_component(tr);
    go->set_active_self(true);
    return sc.track(go);
}

GameObject* make_tilemap_go(SceneScope& sc, render::Sprite* sp, Color color, render::Material* mat, float z,
                            int32_t mode, int32_t layer_id = kLayerDefault, int32_t order = 0, int32_t mask_int = 0) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->local_position = {0.0f, 0.0f, z};
    auto* tm = new render::Tilemap();
    tm->tile_anchor = {0.0f, 0.0f, 0.0f};
    tm->matrices.push_back(render::Matrix4::identity());
    tm->colors.push_back(color);
    tm->sprites.push_back(sp);
    auto& cell = tm->cell({0, 0, 0});
    cell.sprite = 0;
    cell.color = 0;
    cell.matrix = 0;
    go->add_component(tm);
    auto* tr = new render::TilemapRenderer();
    tr->mode = mode;
    tr->set_shared_material(0, mat);
    tr->sorting_layer_id = layer_id;
    tr->sorting_order = order;
    tr->mask_interaction = mask_int;
    go->add_component(tr);
    go->set_active_self(true);
    return sc.track(go);
}

uint32_t pack_rgba(Color c) {
    auto b = [](float v) -> uint32_t { return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    return b(c.r) | (b(c.g) << 8) | (b(c.b) << 16) | (b(c.a) << 24);
}

GameObject* make_particle_go(SceneScope& sc, Color color, render::Material* mat, float z,
                             int32_t layer_id = kLayerDefault, int32_t order = 0, int32_t mask_int = 0,
                             float sorting_fudge = 0.0f) {
    auto* go = new GameObject();
    auto* t = new Transform();
    go->add_component(t);
    t->local_position = {0.0f, 0.0f, z};
    auto* ps = new particles::ParticleSystem();
    particles::Particle p{};
    p.position = {0.0f, 0.0f, 0.0f};
    p.start_size = {10.0f, 10.0f, 1.0f};
    p.lifetime = 5.0f;
    p.start_lifetime = 10.0f;
    p.start_color = pack_rgba(color);
    ps->particles.push_back(p);
    particles::sync_nonempty(ps);
    go->add_component(ps);

    auto* pr = new particles::ParticleSystemRenderer();
    pr->set_shared_material(0, mat);
    pr->sorting_layer_id = layer_id;
    pr->sorting_order = order;
    pr->mask_interaction = mask_int;
    pr->sorting_fudge = sorting_fudge;
    pr->max_particle_size = 10.0f;
    go->add_component(pr);
    go->set_active_self(true);
    return sc.track(go);
}

GameObject* make_left_mask_go(SceneScope& sc, render::Sprite* half_sp, render::Material* mat,
                              bool custom_range = false, int32_t back_layer = kLayerDefault, int32_t back_order = 0,
                              int32_t front_layer = kLayerDefault, int32_t front_order = 0,
                              Transform* parent = nullptr, int32_t go_layer = 0) {
    auto* go = new GameObject();
    go->layer = go_layer;
    auto* t = new Transform();
    go->add_component(t);
    if (parent) t->set_parent(parent, false);
    // 5x10 quad centred at x=-2.5 covers x in [-5, 0], y in [-5, +5] (left half of camera view).
    t->local_position = {-2.5f, 0.0f, 5.0f};
    auto* sm = new render::SpriteMask();
    sm->sprite = half_sp;
    sm->set_shared_material(0, mat);
    sm->is_custom_range_active = custom_range;
    sm->back_sorting_layer_id = back_layer;
    sm->back_sorting_order = back_order;
    sm->front_sorting_layer_id = front_layer;
    sm->front_sorting_order = front_order;
    go->add_component(sm);
    go->set_active_self(true);
    return parent ? go : sc.track(go);
}

void render_scene_into(Camera* cam) {
    render::CameraHooks hooks;
    hooks.render_object = [](Camera* c) { render::render_camera_scene_components(c); };
    render::render_frame({cam}, hooks, "scene_sort_test");
}

bool read_rt_px(render::RenderTexture* rt, int x, int y, uint8_t out[4]) {
    std::vector<uint8_t> px;
    if (!rt || !render::read_back(rt, x, y, 1, 1, px) || px.size() < 4) return false;
    std::memcpy(out, px.data(), 4);
    return true;
}

bool render_and_sample(Camera* cam, render::RenderTexture* rt, uint8_t center[4]) {
    render_scene_into(cam);
    return read_rt_px(rt, 32, 32, center);
}

bool render_and_sample_lr(Camera* cam, render::RenderTexture* rt, uint8_t left[4], uint8_t right[4]) {
    render_scene_into(cam);
    return read_rt_px(rt, 16, 32, left) && read_rt_px(rt, 48, 32, right);
}

GameObject* make_room(SceneScope& scene, bool active) {
    auto* room = scene.track(new GameObject());
    room->add_component(new Transform());
    room->set_active_self(active);
    return room;
}

render::MeshRenderer* room_mesh(GameObject* room, render::Mesh* mesh, render::Material* mat, int layer,
                                Vector3 position) {
    auto* go = new GameObject();
    go->layer = layer;
    auto* t = new Transform();
    go->add_component(t);
    t->set_parent(room->transform(), false);
    t->set_local_position(position);
    auto* filter = new render::MeshFilter();
    filter->shared_mesh = mesh;
    go->add_component(filter);
    auto* mr = new render::MeshRenderer();
    mr->set_shared_material(0, mat);
    go->add_component(mr);
    go->set_active_self(true);
    return mr;
}

// Inspect the same ordered draws and world slots in both RADICAL_CULL_CACHE modes, without a device.
void test_room_cameras() {
    using namespace render::detail;
    auto set_layer = reinterpret_cast<void (*)(intptr_t, int32_t)>(
        icalls::registered_for_test("UnityEngine.GameObject::set_layer_Injected(System.IntPtr,System.Int32)"));
    auto copy_from = reinterpret_cast<void (*)(Il2CppObject*, Il2CppObject*)>(
        icalls::registered_for_test("UnityEngine.Camera::CopyFrom(UnityEngine.Camera)"));
    expect(set_layer && copy_from, "room camera bindings registered");
    if (!set_layer || !copy_from) return;

    render::Mesh mesh;
    mesh.extents = {0.25f, 0.25f, 0.25f};
    render::Material mat;
    SceneScope scene;
    auto* room = make_room(scene, true);
    auto* other = make_room(scene, false);
    auto* front = room_mesh(room, &mesh, &mat, 3, {0, 0, 0});
    auto* back = room_mesh(room, &mesh, &mat, 31, {0, 0, 2});
    auto* next = room_mesh(other, &mesh, &mat, 3, {0, 0, 1});
    auto* a = make_camera(nullptr);
    auto* b = make_camera(nullptr);
    scene.track(a->game_object);
    scene.track(b->game_object);
    a->aspect = b->aspect = 1;
    b->culling_mask = 1u << 31;
    int64_t frame = 40;
    auto matches = [&](Camera* cam, std::initializer_list<render::Renderer*> expected) {
        bool ok = false;
        const std::function<bool()> inspect = [&] {
            if (g_cull_visible_cam != cam || g_cull_visible_list->size() != expected.size()) return false;
            size_t i = 0;
            for (auto* mr : expected) {
                const auto& d = (*g_cull_visible_list)[i++];
                const bool is_sp = mr->class_id == ClassID::SpriteRenderer;
                if (d.obj != mr || d.kind != (is_sp ? Drawable::SpriteR : Drawable::MeshR) ||
                    (!is_sp && d.sub != uint32_t(mat.queue())) ||
                    d.transparent != (mat.queue() > 2500) || d.world_idx >= g_cull_visible_tcache->hot.size() ||
                    g_cull_visible_tcache->hot[d.world_idx].key != mr->game_object->transform())
                    return false;
                const auto& w = g_cull_visible_tcache->world_at(d.world_idx);
                const auto pos = mr->game_object->transform()->position();
                if (w.m[12] != pos.x || w.m[13] != pos.y || w.m[14] != pos.z) return false;
            }
            ok = true;
            return false;
        };
        render::render_camera_scene_components(cam, frame, &inspect);
        return ok;
    };
    expect(matches(a, {front, back}) && matches(b, {back}), "room masks include layer 31 and skip inactive children");
    ++frame;
    expect(matches(a, {front, back}) && matches(b, {back}), "warm cameras retain separate ordered draws and slots");
    {
        TransformWorldCache foreign(true);
        foreign.begin_pass(true, frame);
        foreign.resolve_idx(back->game_object->transform());
        expect(matches(b, {back}), "a foreign inline slot cannot replace the validated camera slot");
    }

    // Exercise AddComponent without a managed runtime. Keep the retired Transform alive until SceneScope clears.
    static int component_class, rect_class;
    const auto saved_classes = managed::classes;
    const auto saved_parent = il2cpp::il2cpp_class_get_parent;
    managed::classes.component = reinterpret_cast<Il2CppClass*>(&component_class);
    managed::classes.rect_transform = reinterpret_cast<Il2CppClass*>(&rect_class);
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) {
        return k == managed::classes.rect_transform ? managed::classes.component : nullptr;
    };
    auto* old = front->game_object->transform();
    const auto epoch = graveyard_flush_epoch();
    auto* rt = fast_object_cast<RectTransform>(
        player::add_component(front->game_object, managed::classes.rect_transform));
    il2cpp::il2cpp_class_get_parent = saved_parent;
    managed::classes = saved_classes;
    expect(rt && rt == front->game_object->transform() && graveyard_flush_epoch() == epoch && old->is_destroyed(),
           "RectTransform replaces the primary Transform before the graveyard flush");
    if (rt) {
        rt->set_local_position({2, 0, 0});
        expect(matches(a, {front, back}), "same-frame draw uses the replacement RectTransform slot and world matrix");
        rt->set_local_position({50, 0, 0});
        expect(matches(a, {back}), "same-frame culling follows the replacement RectTransform offscreen");
        rt->set_local_position({0, 0, 0});
    }

    front->set_custom_bounds({50, 0, 0}, mesh.extents);
    expect(matches(a, {back}), "custom bounds override a validated ordinary mesh");
    front->reset_custom_bounds();
    expect(matches(a, {front, back}), "reset restores the mesh bounds without a transform change");
    render::set_renderer_enabled(back, false);
    expect(matches(b, {}) && matches(a, {front}), "disabled renderer leaves both cameras");
    render::set_renderer_enabled(back, true);
    set_layer(reinterpret_cast<intptr_t>(front->game_object), 31);
    expect(matches(b, {front, back}), "enabled and relayered meshes join a warm camera");
    mat.render_queue = 3000;
    expect(matches(a, {back, front}), "same-frame material change reverses transparent distance order");
    mat.render_queue = 2000;
    b->game_object->transform()->set_local_position({50, 0, -10});
    expect(matches(a, {front, back}) && matches(b, {}), "different frusta test shared bounds independently");
    a->culling_mask = 1u << 3;
    intptr_t dst = reinterpret_cast<intptr_t>(b), src = reinterpret_cast<intptr_t>(a);
    copy_from(reinterpret_cast<Il2CppObject*>(&dst), reinterpret_cast<Il2CppObject*>(&src));
    expect(b->culling_mask == a->culling_mask && matches(b, {}), "CopyFrom replaces the warm camera mask");
    room->set_active_self(false);
    other->set_active_self(true);
    expect(matches(b, {next}) && matches(a, {next}), "CopyFrom pose and parent activity expose the new room");

    // Mutate at the OnPreRender boundary and nest a camera before returning to the outer pass.
    bool isolated = false;
    const std::function<bool()> mutate = [&] {
        const auto* outer = g_cull_visible_list;
        if (outer->size() != 1 || outer->front().obj != next) return false;
        next->game_object->transform()->set_local_position({2, 0, 1});
        std::vector<ShadowMesh> shadows;
        collect_shadow_meshes(a, ~0u, ~0u, shadows);
        expect(shadows.size() == 1 && shadows.front().renderer == next && shadows.front().world.m[12] == 2 &&
                   g_cull_visible_tcache->world_at(outer->front().world_idx).m[12] == 0,
               "OnPreRender shadow query sees motion without replacing the color world matrix");
        other->set_active_self(false);
        room->set_active_self(true);
        set_layer(reinterpret_cast<intptr_t>(front->game_object), 3);
        set_layer(reinterpret_cast<intptr_t>(back->game_object), 3);
        front->game_object->transform()->set_local_position({50, 0, 0});
        isolated = matches(b, {back}) && g_cull_visible_list == outer && g_cull_visible_cam == a &&
                   outer->size() == 1 && outer->front().obj == next && !clean_visible_tcache(a);
        return false;
    };
    render::render_camera_scene_components(a, frame, &mutate);
    expect(isolated && matches(b, {back}), "OnPreRender move, room and layer changes isolate nested and later cameras");
    room->transform()->set_local_position({-50, 0, 0});
    expect(matches(a, {front}) && matches(b, {front}), "parent movement refreshes previously rejected mesh bounds");

    // Cross-camera SpriteRenderer validated_pass_stamp fast frustum reject & invalidation.
    {
        render::Sprite sp;
        sp.bounds_center = {0, 0, 0};
        sp.bounds_extents = {0.5f, 0.5f, 0.1f};
        auto* sgo = new GameObject(); sgo->name = "ValidatedSprite";
        sgo->layer = 4;
        auto* str = new Transform();
        str->set_local_position({0, 0, 0});
        sgo->add_component(str);
        auto* sr = new render::SpriteRenderer();
        sr->sprite = &sp;
        sr->set_shared_materials({&mat});
        sgo->add_component(sr);
        sgo->set_active_self(true);
        a->culling_mask = 1u << 4;
        b->culling_mask = 1u << 4;
        a->game_object->transform()->set_local_position({0, 0, -10});
        b->game_object->transform()->set_local_position({50, 0, -10});
        ++frame;
        expect(matches(a, {sr}) && sr->cull_cache.validated_pass_stamp != 0,
               "sprite stamps validated_pass_stamp on first camera cull");
        expect(matches(b, {}), "second camera rejects offscreen sprite from validated_pass_stamp");
        str->set_local_position({50, 0, 0});
        expect(matches(a, {}) && matches(b, {sr}),
               "sprite transform move invalidates validated_pass_stamp for subsequent cameras");
        sr->set_custom_bounds({-50, 0, 0}, {0.5f, 0.5f, 0.1f});
        expect(matches(a, {sr}) && matches(b, {}),
               "custom bounds override validated sprite bounds");
        sr->reset_custom_bounds();
        expect(matches(b, {sr}), "reset restores sprite bounds without transform change");
        retire_object(sgo);
        flush_graveyard();
    }
}

// Run with --bench-rooms. Stop at the after-cull callback so timing excludes draw submission and GPU work.
int bench_rooms() {
    render::Mesh mesh;
    mesh.extents = {0.2f, 0.2f, 0.2f};
    render::Shader shader;
    render::Material materials[8];
    for (auto& mat : materials) mat.shader = &shader;
    materials[7].render_queue = 3000;
    SceneScope scene;
    for (int room = 0; room < 11; ++room) {
        auto* parent = make_room(scene, room == 0);
        for (int i = 0; i < 300; ++i) {
            const Vector3 pos{float(i % 30) - 14.5f, float(i / 30) - 4.5f, float(i % 3)};
            room_mesh(parent, &mesh, &materials[(i / 8) % 8], i % 8, pos);
        }
    }
    Camera* cameras[] = {make_camera(nullptr, false), make_camera(nullptr), make_camera(nullptr)};
    for (auto* cam : cameras) {
        scene.track(cam->game_object);
        cam->aspect = 1.0f;
    }
    cameras[1]->culling_mask = 0x0f;
    cameras[2]->culling_mask = 0x33;
    cameras[2]->game_object->transform()->set_local_position({3, 0, -10});
    render::detail::set_tbdr_opaque_sort_for_test(1);
    int64_t stamp = 0;
    size_t visible = 0;
    const std::function<bool()> stop = [&] {
        visible += render::detail::g_cull_visible_list->size();
        return false;
    };
    auto frame = [&] {
        ++stamp;
        visible = 0;
        for (auto* cam : cameras) render::render_camera_scene_components(cam, stamp, &stop);
    };
    for (int i = 0; i < 100; ++i) frame();
    std::vector<double> samples(3001);
    for (double& us : samples) {
        const auto start = std::chrono::steady_clock::now();
        frame();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        us = std::chrono::duration<double, std::micro>(elapsed).count();
    }
    std::sort(samples.begin(), samples.end());
    std::printf("rooms: 3000 inactive, 300 active, 8 layers, 3 cameras, %zu visible, median %.3f us/frame\n",
                visible, samples[samples.size() / 2]);
    return visible == 232 ? 0 : 1;
}

}  // namespace

RADICAL_TEST_MAIN(int argc, char** argv) {
    radical::test::set_env("RADICAL_WINDOW", "hidden");

    if (argc == 2 && std::strcmp(argv[1], "--bench-rooms") == 0) return bench_rooms();

    test_room_cameras();
    if (g_failures) return 1;
    if (argc == 2 && std::strcmp(argv[1], "--test-rooms") == 0) return 0;

    gfx::Device* dev = render::device();
    if (!dev) {
        std::printf("SKIP no device\n");
        return 0;
    }

    CompiledVertexColor prog;
    if (!compile_vertex_color_programs(dev, prog)) {
        std::printf("SKIP d3dcompiler unavailable\n");
        return 0;
    }

    // Configure TagManager sorting layers in explicit draw order: Background(0) < Default(1) < Mid(2) < Foreground(3).
    auto& cfg = const_cast<assets::Settings&>(assets::settings());
    cfg.sorting_layers = {
        {"Background", uint32_t(kLayerBg), 0},
        {"Default", uint32_t(kLayerDefault), 1},
        {"Mid", uint32_t(kLayerMid), 2},
        {"Foreground", uint32_t(kLayerFg), 3},
    };
    cfg.tier_use_hdr = false;

    render::Material* mat_opaque = make_material(prog, "Test/Opaque2000", 2000, 8.0f, 0.0f);
    render::Material* mat_opaque_2450 = make_material(prog, "Test/Opaque2450", 2450, 8.0f, 0.0f);
    render::Material* mat_opaque_2500 = make_material(prog, "Test/Opaque2500", 2500, 8.0f, 0.0f);
    render::Material* mat_opaque_z = make_material(prog, "Test/OpaqueZ", 2000, 4.0f, 1.0f);
    render::Material* mat_trans_2501 = make_material(prog, "Test/Trans2501", 2501, 8.0f, 0.0f);
    render::Material* mat_trans = make_material(prog, "Test/Trans3000", 3000, 8.0f, 0.0f);
    render::Material* mat_trans_3100 = make_material(prog, "Test/Trans3100", 3100, 8.0f, 0.0f);
    render::Material* mat_overlay = make_material(prog, "Test/Overlay4000", 4000, 8.0f, 0.0f);
    render::Material* mat_trans_ztest = make_material(prog, "Test/TransZTest", 3000, 4.0f, 0.0f);
    render::Material* mat_mask = make_material(prog, "Test/Mask", 3000, 8.0f, 0.0f);

    render::Sprite* full_sp = make_quad_sprite(10.0f, 10.0f);
    render::Sprite* half_sp = make_quad_sprite(5.0f, 10.0f);

    auto* rt = new render::RenderTexture();
    rt->width = 64;
    rt->height = 64;
    rt->color_format = render::fmt::R8G8B8A8_UNorm;
    rt->depth_format = render::fmt::D24_UNorm_S8_UInt;
    expect(rt->create(), "created 64x64 RGBA8+D24S8 RenderTexture");

    Camera* cam = make_camera(rt, true);
    uint8_t px[4] = {}, left[4] = {}, right[4] = {};

    // An index-only skin has unit weight. Bounds live at the root, off the renderer's own
    // transform. The color and triangle list still come from the shared mesh.
    {
        render::Mesh mesh;
        const Vector3 positions[] = {{-1, -1, 0}, {-1, 1, 0}, {1, 1, 0}, {1, -1, 0}};
        const Color colors[] = {kGreen, kGreen, kGreen, kGreen};
        const uint32_t bones[4]{};
        const uint32_t triangles[] = {0, 1, 2, 0, 2, 3};
        mesh.set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(positions), 4);
        mesh.set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(colors), 4);
        mesh.set_channel(13, gfx::AttribFormat::UInt32, 1, reinterpret_cast<const uint8_t*>(bones), 4);
        mesh.set_indices(0, 0, triangles, 6, true, 0);
        auto bind = render::Matrix4::identity();
        bind.at(0, 3) = -3.5f;
        mesh.set_bind_poses({bind});
        mesh.upload_mesh_data(true);
        expect(!mesh.readable && mesh.has_cpu_data(), "skinned mesh: upload keeps deformation data private");
        SceneScope sc;
        auto* rig = sc.track(new GameObject());
        auto* root = new Transform();
        rig->add_component(root);
        auto* joint = new Transform();
        (new GameObject())->add_component(joint);
        joint->set_parent(root, false);
        joint->set_local_position({1, 0, 0});
        auto* go = sc.track(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({100, 0, 0});
        auto* skin = new render::SkinnedMeshRenderer();
        skin->mesh_id = mesh.instance_id;
        skin->root_bone_id = root->instance_id;
        skin->bone_ids = {joint->instance_id};
        skin->set_shared_material(0, mat_opaque);
        skin->set_custom_bounds({}, {4, 1, 1});
        go->add_component(skin);
        go->set_active_self(true);
        expect(render_and_sample_lr(cam, rt, left, right) && is_green(left) && is_bg(right),
               "skinned mesh: root bounds, implicit unit weight, bind translation and source color");
        joint->set_local_position({6, 0, 0});
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_green(right),
               "skinned mesh: moving the joint moves the rendered quad");
        root->set_local_position({-5, 0, 0});
        expect(render_and_sample_lr(cam, rt, left, right) && is_green(left) && is_bg(right),
               "skinned mesh: parent motion is applied once");
        go->set_active_self(false);
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
               "skinned mesh: deactivation removes the draw");
        go->set_active_self(true);
        expect(render_and_sample_lr(cam, rt, left, right) && is_green(left) && is_bg(right),
               "skinned mesh: reactivation restores the draw");
        // The fixed bounds and joint start outside the camera. Moving only the joint brings
        // the quad back into view, so the dynamic bounds must be evaluated before culling.
        root->set_local_position({100, 0, 0});
        skin->update_when_offscreen = true;
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
               "skinned mesh: dynamic bounds can leave the camera");
        joint->set_local_position({-94, 0, 0});
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_green(right),
               "skinned mesh: offscreen joint motion restores the draw with the root outside");
        skin->update_when_offscreen = false;
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
               "skinned mesh: disabling offscreen updates restores fixed culling");
    }

    // =========================================================================
    // 1. Opaque (queue <= 2500) vs Transparent (queue > 2500)
    // =========================================================================
    {
        // 1a. Opaque draws before transparent even with higher sortingLayer, higher sortingOrder, and closer z.
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_opaque, 1.0f, kLayerFg, 100);
        make_sprite_go(sc, full_sp, kGreen, mat_trans, 9.0f, kLayerBg, -100);
        expect(render_and_sample(cam, rt, px) && is_green(px),
               "opaque (q=2000, Foreground, order=100, near) draws before transparent (q=3000, Background, order=-100, far)");
    }
    {
        // 1b. Exact queue 2500 (GeometryLast, opaque) vs 2501 (transparent) cutoff.
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_opaque_2500, 1.0f, kLayerFg, 50);
        make_sprite_go(sc, full_sp, kBlue, mat_trans_2501, 9.0f, kLayerBg, -50);
        expect(render_and_sample(cam, rt, px) && is_blue(px),
               "queue 2500 (opaque cutoff) draws before queue 2501 (first transparent queue)");
    }
    {
        // 1c. Within opaque: lower queue draws first (2000 before 2450), regardless of distance.
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_opaque, 8.0f, kLayerFg, 50);
        make_sprite_go(sc, full_sp, kGreen, mat_opaque_2450, 2.0f, kLayerBg, -50);
        expect(render_and_sample(cam, rt, px) && is_green(px),
               "within opaque: queue 2000 draws before queue 2450 regardless of distance");
    }
    {
        // 1d. Within opaque at the same queue: front-to-back (nearer draws first; farther draws second and overwrites
        //     under ztest=Always), and opaque ignores sortingLayer/sortingOrder.
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_opaque, 2.0f, kLayerFg, 100);   // nearer -> drawn FIRST
        make_sprite_go(sc, full_sp, kBlue, mat_opaque, 8.0f, kLayerBg, -100); // farther -> drawn SECOND
        expect(render_and_sample(cam, rt, px) && is_blue(px),
               "within opaque at same queue: nearer draws before farther (front-to-back), ignoring sortingLayer/order");
    }
    {
        // 1e. Real depth-buffer occlusion: opaque (zwrite=on) at z=2 occludes transparent at z=5 (ztest=LEqual),
        //     while a closer transparent at z=1 draws in front of the opaque.
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_opaque_z, 2.0f, kLayerBg, 0);
            make_sprite_go(sc, full_sp, kGreen, mat_trans_ztest, 5.0f, kLayerFg, 10);
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "real depth test: closer opaque at z=2 writes depth and occludes further transparent at z=5");
        }
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_opaque_z, 5.0f, kLayerBg, 0);
            make_sprite_go(sc, full_sp, kBlue, mat_trans_ztest, 1.0f, kLayerFg, 10);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "real depth test: closer transparent at z=1 passes depth test in front of opaque at z=5");
        }
    }

    // =========================================================================
    // 2. Sorting layer order, sortingOrder, RenderQueue, and distance (transparent)
    // =========================================================================
    {
        // 2a. Sorting layer order wins over sortingOrder, RenderQueue, and distance.
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_trans_3100, 1.0f, kLayerBg, 100);
        make_sprite_go(sc, full_sp, kGreen, mat_trans, 9.0f, kLayerFg, -100);
        expect(render_and_sample(cam, rt, px) && is_green(px),
               "transparent: higher sortingLayer (Foreground) draws after Background despite lower order/queue and farther z");
    }
    {
        // Verify intermediate Default (order 1) sits between Background (0) and Mid (2).
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 1.0f, kLayerBg, 50);
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 9.0f, kLayerDefault, -50);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "transparent: Default sortingLayer (order 1) draws after Background (order 0)");
        }
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 1.0f, kLayerDefault, 50);
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 9.0f, kLayerMid, -50);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "transparent: Mid sortingLayer (order 2) draws after Default (order 1)");
        }
    }
    {
        // 2b. sortingOrder within same sorting layer wins over queue and distance (including negative orders).
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans_3100, 1.0f, kLayerDefault, -5);
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 9.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "transparent: sortingOrder 0 draws after -5 despite lower queue and farther z");
        }
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kGreen, mat_trans_3100, 1.0f, kLayerDefault, 4);
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 9.0f, kLayerDefault, 5);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "transparent: sortingOrder 5 draws after 4 despite lower queue and farther z");
        }
    }
    {
        // 2c. RenderQueue within same sortingLayer & sortingOrder wins over distance.
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 1.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kGreen, mat_trans_3100, 9.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "transparent: queue 3100 draws after queue 3000 at same layer/order despite farther z");
        }
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kGreen, mat_trans_3100, 1.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kBlue, mat_overlay, 9.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "transparent: Overlay queue (4000) draws after queue 3100 at same layer/order");
        }
    }
    {
        // 2d. Back-to-front distance sorting among transparents (orthographic AND perspective).
        {
            SceneScope sc;
            // Create closer FIRST so creation tie-breaker would pick farther if distance didn't sort back-to-front!
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 2.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 8.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "transparent ortho: nearer (z=2) draws after farther (z=8) (back-to-front)");
        }
        {
            cam->orthographic = false;
            SceneScope sc;
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 2.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 8.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "transparent perspective: nearer (z=2) draws after farther (z=8) (back-to-front)");
            cam->orthographic = true;
        }
    }

    // =========================================================================
    // 3. ParticleSystemRenderer.sortingFudge
    // =========================================================================
    {
        // 3a. Two ParticleSystemRenderers at identical z: lower/negative sortingFudge draws IN FRONT (later).
        {
            SceneScope sc;
            // Create lower-fudge FIRST so creation order alone would draw it behind.
            make_particle_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 0, 0, -1.0f);
            make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, +1.0f);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "sortingFudge: lower (-1) draws in front of higher (+1) among particles at same z");
        }
        {
            SceneScope sc;
            make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, +1.0f);
            make_particle_go(sc, kBlue, mat_trans, 5.0f, kLayerDefault, 0, 0, -1.0f);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "sortingFudge: reversed creation order still puts lower (-1) in front of (+1)");
        }
        // 3b. ParticleSystemRenderer vs SpriteRenderer at identical z=5.
        {
            SceneScope sc;
            make_particle_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 0, 0, -2.0f);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "sortingFudge: negative (-2) pulls particle in front of sprite at same z");
        }
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0);
            make_particle_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 0, 0, +2.0f);
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "sortingFudge: positive (+2) pushes particle behind sprite at same z");
        }
        // 3c. sortingFudge magnitude overcomes actual z distance: z=8 with fudge=-5 (eff dist=3) beats sprite at z=5.
        {
            SceneScope sc;
            make_particle_go(sc, kBlue, mat_trans, 8.0f, kLayerDefault, 0, 0, -5.0f);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "sortingFudge: particle at z=8 with fudge=-5 draws in front of sprite at z=5");
        }
        // 3d. sortingOrder takes precedence over sortingFudge.
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 1);
            make_particle_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 0, 0, -100.0f);
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "sortingOrder (1 vs 0) takes precedence over sortingFudge (-100)");
        }
    }

    // =========================================================================
    // 4. Creation tie-breaker
    // =========================================================================
    {
        // 4a. Transparent same-type tie-breaker: later-created draws on top.
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "creation tie-breaker (transparent): second sprite (green) draws over first (red)");
        }
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "creation tie-breaker (transparent): reversed creation order puts red over green");
        }
        // 4b. Opaque tie-breaker: same queue and z -> later-created draws second (on top under ztest=Always).
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_opaque, 5.0f, kLayerDefault, 0);
            make_sprite_go(sc, full_sp, kBlue, mat_opaque, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "creation tie-breaker (opaque): later-created opaque draws after earlier at same queue and z");
        }
        // 4c. Cross-type tie-breaker: Sprite(A) -> Line(B) -> Sprite(C) at identical layer/order/queue/z.
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0);
            make_line_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "creation tie-breaker (cross-type): LineRenderer created after SpriteRenderer draws on top");
            GameObject* c_go = make_sprite_go(sc, full_sp, kBlue, mat_trans, 5.0f, kLayerDefault, 0);
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "creation tie-breaker (cross-type): SpriteRenderer created after LineRenderer draws on top");
            sc.destroy_now(c_go);
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "creation tie-breaker (cross-type): destroying third reveals LineRenderer on top of first sprite");
        }
    }

    // =========================================================================
    // 5. SpriteMask mask_interaction across all 6 renderer types
    // =========================================================================
    auto verify_mask_modes = [&](const char* label, auto&& spawn_fn) {
        // mask_interaction = 0 (None): visible both inside (left) and outside (right) mask.
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask);
            spawn_fn(sc, 0);
            const bool ok = render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right);
            char msg[160];
            std::snprintf(msg, sizeof(msg), "%s mask_interaction=None: visible inside and outside mask", label);
            expect(ok, msg);
        }
        // mask_interaction = 1 (VisibleInsideMask): visible on left (inside mask), clipped on right (outside).
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask);
            spawn_fn(sc, 1);
            const bool ok = render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right);
            char msg[160];
            std::snprintf(msg, sizeof(msg), "%s mask_interaction=VisibleInsideMask: visible inside, clipped outside",
                          label);
            expect(ok, msg);
        }
        // mask_interaction = 2 (VisibleOutsideMask): clipped on left (inside mask), visible on right (outside).
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask);
            spawn_fn(sc, 2);
            const bool ok = render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_red(right);
            char msg[160];
            std::snprintf(msg, sizeof(msg), "%s mask_interaction=VisibleOutsideMask: clipped inside, visible outside",
                          label);
            expect(ok, msg);
        }
    };

    verify_mask_modes("SpriteRenderer", [&](SceneScope& sc, int32_t mi) {
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, mi);
    });
    verify_mask_modes("SpriteShapeRenderer", [&](SceneScope& sc, int32_t mi) {
        make_shape_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, mi);
    });
    verify_mask_modes("LineRenderer", [&](SceneScope& sc, int32_t mi) {
        make_line_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, mi);
    });
    verify_mask_modes("TrailRenderer", [&](SceneScope& sc, int32_t mi) {
        make_trail_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, mi);
    });
    verify_mask_modes("TilemapRenderer(Chunk)", [&](SceneScope& sc, int32_t mi) {
        make_tilemap_go(sc, full_sp, kRed, mat_trans, 5.0f, 0, kLayerDefault, 0, mi);
    });
    verify_mask_modes("TilemapRenderer(Individual)", [&](SceneScope& sc, int32_t mi) {
        make_tilemap_go(sc, full_sp, kRed, mat_trans, 5.0f, 1, kLayerDefault, 0, mi);
    });
    verify_mask_modes("ParticleSystemRenderer", [&](SceneScope& sc, int32_t mi) {
        make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, mi);
    });

    // 5b. No active SpriteMask in scene: VisibleInsideMask hidden everywhere, VisibleOutsideMask visible everywhere.
    {
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
               "no SpriteMask: SpriteRenderer VisibleInsideMask is hidden everywhere");
    }
    {
        SceneScope sc;
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 2);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right),
               "no SpriteMask: SpriteRenderer VisibleOutsideMask is visible everywhere");
    }
    {
        SceneScope sc;
        make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
               "no SpriteMask: ParticleSystemRenderer VisibleInsideMask is hidden everywhere");
    }
    {
        SceneScope sc;
        make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 0, 2);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right),
               "no SpriteMask: ParticleSystemRenderer VisibleOutsideMask is visible everywhere");
    }

    // 5c. Custom sorting range: back=(Default, 0) EXCLUSIVE, front=(Default, 10) INCLUSIVE.
    {
        // Strictly inside (order = 5): masked.
        SceneScope sc;
        make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 10);
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 5, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
               "custom range (0, 10]: order 5 VisibleInsideMask masked to left half");
    }
    {
        // At front bound (order = 10, inclusive): masked.
        SceneScope sc;
        make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 10);
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 10, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
               "custom range (0, 10]: order 10 (front, inclusive) VisibleInsideMask masked to left half");
    }
    {
        // At back bound (order = 0, exclusive on separate GameObject): NOT masked.
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 10);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
                   "custom range (0, 10]: order 0 (back, exclusive) VisibleInsideMask hidden everywhere");
        }
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 10);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 2);
            expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right),
                   "custom range (0, 10]: order 0 (back, exclusive) VisibleOutsideMask visible everywhere");
        }
    }
    {
        // Above front bound (order = 11): NOT masked.
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 10);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 11, 1);
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
                   "custom range (0, 10]: order 11 (above front) VisibleInsideMask hidden everywhere");
        }
        {
            SceneScope sc;
            make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 10);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 11, 2);
            expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right),
                   "custom range (0, 10]: order 11 (above front) VisibleOutsideMask visible everywhere");
        }
    }
    {
        // Cross-layer custom range: (Background, 10) .. (Mid, -5] includes (Default, 0).
        SceneScope sc;
        make_left_mask_go(sc, half_sp, mat_mask, true, kLayerBg, 10, kLayerMid, -5);
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
               "cross-layer custom range (Bg:10, Mid:-5]: Default:0 sprite is masked");
    }

    // 5d. SortingGroup isolation: mask inside GroupA masks GroupA children, not ungrouped or GroupB renderers.
    {
        auto make_group = [&](SceneScope& sc) {
            auto* go = new GameObject();
            go->add_component(new Transform());
            go->add_component(new render::SortingGroup());
            go->set_active_self(true);
            return sc.track(go);
        };
        {
            SceneScope sc;
            GameObject* grp_a = make_group(sc);
            make_left_mask_go(sc, half_sp, mat_mask, false, 0, 0, 0, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1, grp_a->transform());
            expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
                   "SortingGroup: SpriteMask inside GroupA masks VisibleInsideMask sprite in GroupA");
        }
        {
            SceneScope sc;
            GameObject* grp_a = make_group(sc);
            make_left_mask_go(sc, half_sp, mat_mask, false, 0, 0, 0, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);  // ungrouped
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
                   "SortingGroup: SpriteMask inside GroupA does not mask ungrouped VisibleInsideMask sprite");
        }
        {
            SceneScope sc;
            GameObject* grp_a = make_group(sc);
            GameObject* grp_b = make_group(sc);
            make_left_mask_go(sc, half_sp, mat_mask, false, 0, 0, 0, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 2, grp_b->transform());
            expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right),
                   "SortingGroup: SpriteMask inside GroupA does not mask GroupB VisibleOutsideMask sprite");
        }
    }

    // 5e. Camera culling_mask isolation: a SpriteMask on a culled layer does not mask renderers on this camera.
    {
        SceneScope sc;
        cam->culling_mask = 1u << 0;  // only layer 0
        make_left_mask_go(sc, half_sp, mat_mask, false, 0, 0, 0, 0, nullptr, /*go_layer=*/4);
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
               "camera culling_mask: SpriteMask on culled layer 4 does not mask layer-0 VisibleInsideMask sprite");
        cam->culling_mask = 0xffffffffu;
    }

    // 5f. Two distinct custom-range SpriteMasks on the same camera use separate stencil bits:
    //     Mask1 (left half) covers (0, 5]; Mask2 (right half) covers (5, 10].
    {
        SceneScope sc;
        make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 0, kLayerDefault, 5);
        GameObject* right_mask = make_left_mask_go(sc, half_sp, mat_mask, true, kLayerDefault, 5, kLayerDefault, 10);
        right_mask->transform()->local_position = {2.5f, 0.0f, 5.0f};  // covers right half x in [0, 5]
        make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 3, 1);    // in Mask1 only -> left = RED
        make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 8, 1);  // in Mask2 only -> right = GREEN
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_green(right),
               "two custom-range SpriteMasks use separate stencil bits (order 3 -> left red, order 8 -> right green)");
    }

    // 5g. Opaque renderer with VisibleInsideMask still honours SpriteMask (masks write stencil before opaque draws).
    {
        SceneScope sc;
        make_left_mask_go(sc, half_sp, mat_mask);
        make_sprite_go(sc, full_sp, kRed, mat_opaque, 5.0f, kLayerDefault, 0, 1);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
               "opaque SpriteRenderer with VisibleInsideMask is masked to left half");
    }

    // 5h. Cross-type sortingOrder across TilemapRenderer, SpriteShapeRenderer, LineRenderer, TrailRenderer, ParticleSystemRenderer.
    {
        SceneScope sc;
        make_tilemap_go(sc, full_sp, kRed, mat_trans, 5.0f, 0, kLayerDefault, 1);
        make_shape_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 2);
        make_line_go(sc, kBlue, mat_trans, 5.0f, kLayerDefault, 3);
        expect(render_and_sample(cam, rt, px) && is_blue(px),
               "cross-type sortingOrder: LineRenderer (order 3) draws over SpriteShape (2) and Tilemap (1)");
        make_trail_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 4);
        expect(render_and_sample(cam, rt, px) && is_red(px),
               "cross-type sortingOrder: TrailRenderer (order 4) draws over LineRenderer (3)");
        make_particle_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 5);
        expect(render_and_sample(cam, rt, px) && is_green(px),
               "cross-type sortingOrder: ParticleSystemRenderer (order 5) draws over TrailRenderer (4)");
    }

    // 5i. CanvasRenderer dynamic batching: consecutive compatible renderers on a Canvas merge into one draw while
    // preserving hierarchy draw order, child affine transforms, vertex color multiplication, and batch breaks.
    {
        auto make_canvas_quad = [](float x0, float x1, float y0, float y1, bool unorm8_color) {
            auto* m = new render::Mesh();
            const float pos[12] = {x0, y0, 0.0f, x0, y1, 0.0f, x1, y1, 0.0f, x1, y0, 0.0f};
            m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4);
            if (unorm8_color) {
                const uint8_t col[16] = {255, 255, 255, 255, 255, 255, 255, 255,
                                         255, 255, 255, 255, 255, 255, 255, 255};
                m->set_channel(3, gfx::AttribFormat::UNorm8, 4, col, 4);
            } else {
                const float col[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
                m->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(col), 4);
            }
            const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
            m->set_indices(0, 0, idx, 6, false, 0);
            return m;
        };
        auto add_cr_child = [&](Transform* parent, Vector3 local_pos, render::Mesh* m, Color tint,
                                render::Material* mat, render::Texture* tex = nullptr) {
            auto* go = new GameObject();
            auto* t = new Transform();
            go->add_component(t);
            t->set_parent(parent, false);
            t->local_position = local_pos;
            auto* cr = new render::CanvasRenderer();
            go->add_component(cr);
            cr->set_color(tint);
            cr->set_mesh(m);
            cr->ensure_data().materials.push_back(mat);
            cr->ensure_data().texture = tex;
            go->set_active_self(true);
            return cr;
        };

        render::Mesh* m_half = make_canvas_quad(-2.5f, 2.5f, -5.0f, 5.0f, true);
        render::Mesh* m_full = make_canvas_quad(-5.0f, 5.0f, -5.0f, 5.0f, false);
        auto* tex_a = render::white_texture();
        auto* tex_b = render::black_texture();

        {
            SceneScope sc;
            auto* cgo = new GameObject();
            auto* ct = new Transform();
            cgo->add_component(ct);
            ct->local_position = {0.0f, 0.0f, 5.0f};
            auto* cv = new render::Canvas();
            cv->render_mode = 2;  // WorldSpace
            cgo->add_component(cv);
            cgo->set_active_self(true);
            sc.track(cgo);

            // Child 1: left half [-5, 0] RED (UNorm8 vertex colors * cr->color()).
            add_cr_child(ct, {-2.5f, 0.0f, 0.0f}, m_half, kRed, mat_trans, tex_a);
            // Child 2: right half [0, 5] GREEN (drawn before child 3).
            add_cr_child(ct, {2.5f, 0.0f, 0.0f}, m_half, kGreen, mat_trans, tex_a);
            // Child 3: right half [0, 5] BLUE (overwrites child 2 in hierarchy order).
            add_cr_child(ct, {2.5f, 0.0f, 0.0f}, m_half, kBlue, mat_trans, tex_a);

            const uint64_t draws_before = gfx::counters().draws;
            const uint64_t batches_before = render::render_counters().batches;
            const uint64_t batched_before = render::render_counters().batched_draws;
            render::render_camera_scene(cam);
            const bool ok = read_rt_px(rt, 16, 32, left) && read_rt_px(rt, 48, 32, right);
            expect(ok && is_red(left) && is_blue(right),
                   "Canvas batching: 3 batched children preserve affine transforms, colors and draw order");
            expect(gfx::counters().draws - draws_before == 1,
                   "Canvas batching: 3 compatible CanvasRenderers merge into 1 GPU draw");
            expect(render::render_counters().batches - batches_before == 1 &&
                       render::render_counters().batched_draws - batched_before == 3,
                   "Canvas batching: render_counters tracks 1 batch of 3 draws");
        }

        {
            SceneScope sc;
            auto* cgo = new GameObject();
            auto* ct = new Transform();
            cgo->add_component(ct);
            ct->local_position = {0.0f, 0.0f, 5.0f};
            auto* cv = new render::Canvas();
            cv->render_mode = 2;  // WorldSpace
            cgo->add_component(cv);
            cgo->set_active_self(true);
            sc.track(cgo);

            // Texture change on middle child forces batch split: 3 separate draws, 0 merged batches.
            add_cr_child(ct, {-2.5f, 0.0f, 0.0f}, m_half, kRed, mat_trans, tex_a);
            add_cr_child(ct, {0.0f, 0.0f, 0.0f}, m_full, kGreen, mat_trans, tex_b);
            add_cr_child(ct, {2.5f, 0.0f, 0.0f}, m_half, kBlue, mat_trans, tex_a);

            const uint64_t draws_before = gfx::counters().draws;
            const uint64_t batches_before = render::render_counters().batches;
            render::render_camera_scene(cam);
            const bool ok = read_rt_px(rt, 16, 32, left) && read_rt_px(rt, 48, 32, right);
            expect(ok && is_green(left) && is_blue(right),
                   "Canvas batching: texture change splits batch and preserves hierarchy draw order");
            expect(gfx::counters().draws - draws_before == 3 &&
                       render::render_counters().batches - batches_before == 0,
                   "Canvas batching: alternating textures emit 3 draws and 0 merged batches");
        }

        retire_object(m_half);
        retire_object(m_full);
        flush_graveyard();
    }

    // 5j. TilemapRenderer chunk texture bucketing, cached GPU chunk buffers, and in-place animated quad updates.
    {
        auto make_unit_tile_sprite = [](render::Texture2D* tex, float w, float h) {
            auto* sp = new render::Sprite();
            sp->texture = tex;
            sp->rect = {0, 0, w, h};
            sp->pixels_per_unit = 1.0f;
            sp->pivot_norm = {0.5f, 0.5f};
            sp->build_fallback_quad();
            return sp;
        };
        render::Sprite* tile_a = make_unit_tile_sprite(render::white_texture(), 1.0f, 1.0f);
        render::Sprite* tile_b = make_unit_tile_sprite(render::black_texture(), 1.0f, 1.0f);
        render::Sprite* wide_a = make_unit_tile_sprite(render::white_texture(), 3.0f, 3.0f);
        render::Sprite* wide_b = make_unit_tile_sprite(render::black_texture(), 3.0f, 3.0f);

        // Checkerboard of 2 textures across 4x2 non-overlapping 1x1 cells collapses from 8 alternating runs to 2 draws
        // and reuses cached GPU buffers on subsequent frames without re-uploading vertex/index data.
        {
            SceneScope sc;
            auto* go = new GameObject();
            auto* t = new Transform();
            go->add_component(t);
            t->local_position = {-2.0f, 0.0f, 5.0f};
            auto* tm = new render::Tilemap();
            tm->tile_anchor = {0.0f, 0.0f, 0.0f};
            tm->matrices.push_back(render::Matrix4::identity());
            tm->colors.push_back(kRed);
            tm->colors.push_back(kBlue);
            tm->sprites.push_back(tile_a);
            tm->sprites.push_back(tile_b);
            for (int y = 0; y < 2; y++) {
                for (int x = 0; x < 4; x++) {
                    auto& cell = tm->cell({x, y, 0});
                    const bool odd = ((x + y) & 1) != 0;
                    cell.sprite = odd ? 1 : 0;
                    cell.color = odd ? 1 : 0;
                    cell.matrix = 0;
                }
            }
            go->add_component(tm);
            auto* tr = new render::TilemapRenderer();
            tr->mode = 0;
            tr->set_shared_material(0, mat_trans);
            go->add_component(tr);
            go->set_active_self(true);
            sc.track(go);

            const uint64_t draws1 = gfx::counters().draws;
            render::render_camera_scene(cam);
            expect(gfx::counters().draws - draws1 == 2,
                   "Tilemap chunk bucketing: 8 alternating-texture cells collapse to 2 GPU draws");

            const uint64_t draws2 = gfx::counters().draws;
            const uint64_t bufs2 = gfx::counters().buffers_created;
            const uint64_t writes2 = gfx::counters().buffer_writes;
            const uint64_t cbs2 = gfx::counters().cb_uploads;
            render::render_camera_scene(cam);
            expect(gfx::counters().draws - draws2 == 2 && gfx::counters().buffers_created == bufs2 &&
                       (gfx::counters().buffer_writes - writes2) == (gfx::counters().cb_uploads - cbs2),
                   "Tilemap chunk GPU cache: unchanged frame reuses GPU buffers with zero vertex/index writes");
        }

        // Overlapping sprites (3x3 on 1x1 grid) do NOT reorder across textures and preserve strict cell draw order.
        {
            SceneScope sc;
            auto* go = new GameObject();
            auto* t = new Transform();
            go->add_component(t);
            t->local_position = {-1.0f, 0.0f, 5.0f};
            auto* tm = new render::Tilemap();
            tm->tile_anchor = {0.0f, 0.0f, 0.0f};
            tm->matrices.push_back(render::Matrix4::identity());
            tm->colors.push_back(kRed);
            tm->colors.push_back(kGreen);
            tm->colors.push_back(kBlue);
            tm->sprites.push_back(wide_a);
            tm->sprites.push_back(wide_b);
            auto& c0 = tm->cell({0, 0, 0}); c0.sprite = 0; c0.color = 0; c0.matrix = 0;  // tex A, red
            auto& c1 = tm->cell({1, 0, 0}); c1.sprite = 1; c1.color = 1; c1.matrix = 0;  // tex B, green
            auto& c2 = tm->cell({2, 0, 0}); c2.sprite = 0; c2.color = 2; c2.matrix = 0;  // tex A, blue (on top!)
            go->add_component(tm);
            auto* tr = new render::TilemapRenderer();
            tr->mode = 0;
            tr->set_shared_material(0, mat_trans);
            go->add_component(tr);
            go->set_active_self(true);
            sc.track(go);

            const uint64_t draws0 = gfx::counters().draws;
            render::render_camera_scene(cam);
            const bool ok = read_rt_px(rt, 32, 32, px);
            expect(ok && is_blue(px) && gfx::counters().draws - draws0 == 3,
                   "Tilemap overlapping sprites: preserve strict cell order (3 draws, later cell wins)");
        }

        // Animated quad tile: default snapshot cache caches each frame's VB (sharing the IB) and serves subsequent
        // cycles with zero buffer creates/writes/rebuilds; disabling the snapshot cache falls back to in-place
        // dynamic VB patching without recreating buffers.
        {
            auto run_anim_quad_case = [&](bool cache_on) {
                render::set_tilemap_anim_cache_for_test(cache_on ? 1 : 0);
                SceneScope sc;
                auto* go = new GameObject();
                auto* t = new Transform();
                go->add_component(t);
                t->local_position = {0.0f, 0.0f, 5.0f};
                auto* tm = new render::Tilemap();
                tm->tile_anchor = {0.0f, 0.0f, 0.0f};
                tm->matrices.push_back(render::Matrix4::identity());
                tm->colors.push_back(kRed);
                render::Sprite* small_a = make_unit_tile_sprite(render::white_texture(), 1.0f, 1.0f);
                render::Sprite* big_a = make_unit_tile_sprite(render::white_texture(), 10.0f, 10.0f);
                render::Tilemap::CellData cd;
                cd.sprite = small_a;
                cd.color = kRed;
                cd.animated = true;
                cd.anim.sprites = {small_a, big_a};
                cd.anim.speed = 1.0f;
                tm->set_cell({0, 0, 0}, nullptr, cd);
                go->add_component(tm);
                auto* tr = new render::TilemapRenderer();
                tr->mode = 0;
                tr->set_shared_material(0, mat_trans);
                go->add_component(tr);
                go->set_active_self(true);
                sc.track(go);

                player::state.time = 0.0;
                render::render_camera_scene(cam);
                const uint64_t bufs_after_first = gfx::counters().buffers_created;
                const uint64_t builds_after_first = render::tilemap_cache_stats(tr).builds;
                const bool ok0 = read_rt_px(rt, 8, 32, left);  // outside 1x1 quad -> bg
                player::state.time = 1.0;  // switch to 10x10 quad -> covers entire view
                render::render_camera_scene(cam);
                const bool ok1 = read_rt_px(rt, 8, 32, right);  // inside 10x10 quad -> red

                if (cache_on) {
                    const uint64_t bufs_after_second = gfx::counters().buffers_created;
                    const uint64_t writes_after_second = gfx::counters().buffer_writes;
                    const uint64_t builds_after_second = render::tilemap_cache_stats(tr).builds;
                    uint8_t cyc0[4] = {}, cyc1[4] = {};
                    player::state.time = 2.0;  // cycle back to frame 0 (snapshot cache hit)
                    render::render_camera_scene(cam);
                    const bool ok2 = read_rt_px(rt, 8, 32, cyc0);
                    player::state.time = 3.0;  // cycle back to frame 1 (snapshot cache hit)
                    render::render_camera_scene(cam);
                    const bool ok3 = read_rt_px(rt, 8, 32, cyc1);
                    const auto st = render::tilemap_cache_stats(tr);
                    expect(ok0 && is_bg(left) && ok1 && is_red(right) && ok2 && is_bg(cyc0) && ok3 && is_red(cyc1) &&
                               bufs_after_second == bufs_after_first + 1 &&
                               builds_after_second == builds_after_first + 1 &&
                               gfx::counters().buffers_created == bufs_after_second &&
                               gfx::counters().buffer_writes == writes_after_second &&
                               st.builds == builds_after_second && st.anim_snapshots == 2,
                           "Tilemap animated quad (snapshot cache): caches 2 frame VBs sharing IB and hits with 0 uploads on repeat cycles");
                } else {
                    expect(ok0 && is_bg(left) && ok1 && is_red(right) &&
                               gfx::counters().buffers_created == bufs_after_first &&
                               render::tilemap_cache_stats(tr).builds == builds_after_first + 1,
                           "Tilemap animated quad (cache off): patches dynamic GPU VB in place without recreating buffers");
                }
                player::state.time = 0.0;
                render::set_tilemap_anim_cache_for_test(-1);
                retire_object(small_a);
                retire_object(big_a);
            };
            run_anim_quad_case(true);
            run_anim_quad_case(false);
        }

        // Animated tile starting on a 4-vertex strip mesh (0,1,2,2,1,3) rebuilds IB when switching to a standard quad
        // (0,1,2,0,2,3) so the full quad renders cleanly instead of a bowtie.
        {
            SceneScope sc;
            auto* go = new GameObject();
            auto* t = new Transform();
            go->add_component(t);
            t->local_position = {0.0f, 0.0f, 5.0f};
            auto* tm = new render::Tilemap();
            tm->tile_anchor = {0.0f, 0.0f, 0.0f};
            tm->matrices.push_back(render::Matrix4::identity());
            tm->colors.push_back(kRed);
            render::Sprite* strip_a = make_unit_tile_sprite(render::white_texture(), 10.0f, 10.0f);
            strip_a->positions = {{-5, -5, 0}, {-5, 5, 0}, {5, -5, 0}, {5, 5, 0}};
            strip_a->indices = {0, 1, 2, 2, 1, 3};
            strip_a->recompute_bounds();
            render::Sprite* quad_a = make_unit_tile_sprite(render::white_texture(), 10.0f, 10.0f);
            render::Tilemap::CellData cd;
            cd.sprite = strip_a;
            cd.color = kRed;
            cd.animated = true;
            cd.anim.sprites = {strip_a, quad_a};
            cd.anim.speed = 1.0f;
            tm->set_cell({0, 0, 0}, nullptr, cd);
            go->add_component(tm);
            auto* tr = new render::TilemapRenderer();
            tr->mode = 0;
            tr->set_shared_material(0, mat_trans);
            go->add_component(tr);
            go->set_active_self(true);
            sc.track(go);

            player::state.time = 0.0;
            render::render_camera_scene(cam);
            const uint64_t bufs_after_first = gfx::counters().buffers_created;
            player::state.time = 1.0;
            render::render_camera_scene(cam);
            uint8_t top[4] = {}, bot[4] = {};
            const bool ok = read_rt_px(rt, 16, 32, left) && read_rt_px(rt, 48, 32, right) &&
                            read_rt_px(rt, 32, 16, top) && read_rt_px(rt, 32, 48, bot);
            expect(ok && is_red(left) && is_red(right) && is_red(top) && is_red(bot) &&
                       gfx::counters().buffers_created > bufs_after_first,
                   "Tilemap animated strip->quad: rebuilds IB and renders full quad without bowtie");
            player::state.time = 0.0;
            retire_object(strip_a);
            retire_object(quad_a);
        }

        // Split/bucketed chunk with an animated tile that grows past cell bounds rebuilds unsplit/unbucketed so cell order holds.
        {
            SceneScope sc;
            auto* go = new GameObject();
            auto* t = new Transform();
            go->add_component(t);
            t->local_position = {-1.0f, 0.0f, 5.0f};
            auto* tm = new render::Tilemap();
            tm->tile_anchor = {0.0f, 0.0f, 0.0f};
            tm->matrices.push_back(render::Matrix4::identity());
            tm->colors.push_back(kRed);
            tm->colors.push_back(kGreen);
            tm->colors.push_back(kBlue);
            tm->sprites.push_back(tile_a);
            tm->sprites.push_back(tile_b);
            render::Tilemap::CellData cd;
            cd.sprite = tile_a;
            cd.color = kBlue;
            cd.animated = true;
            cd.anim.sprites = {tile_a, wide_a};  // frame 0: 1x1 (no overlap), frame 1: 3x3 (overlaps cell (1,0))
            cd.anim.speed = 1.0f;
            auto& c0 = tm->cell({0, 0, 0}); c0.sprite = 0; c0.color = 0; c0.matrix = 0;  // static tex A, red (first)
            auto& c1 = tm->cell({1, 0, 0}); c1.sprite = 1; c1.color = 1; c1.matrix = 0;  // static tex B, green (second)
            auto& c3 = tm->cell({3, 0, 0}); c3.sprite = 1; c3.color = 1; c3.matrix = 0;  // static tex B, green (collapses with c1)
            tm->set_cell({2, 0, 0}, nullptr, cd);                                      // anim tex A, blue (overlaps c1 on frame 1)
            go->add_component(tm);
            auto* tr = new render::TilemapRenderer();
            tr->mode = 0;
            tr->set_shared_material(0, mat_trans);
            go->add_component(tr);
            go->set_active_self(true);
            sc.track(go);

            player::state.time = 0.0;
            const uint64_t draws0 = gfx::counters().draws;
            render::render_camera_scene(cam);
            expect(gfx::counters().draws - draws0 == 3,
                   "Tilemap bucketed animated growth: starts split+bucketed (2 static + 1 anim = 3 draws, down from 4)");

            player::state.time = 1.0;  // cell (2,0) grows to 3x3, overlapping cell (1,0) at camera center
            const uint64_t draws1 = gfx::counters().draws;
            render::render_camera_scene(cam);
            const bool ok = read_rt_px(rt, 32, 32, px);  // center = cell (1,0); strict cell order draws (2,0) blue over (1,0) green
            expect(ok && is_blue(px) && gfx::counters().draws - draws1 == 4,
                   "Tilemap bucketed animated growth: rebuilds unbucketed (4 draws) so cell (2,0) blue draws over (1,0) green");
            player::state.time = 0.0;
        }

        retire_object(tile_a);
        retire_object(tile_b);
        retire_object(wide_a);
        retire_object(wide_b);
        flush_graveyard();
    }

    // 5k. Fast unrotated TRS/affine compose and per-camera TransformMatrixCache (including >64-deep chains
    //     and parent mutation between frames).
    {
        auto mat_near = [](const render::Matrix4& a, const render::Matrix4& b) {
            for (int i = 0; i < 16; i++)
                if (std::fabs(a.m[i] - b.m[i]) > 1e-4f) return false;
            return true;
        };
        SceneScope sc;
        auto* root_go = new GameObject();
        auto* root_t = new Transform();
        root_go->add_component(root_t);
        root_t->local_position = {1.5f, -2.0f, 3.0f};
        root_t->local_scale = {-2.0f, 0.5f, 3.0f};  // non-uniform + negative scale, identity rotation
        sc.track(root_go);

        auto* mid_go = new GameObject();
        auto* mid_t = new Transform();
        mid_go->add_component(mid_t);
        mid_t->set_parent(root_t, false);
        mid_t->local_position = {4.0f, 2.0f, -1.0f};
        mid_t->local_rotation = {0.0f, 0.0f, 0.70710678f, 0.70710678f};  // 90 deg Z
        mid_t->local_scale = {1.0f, -1.5f, 2.0f};

        auto* leaf_go = new GameObject();
        auto* leaf_t = new Transform();
        leaf_go->add_component(leaf_t);
        leaf_t->set_parent(mid_t, false);
        leaf_t->local_position = {0.5f, 1.0f, 0.25f};
        leaf_t->local_scale = {2.0f, 3.0f, -1.0f};

        const render::Matrix4 ref_root =
            render::Matrix4::trs(root_t->local_position, root_t->local_rotation, root_t->local_scale);
        const render::Matrix4 ref_mid =
            ref_root * render::Matrix4::trs(mid_t->local_position, mid_t->local_rotation, mid_t->local_scale);
        const render::Matrix4 ref_leaf =
            ref_mid * render::Matrix4::trs(leaf_t->local_position, leaf_t->local_rotation, leaf_t->local_scale);
        expect(mat_near(render::transform_local_to_world(root_t), ref_root) &&
                   mat_near(render::transform_local_to_world(mid_t), ref_mid) &&
                   mat_near(render::transform_local_to_world(leaf_t), ref_leaf),
               "fast unrotated TRS/affine compose matches full Matrix4::trs across negative/non-uniform/rotated chain");

        // Deep hierarchy (>64 levels) exercises TransformMatrixCache's heap-spill ancestor walk and per-camera reset.
        auto* deep_root = new GameObject();
        auto* cur_t = new Transform();
        deep_root->add_component(cur_t);
        deep_root->set_active_self(true);
        sc.track(deep_root);
        for (int depth = 0; depth < 70; depth++) {
            auto* child = new GameObject();
            auto* ct = new Transform();
            child->add_component(ct);
            ct->set_parent(cur_t, false);
            ct->local_position = {depth == 0 ? -2.5f : 0.0f, 0.0f, 0.0f};
            child->set_active_self(true);
            cur_t = ct;
        }
        make_sprite_go(sc, half_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, cur_t);
        expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
               "TransformMatrixCache (>64 deep chain): sprite draws on left half");
        // Mutating an ancestor between renders must invalidate cache immediately.
        deep_root->transform()->set_local_position({5.0f, 0.0f, 0.0f});
        expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_red(right),
               "TransformMatrixCache: parent transform update between renders shifts sprite to right half");
    }

    // 5l. Cull-and-sort fast paths: culling_mask == 0 early-out, same-frame multi-camera world cache
    //     sharing & pre_cull mutation invalidation, Sprite::bounds_ver invalidation, and axis-aligned
    //     vs rotated orthographic frustum culling.
    {
        // culling_mask == 0 draws nothing and leaves subsequent camera rendering intact.
        {
            SceneScope sc;
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f);
            cam->culling_mask = 0;
            const uint64_t draws_before = gfx::counters().draws;
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right) &&
                       gfx::counters().draws == draws_before,
                   "culling_mask == 0 early-out skips scene culling and draws nothing");
            cam->culling_mask = -1;
            expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_red(right),
                   "restoring culling_mask after 0-mask pass draws scene normally");
        }

        // Same-frame multi-camera TransformWorldCache sharing: unchanged transforms reuse cached
        // world matrices across cameras; pre_cull mutation via set_local_position invalidates them.
        {
            SceneScope sc;
            auto* rt2 = new render::RenderTexture();
            rt2->width = 64;
            rt2->height = 64;
            rt2->color_format = render::fmt::R8G8B8A8_UNorm;
            rt2->depth_format = render::fmt::D24_UNorm_S8_UInt;
            rt2->create();
            Camera* cam2 = make_camera(rt2, true);
            cam2->depth = 1.0f;
            cam->depth = 0.0f;
            sc.track(cam2->game_object);

            GameObject* parent_go = new GameObject();
            auto* parent_t = new Transform();
            parent_go->add_component(parent_t);
            parent_t->local_position = {-2.5f, 0.0f, 0.0f};
            parent_go->set_active_self(true);
            sc.track(parent_go);
            make_sprite_go(sc, half_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, parent_t);

            render::CameraHooks hooks;
            render::render_frame({cam, cam2}, hooks, "multi-cam-shared");
            uint8_t l1[4] = {}, r1[4] = {}, l2[4] = {}, r2[4] = {};
            const bool ok_same = read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                                 read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2);
            expect(ok_same && is_red(l1) && is_bg(r1) && is_red(l2) && is_bg(r2),
                   "same-frame multi-camera cache reuse draws identical world position on both cameras");

            hooks.pre_cull = [&](Camera* c) {
                if (c == cam2) parent_t->set_local_position({2.5f, 0.0f, 0.0f});
            };
            render::render_frame({cam, cam2}, hooks, "multi-cam-mutated");
            const bool ok_mut = read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                                read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2);
            expect(ok_mut && is_red(l1) && is_bg(r1) && is_bg(l2) && is_red(r2),
                   "same-frame multi-camera pre_cull transform mutation invalidates shared cache");
            retire_object(rt2);
            flush_graveyard();
        }

        // Same-frame multi-camera SkinnedMeshRenderer::CullCache + OnPreRender / Camera.Render invalidation:
        // verifies cached bounds stay exact when OnPreRender moves bones/root, toggles update_when_offscreen,
        // or swaps mesh/root_bone between cameras in the same frame.
        {
            auto make_skinned_quad = [](float x0, float x1, const Color& c) {
                auto* m = new render::Mesh();
                const Vector3 pos[4] = {{x0, -2, 0}, {x1, -2, 0}, {x1, 2, 0}, {x0, 2, 0}};
                const Color col[4] = {c, c, c, c};
                const uint32_t tris[6] = {0, 1, 2, 0, 2, 3};
                const uint32_t bones[4] = {0, 0, 0, 0};
                m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4);
                m->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(col), 4);
                m->set_channel(13, gfx::AttribFormat::UInt32, 1, reinterpret_cast<const uint8_t*>(bones), 4);
                m->set_indices(0, 0, tris, 6, true, 0);
                m->set_bind_poses({render::Matrix4::identity()});
                m->upload_mesh_data(true);
                return m;
            };
            SceneScope sc;
            render::Mesh* mesh_a = make_skinned_quad(-3.0f, -1.0f, kGreen);
            render::Mesh* mesh_b = make_skinned_quad(1.0f, 3.0f, kBlue);
            auto* rt2 = new render::RenderTexture();
            rt2->width = 64;
            rt2->height = 64;
            rt2->color_format = render::fmt::R8G8B8A8_UNorm;
            rt2->depth_format = render::fmt::D24_UNorm_S8_UInt;
            rt2->create();
            Camera* cam2 = make_camera(rt2, true);
            cam2->depth = 1.0f;
            cam->depth = 0.0f;
            sc.track(cam2->game_object);

            auto* rig_go = sc.track(new GameObject());
            auto* root_a = new Transform();
            rig_go->add_component(root_a);
            auto* alt_root_go = sc.track(new GameObject());
            auto* root_b = new Transform();
            alt_root_go->add_component(root_b);
            root_b->set_local_position({50.0f, 0.0f, 0.0f});  // offscreen

            auto* joint_go = sc.track(new GameObject());
            auto* joint = new Transform();
            joint_go->add_component(joint);
            joint->set_parent(root_a, false);

            auto* skin_go = sc.track(new GameObject());
            auto* skin_t = new Transform();
            skin_go->add_component(skin_t);
            auto* skin = new render::SkinnedMeshRenderer();
            skin->mesh_id = mesh_a->instance_id;
            skin->root_bone_id = root_a->instance_id;
            skin->bone_ids = {joint->instance_id};
            skin->set_shared_material(0, mat_opaque);
            skin->set_custom_bounds({-2.0f, 0.0f, 0.0f}, {1.5f, 2.0f, 1.0f});
            skin->update_when_offscreen = false;
            skin_go->add_component(skin);
            skin_go->set_active_self(true);

            uint8_t l1[4] = {}, r1[4] = {}, l2[4] = {}, r2[4] = {};
            // 1. Steady multi-camera reuse (update_when_offscreen = false).
            render::render_frame({cam, cam2}, render::CameraHooks{}, "skin-cull-steady");
            expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                       read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                       is_green(l1) && is_bg(r1) && is_green(l2) && is_bg(r2),
                   "SkinnedMeshRenderer CullCache: steady multi-camera draws on both cameras");

            // 2. OnPreRender on cam moves root_a +4 in X -> cam2 must invalidate cached world bounds and draw on right.
            {
                render::CameraHooks hooks;
                hooks.pre_render = [&](Camera* c) {
                    if (c == cam) root_a->set_local_position({4.0f, 0.0f, 0.0f});
                };
                render::render_frame({cam, cam2}, hooks, "skin-cull-prerender-move");
                expect(read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) && is_bg(l2) && is_green(r2),
                       "SkinnedMeshRenderer CullCache: OnPreRender root move invalidates bounds for next camera");
            }

            // 3. update_when_offscreen = true: root_a starts offscreen (x=50), joint starts offscreen (local 0 -> world 50).
            //    OnPreRender on cam moves joint to local -48 (world +2, right half) -> cam2 must bring it into frustum!
            root_a->set_local_position({50.0f, 0.0f, 0.0f});
            joint->set_local_position({0.0f, 0.0f, 0.0f});
            skin->update_when_offscreen = true;
            {
                render::CameraHooks hooks;
                hooks.pre_render = [&](Camera* c) {
                    if (c == cam) joint->set_local_position({-46.0f, 0.0f, 0.0f});  // world x=4 -> [-3,-1]+4=[1,3]
                };
                render::render_frame({cam, cam2}, hooks, "skin-cull-offscreen-bone-move");
                expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                           read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                           is_bg(l1) && is_bg(r1) && is_bg(l2) && is_green(r2),
                       "SkinnedMeshRenderer CullCache: OnPreRender bone move invalidates offscreen bounds for cam2");
            }

            // 3b. Visible bone moved in FIRST camera's OnPreRender (update_when_offscreen = true, rigid single-bone):
            //     pose_bounds() populates tcache during cam's cull; cam's OnPreRender moves the visible joint +4 in X.
            //     BOTH cam (first camera) AND cam2 (second camera) must render at the new right-half position!
            root_a->set_local_position({0.0f, 0.0f, 0.0f});
            joint->set_local_position({0.0f, 0.0f, 0.0f});
            skin->update_when_offscreen = true;
            render::render_frame({cam, cam2}, render::CameraHooks{}, "skin-prerender-visible-rigid-prime");
            expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                       read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                       is_green(l1) && is_bg(r1) && is_green(l2) && is_bg(r2),
                   "SkinnedMeshRenderer OnPreRender: visible rigid-bone quad primes on left for both cameras");
            {
                render::CameraHooks hooks;
                hooks.pre_render = [&](Camera* c) {
                    if (c == cam) joint->set_local_position({4.0f, 0.0f, 0.0f});  // [-3,-1]+4=[1,3] (right half)
                };
                render::render_frame({cam, cam2}, hooks, "skin-prerender-visible-rigid-move");
                expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                           read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                           is_bg(l1) && is_green(r1) && is_bg(l2) && is_green(r2),
                       "SkinnedMeshRenderer OnPreRender: rigid single-bone move renders at new position on cam and cam2");
            }

            // 3c. Same regression test for general multi-bone CPU skinning (2 weighted bones, non-rigid path):
            //     tests both check_skin_bones_unchanged() and compute_skin_bone_poses() after OnPreRender.
            {
                auto* mesh_2b = new render::Mesh();
                const Vector3 pos[4] = {{-3.0f, -2.0f, 0.0f}, {-1.0f, -2.0f, 0.0f},
                                        {-1.0f, 2.0f, 0.0f},  {-3.0f, 2.0f, 0.0f}};
                const Color col[4] = {kGreen, kGreen, kGreen, kGreen};
                const uint32_t tris[6] = {0, 1, 2, 0, 2, 3};
                const float weights[8] = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
                const uint32_t bones[8] = {0, 1, 0, 1, 0, 1, 0, 1};
                mesh_2b->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4);
                mesh_2b->set_channel(3, gfx::AttribFormat::Float32, 4, reinterpret_cast<const uint8_t*>(col), 4);
                mesh_2b->set_channel(12, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(weights), 4);
                mesh_2b->set_channel(13, gfx::AttribFormat::UInt32, 2, reinterpret_cast<const uint8_t*>(bones), 4);
                mesh_2b->set_indices(0, 0, tris, 6, true, 0);
                mesh_2b->set_bind_poses({render::Matrix4::identity(), render::Matrix4::identity()});
                mesh_2b->upload_mesh_data(true);

                auto* b0_go = sc.track(new GameObject());
                auto* b0 = new Transform();
                b0_go->add_component(b0);
                b0->set_parent(joint, false);
                auto* b1_go = sc.track(new GameObject());
                auto* b1 = new Transform();
                b1_go->add_component(b1);
                b1->set_parent(joint, false);

                joint->set_local_position({0.0f, 0.0f, 0.0f});
                skin->mesh_id = mesh_2b->instance_id;
                skin->bone_ids = {b0->instance_id, b1->instance_id};
                skin->update_when_offscreen = true;
                expect(!mesh_2b->is_rigid_single_bone(),
                       "SkinnedMeshRenderer OnPreRender: 2-bone mesh exercises general CPU skinning path");

                render::render_frame({cam, cam2}, render::CameraHooks{}, "skin-prerender-visible-2bone-prime");
                expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                           read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                           is_green(l1) && is_bg(r1) && is_green(l2) && is_bg(r2),
                       "SkinnedMeshRenderer OnPreRender: visible 2-bone quad primes on left for both cameras");

                render::CameraHooks hooks;
                hooks.pre_render = [&](Camera* c) {
                    if (c == cam) joint->set_local_position({4.0f, 0.0f, 0.0f});
                };
                render::render_frame({cam, cam2}, hooks, "skin-prerender-visible-2bone-move");
                expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                           read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                           is_bg(l1) && is_green(r1) && is_bg(l2) && is_green(r2),
                       "SkinnedMeshRenderer OnPreRender: 2-bone move renders at new position on cam and cam2");

                skin->mesh_id = mesh_a->instance_id;
                skin->bone_ids = {joint->instance_id};
                retire_object(mesh_2b);
            }

            // 4. Mesh swap and root_bone swap invalidate CullCache cleanly.
            root_a->set_local_position({0.0f, 0.0f, 0.0f});
            joint->set_local_position({0.0f, 0.0f, 0.0f});
            skin->update_when_offscreen = false;
            skin->set_custom_bounds({2.0f, 0.0f, 0.0f}, {1.5f, 2.0f, 1.0f});
            skin->mesh_id = mesh_b->instance_id;
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_blue(right),
                   "SkinnedMeshRenderer CullCache: swapping mesh_id + custom bounds draws new mesh");
            skin->root_bone_id = root_b->instance_id;  // at x=50 -> culled out!
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
                   "SkinnedMeshRenderer CullCache: swapping root_bone_id to offscreen root culls renderer");

            // 5. Camera.Render() inside OnPostRender reuses frame stamp when unchanged and reflects transform updates.
            skin->root_bone_id = root_a->instance_id;
            {
                render::CameraHooks hooks;
                hooks.post_render = [&](Camera* c) {
                    if (c == cam) {
                        render::render_camera_scene(cam2);  // unchanged transform: draws blue on right
                    }
                };
                render::render_frame({cam}, hooks, "cam-render-in-postrender");
                expect(read_rt_px(rt, 16, 32, l1) && read_rt_px(rt, 48, 32, r1) &&
                           read_rt_px(rt2, 16, 32, l2) && read_rt_px(rt2, 48, 32, r2) &&
                           is_bg(l1) && is_blue(r1) && is_bg(l2) && is_blue(r2),
                       "Camera.Render inside OnPostRender preserves exact TransformWorldCache state");
            }

            // 6. Post-OnPreRender depth/color TransformWorldCache slot stability:
            //    after invalidate_checked_stamp() runs following OnPreRender, collect_shadow_meshes()
            //    must NOT mutate g_cull_visible_tcache->worlds[idx] between depth and color reads,
            //    while still resolving fresh shadow world matrices (and still reusing tcache when clean).
            {
                using render::detail::ShadowMesh;
                using render::detail::TransformWorldCache;
                using render::detail::collect_shadow_meshes;
                using render::detail::g_cull_visible_cam;
                using render::detail::g_cull_visible_tcache;

                for (bool invalidate : {false, true}) {
                    SceneScope sub_sc;
                    auto* mgo = sub_sc.track(new GameObject());
                    mgo->layer = 29;
                    auto* mtf = new Transform();
                    mgo->add_component(mtf);
                    auto* mmr = new render::MeshRenderer();
                    mgo->add_component(mmr);
                    mmr->set_shared_material(0, mat_opaque);
                    mgo->set_active_self(true);

                    Camera sub_cam;
                    sub_cam.culling_mask = 1u << 29;
                    TransformWorldCache tc(true);
                    tc.begin_pass(true, 1);
                    const uint32_t idx = tc.resolve_idx(mtf);

                    g_cull_visible_cam = &sub_cam;
                    g_cull_visible_tcache = &tc;

                    mtf->set_local_position({4.0f, 0.0f, 0.0f});
                    if (invalidate) tc.invalidate_checked_stamp();

                    const render::Matrix4 depth_world = tc.mesh_world_at(idx);
                    std::vector<ShadowMesh> shadow_meshes;
                    collect_shadow_meshes(&sub_cam, ~0u, ~0u, shadow_meshes);
                    const render::Matrix4 color_world = tc.mesh_world_at(idx);

                    g_cull_visible_cam = nullptr;
                    g_cull_visible_tcache = nullptr;

                    expect(shadow_meshes.size() == 1 && std::fabs(shadow_meshes[0].world.m[12] - 4.0f) < 1e-4f,
                           invalidate
                               ? "OnPreRender depth/color parity (invalidated): shadow pass sees updated X=4 transform"
                               : "OnPreRender depth/color parity (uninvalidated): shadow pass sees updated X=4 transform");
                    expect(std::fabs(depth_world.m[12] - color_world.m[12]) < 1e-4f &&
                               std::fabs(color_world.m[12]) < 1e-4f,
                           invalidate
                               ? "OnPreRender depth/color parity (invalidated): depth and color tcache slots stay identical (X=0)"
                               : "OnPreRender depth/color parity (uninvalidated): depth and color tcache slots stay identical (X=0)");

                    // Next camera pass in the same frame resets invalidated_in_pass and reuses visible tcache cleanly.
                    tc.begin_pass(true, 1);
                    const uint32_t idx2 = tc.resolve_idx(mtf);
                    expect(!tc.invalidated_in_pass && std::fabs(tc.mesh_world_at(idx2).m[12] - 4.0f) < 1e-4f,
                           "OnPreRender depth/color parity: subsequent begin_pass resets invalidated_in_pass and resolves X=4");
                }
            }

            retire_object(mesh_a);
            retire_object(mesh_b);
            retire_object(rt2);
            flush_graveyard();
        }

        // Sprite::bounds_ver invalidates cached SpriteRenderer local/world bounds in place.
        {
            SceneScope sc;
            render::Sprite* dyn_sp = make_quad_sprite(2.0f, 2.0f);
            GameObject* sgo = make_sprite_go(sc, dyn_sp, kGreen, mat_trans, 5.0f);
            sgo->transform()->set_local_position({20.0f, 0.0f, 5.0f});  // offscreen to the right (view is [-5, 5])
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
                   "Sprite bounds_ver: offscreen sprite is culled");
            // Grow sprite geometry to cover [-25, +25] in X and recompute bounds without changing Sprite* or Transform.
            dyn_sp->positions = {{-25, -5, 0}, {-25, 5, 0}, {25, 5, 0}, {25, -5, 0}};
            dyn_sp->recompute_bounds();
            expect(render_and_sample_lr(cam, rt, left, right) && is_green(left) && is_green(right),
                   "Sprite bounds_ver: in-place recompute_bounds invalidates SpriteRenderer cull cache");
            retire_object(dyn_sp);
            flush_graveyard();
        }

        // Axis-aligned ortho fast-path culling (X/Y/Z bounds) and rotated ortho fallback.
        {
            SceneScope sc;
            // Camera at z=-10, near=0.1, far=100, ortho_size=5 (aspect=1 -> x,y in [-5, 5], z in [-9.9, 90]).
            render::Sprite* sp = make_quad_sprite(2.0f, 2.0f);
            GameObject* sgo = make_sprite_go(sc, sp, kBlue, mat_trans, 5.0f);
            sgo->transform()->set_local_position({0.0f, 0.0f, 5.0f});
            expect(render_and_sample_lr(cam, rt, left, right) && read_rt_px(rt, 32, 32, px) && is_blue(px),
                   "ortho frustum: center sprite inside view draws");
            sgo->transform()->set_local_position({0.0f, 0.0f, -15.0f});  // behind near plane
            expect(render_and_sample_lr(cam, rt, left, right) && read_rt_px(rt, 32, 32, px) && is_bg(px),
                   "ortho frustum: sprite behind near plane is culled");
            sgo->transform()->set_local_position({0.0f, 0.0f, 95.0f});  // beyond far plane
            expect(render_and_sample_lr(cam, rt, left, right) && read_rt_px(rt, 32, 32, px) && is_bg(px),
                   "ortho frustum: sprite beyond far plane is culled");
            sgo->transform()->set_local_position({8.0f, 0.0f, 5.0f});  // outside +X
            expect(render_and_sample_lr(cam, rt, left, right) && read_rt_px(rt, 32, 32, px) && is_bg(px),
                   "ortho frustum: sprite outside +X is culled");

            // Rotate camera 45 deg around Z (exercises non-axis-aligned ortho plane path); sprite at (4,4,5) ->
            // rotated x = (4*cos + 4*sin) > 5 (outside), sprite at (0,0,5) still center.
            cam->game_object->transform()->local_rotation = {0.0f, 0.0f, 0.38268343f, 0.92387953f};
            cam->game_object->transform()->mark_transform_changed();
            sgo->transform()->set_local_position({0.0f, 0.0f, 5.0f});
            expect(render_and_sample_lr(cam, rt, left, right) && read_rt_px(rt, 32, 32, px) && is_blue(px),
                   "rotated ortho frustum: center sprite draws");
            cam->game_object->transform()->local_rotation = {0.0f, 0.0f, 0.0f, 1.0f};
            cam->game_object->transform()->mark_transform_changed();
            retire_object(sp);
            flush_graveyard();
        }

        // Particle frustum culling: onscreen sample-point early-accept vs offscreen bounds cull.
        {
            SceneScope sc;
            GameObject* pgo = make_particle_go(sc, kRed, mat_trans, 5.0f);
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "particle frustum early-accept: onscreen particle draws");
            pgo->transform()->set_local_position({50.0f, 0.0f, 5.0f});
            const uint64_t draws_before = gfx::counters().draws;
            expect(render_and_sample(cam, rt, px) && is_bg(px) && gfx::counters().draws == draws_before,
                   "particle frustum culling: offscreen particle system is culled");
        }
    }

    // 5m. Unlimited SpriteMask sorting ranges (> 4 distinct ranges on one camera via dynamic 4-bit LRU cache):
    //     disjoint ranges (Inside & Outside), 5+ overlapping ranges unioned into 1 bit, SortingGroup isolation,
    //     mid-scene opaque depth write vs dynamic mask write/clear, Don't Clear camera, and batch lookahead safety
    //     for both SpriteRenderer and ParticleSystemRenderer.
    {
        render::Sprite* strip_sp = make_quad_sprite(1.25f, 10.0f);  // 8 strips cover [-5, +5]
        auto strip_world_x = [](int k) { return -5.0f + (float(k) + 0.5f) * 1.25f; };
        auto strip_px_x = [](int k) { return k * 8 + 4; };
        auto make_strip_mask = [&](SceneScope& sc, int strip_k, render::Material* mat, int32_t back_order,
                                   int32_t front_order, Transform* parent = nullptr, float z = 5.0f) {
            GameObject* go = make_left_mask_go(sc, strip_sp, mat, true, kLayerDefault, back_order, kLayerDefault,
                                               front_order, parent);
            go->transform()->local_position = {strip_world_x(strip_k), 0.0f, z};
            return go;
        };
        auto make_group = [&](SceneScope& sc) {
            auto* go = new GameObject();
            go->add_component(new Transform());
            go->add_component(new render::SortingGroup());
            go->set_active_self(true);
            return sc.track(go);
        };
        const Color kPalette[8] = {
            {1.0f, 0.0f, 0.0f, 1.0f},  // 0: red
            {0.0f, 1.0f, 0.0f, 1.0f},  // 1: green
            {0.0f, 0.0f, 1.0f, 1.0f},  // 2: blue
            {1.0f, 1.0f, 0.0f, 1.0f},  // 3: yellow
            {1.0f, 0.0f, 1.0f, 1.0f},  // 4: magenta
            {0.0f, 1.0f, 1.0f, 1.0f},  // 5: cyan
            {1.0f, 0.5f, 0.0f, 1.0f},  // 6: orange
            {0.5f, 0.0f, 1.0f, 1.0f},  // 7: purple
        };
        auto matches_color = [](const uint8_t s[4], Color c) {
            return is_rgb(s, int(std::lround(c.r * 255.0f)), int(std::lround(c.g * 255.0f)),
                          int(std::lround(c.b * 255.0f)));
        };

        // 5m.1: 8 distinct non-overlapping custom-range SpriteMasks on one camera (VisibleInsideMask).
        {
            SceneScope sc;
            for (int k = 0; k < 8; ++k) {
                make_strip_mask(sc, k, mat_mask, k * 10, k * 10 + 10);
                make_sprite_go(sc, full_sp, kPalette[k], mat_trans, 5.0f, kLayerDefault, k * 10 + 5, 1);
            }
            render::render_camera_scene(cam);
            bool all_ok = true;
            for (int k = 0; k < 8; ++k) {
                uint8_t s[4] = {};
                if (!read_rt_px(rt, strip_px_x(k), 32, s) || !matches_color(s, kPalette[k])) all_ok = false;
            }
            expect(all_ok, ">4 SpriteMask ranges: all 8 disjoint custom ranges mask VisibleInsideMask accurately");
        }

        // 5m.2: 8 distinct non-overlapping custom-range SpriteMasks on one camera (VisibleOutsideMask).
        {
            bool all_ok = true;
            for (int target = 0; target < 8; ++target) {
                SceneScope sc;
                for (int k = 0; k < 8; ++k) {
                    make_strip_mask(sc, k, mat_mask, k * 10, k * 10 + 10);
                }
                make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, target * 10 + 5, 2);
                render::render_camera_scene(cam);
                for (int k = 0; k < 8; ++k) {
                    uint8_t s[4] = {};
                    if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                        all_ok = false;
                        break;
                    }
                    const bool want_ok = (k == target) ? is_bg(s) : is_red(s);
                    if (!want_ok) all_ok = false;
                }
            }
            expect(all_ok, ">4 SpriteMask ranges: all 8 disjoint custom ranges mask VisibleOutsideMask accurately");
        }

        // 5m.3: 6 simultaneously overlapping custom-range SpriteMasks covering the SAME renderer (UnionSet).
        {
            // VisibleInsideMask: visible inside all 6 strips (0..5), clipped in strips 6..7.
            {
                SceneScope sc;
                for (int k = 0; k < 6; ++k) {
                    make_strip_mask(sc, k, mat_mask, k, 100);  // distinct back bounds -> 6 distinct ranges all holding 50
                }
                make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 50, 1);
                render::render_camera_scene(cam);
                bool ok = true;
                for (int k = 0; k < 8; ++k) {
                    uint8_t s[4] = {};
                    if (!read_rt_px(rt, strip_px_x(k), 32, s) || !(k < 6 ? is_red(s) : is_bg(s))) ok = false;
                }
                expect(ok, ">4 overlapping ranges (6 simultaneous): VisibleInsideMask shows union of all 6 masks");
            }
            // VisibleOutsideMask: clipped inside all 6 strips (0..5), visible in strips 6..7.
            {
                SceneScope sc;
                for (int k = 0; k < 6; ++k) {
                    make_strip_mask(sc, k, mat_mask, k, 100);
                }
                make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 50, 2);
                render::render_camera_scene(cam);
                bool ok = true;
                for (int k = 0; k < 8; ++k) {
                    uint8_t s[4] = {};
                    if (!read_rt_px(rt, strip_px_x(k), 32, s) || !(k < 6 ? is_bg(s) : is_green(s))) ok = false;
                }
                expect(ok, ">4 overlapping ranges (6 simultaneous): VisibleOutsideMask hides union of all 6 masks");
            }
        }

        // 5m.4: Interleaved SortingGroups with >4 ranges (6 ranges across 3 groups sharing identical sorting orders).
        {
            SceneScope sc;
            GameObject* groups[3] = {make_group(sc), make_group(sc), make_group(sc)};
            for (int g = 0; g < 3; ++g) {
                make_strip_mask(sc, g * 2 + 0, mat_mask, 0, 10, groups[g]->transform());
                make_strip_mask(sc, g * 2 + 1, mat_mask, 10, 20, groups[g]->transform());
                make_sprite_go(sc, full_sp, kPalette[g * 2 + 0], mat_trans, 5.0f, kLayerDefault, 5, 1,
                               groups[g]->transform());
                make_sprite_go(sc, full_sp, kPalette[g * 2 + 1], mat_trans, 5.0f, kLayerDefault, 15, 1,
                               groups[g]->transform());
            }
            // Ungrouped VisibleInsideMask sprite must not be unmasked by any grouped mask.
            make_sprite_go(sc, full_sp, kPalette[7], mat_trans, 5.0f, kLayerDefault, 5, 1);
            render::render_camera_scene(cam);
            bool ok = true;
            for (int k = 0; k < 8; ++k) {
                uint8_t s[4] = {};
                if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                    ok = false;
                    break;
                }
                if (k < 6 ? !matches_color(s, kPalette[k]) : !is_bg(s)) ok = false;
            }
            expect(ok, ">4 SpriteMask ranges: 6 ranges across 3 SortingGroups isolate accurately");
        }

        // 5m.5: Mid-scene opaque depth write (z=2) before dynamic 5th+ mask write/clear (z=5, ztest=LEqual material).
        {
            SceneScope sc;
            render::Material* mat_mask_z = make_material(prog, "Test/MaskLEqual", 3000, 4.0f, 1.0f);
            // Opaque full-screen quad at z=2 writes depth before any transparent (queue=3000) sprite draws.
            make_sprite_go(sc, full_sp, kBlue, mat_opaque_z, 2.0f, kLayerDefault, 0, 0);
            // 6 distinct masks placed BEHIND opaque depth (z=5), with masked transparent sprites IN FRONT (z=1).
            for (int k = 0; k < 6; ++k) {
                make_strip_mask(sc, k, mat_mask_z, k * 10, k * 10 + 10, nullptr, 5.0f);
                make_sprite_go(sc, full_sp, kPalette[k], mat_trans_ztest, 1.0f, kLayerDefault, k * 10 + 5, 1);
            }
            render::render_camera_scene(cam);
            bool ok = true;
            for (int k = 0; k < 8; ++k) {
                uint8_t s[4] = {};
                if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                    ok = false;
                    break;
                }
                if (k < 6 ? !matches_color(s, kPalette[k]) : !is_blue(s)) ok = false;
            }
            expect(ok, ">4 SpriteMask ranges: mid-scene opaque depth write does not break dynamic mask write or clear");
            retire_object(mat_mask_z->shader);
            retire_object(mat_mask_z);
            flush_graveyard();
        }

        // 5m.6: Don't Clear (clear_flags == 4) camera with >4 ranges clears leftover SpriteMask bits up front.
        {
            // Pass 1: fill RT with green AND leave stencil bit 0x80 set across the ENTIRE screen.
            {
                SceneScope sc;
                GameObject* full_mask = make_left_mask_go(sc, full_sp, mat_mask, false);
                full_mask->transform()->local_position = {0.0f, 0.0f, 5.0f};
                make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 0, 1);
                render::render_camera_scene(cam);
            }
            // Pass 2: Don't Clear camera with 6 distinct ranges; draw Red only in range 5 (strip 5).
            // Leftover 0x80 from Pass 1 must be cleared so strips 0..4 and 6..7 stay green!
            {
                SceneScope sc;
                cam->clear_flags = 4;  // Don't Clear
                for (int k = 0; k < 6; ++k) {
                    make_strip_mask(sc, k, mat_mask, k * 10, k * 10 + 10);
                }
                make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 55, 1);
                render::render_camera_scene(cam);
                cam->clear_flags = 2;  // restore SolidColor
                bool ok = true;
                for (int k = 0; k < 8; ++k) {
                    uint8_t s[4] = {};
                    if (!read_rt_px(rt, strip_px_x(k), 32, s) || !(k == 5 ? is_red(s) : is_green(s))) ok = false;
                }
                expect(ok, ">4 SpriteMask ranges: Don't Clear camera clears stale SpriteMask stencil bits up front");
            }
        }

        // 5m.7: Batch lookahead safety with >4 ranges (SpriteRenderer & ParticleSystemRenderer).
        // Two consecutive renderers at order 10 match 4 simultaneous ranges (strips 0..3, occupying all 4 cache slots);
        // the immediately following renderer at order 20 matches range 4 (strip 4). If lookahead mutated the cache
        // before the first batch drew, range 4 would evict one of strips 0..3 before the pair rendered!
        {
            // SpriteRenderer batch lookahead safety (with a canonical-transform batchable material so draw_sprite_item
            // enters the CPU-transform batching lookahead loop and merges the pair into 1 batched draw):
            {
                SceneScope sc;
                render::Material* mat_batch = make_material(prog, "Test/TransBatch", 3000, 8.0f, 0.0f);
                auto& vv = mat_batch->shader->data->subshaders[0].passes[0].vs.variants[0];
                vv.canonical_mvp_transform = true;
                vv.canonical_mvp_transform_with_flip = true;
                vv.canonical_transform_order[0] = 0;
                vv.canonical_transform_order[1] = 1;
                vv.canonical_transform_order[2] = 2;

                // 4 overlapping ranges holding order 10 (strips 0..3), plus 2 disjoint ranges (strips 4, 5) -> 6 ranges.
                for (int k = 0; k < 4; ++k) make_strip_mask(sc, k, mat_mask, k, 15);
                make_strip_mask(sc, 4, mat_mask, 15, 25);
                make_strip_mask(sc, 5, mat_mask, 25, 35);

                // Two consecutive sprites at order 10 (eligible to batch into 1 draw; both covered by strips 0..3).
                GameObject* s0 = make_sprite_go(sc, half_sp, kRed, mat_batch, 5.0f, kLayerDefault, 10, 1);
                s0->transform()->local_position = {-2.5f, 0.0f, 5.0f};  // covers left half (strips 0..3)
                GameObject* s1 = make_sprite_go(sc, half_sp, kRed, mat_batch, 5.0f, kLayerDefault, 10, 1);
                s1->transform()->local_position = {-2.5f, 0.0f, 5.0f};  // consecutive compatible neighbour
                // Immediately following sprite at order 20 (range 4 -> strip 4; breaks batch).
                make_sprite_go(sc, full_sp, kGreen, mat_batch, 5.0f, kLayerDefault, 20, 1);

                const uint64_t draws_before = gfx::counters().draws;
                render::render_camera_scene(cam);
                const uint64_t draws_delta = gfx::counters().draws - draws_before;
                bool ok = true;
                for (int k = 0; k < 8; ++k) {
                    uint8_t s[4] = {};
                    if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                        ok = false;
                        break;
                    }
                    const bool want = (k < 4) ? is_red(s) : (k == 4 ? is_green(s) : is_bg(s));
                    if (!want) ok = false;
                }
                // Expected draws: 4 mask writes (ranges 0..3) + 1 batched sprite draw (s0+s1) +
                //                 1 mask clear (LRU slot) + 1 mask write (range 4) + 1 sprite draw (s2) = 8.
                expect(ok && draws_delta == 8,
                       ">4 SpriteMask ranges: SpriteRenderer batch lookahead merges pair (8 draws) without evicting its 4 stencil bits");
                retire_object(mat_batch->shader);
                retire_object(mat_batch);
                flush_graveyard();
            }

            // ParticleSystemRenderer batch lookahead safety:
            {
                SceneScope sc;
                for (int k = 0; k < 4; ++k) make_strip_mask(sc, k, mat_mask, k, 15);
                make_strip_mask(sc, 4, mat_mask, 15, 25);
                make_strip_mask(sc, 5, mat_mask, 25, 35);

                make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 10, 1);
                make_particle_go(sc, kRed, mat_trans, 5.0f, kLayerDefault, 10, 1);
                make_particle_go(sc, kGreen, mat_trans, 5.0f, kLayerDefault, 20, 1);

                const uint64_t draws_before = gfx::counters().draws;
                render::render_camera_scene(cam);
                const uint64_t draws_delta = gfx::counters().draws - draws_before;
                bool ok = true;
                for (int k = 0; k < 8; ++k) {
                    uint8_t s[4] = {};
                    if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                        ok = false;
                        break;
                    }
                    const bool want = (k < 4) ? is_red(s) : (k == 4 ? is_green(s) : is_bg(s));
                    if (!want) ok = false;
                }
                // Expected draws: 4 mask writes + 1 batched particle draw + 1 mask clear + 1 mask write + 1 particle draw = 8.
                expect(ok && draws_delta == 8,
                       ">4 SpriteMask ranges: ParticleSystemRenderer batch lookahead merges pair (8 draws) without evicting its 4 stencil bits");
            }
        }

        // 5m.8: Real GPU union-slot eviction: 5 simultaneously overlapping masks populate slot 0 (0x80), then 4
        // subsequent distinct ranges evict slot 0; a full-screen sprite testing the reused bit must NOT inherit
        // any stale pixels from the evicted 5-range union.
        auto run_union_eviction = [&](const char* label) {
            SceneScope sc;
            // 5 overlapping ranges holding order 10 (strips 0..4) -> unioned into slot 0 (0x80).
            for (int k = 0; k < 5; ++k) make_strip_mask(sc, k, mat_mask, k, 15);
            // 4 subsequent disjoint ranges: orders 20 (slot 1), 30 (slot 2), 40 (slot 3), 50 (evicts LRU slot 0!).
            make_strip_mask(sc, 5, mat_mask, 15, 25);
            make_strip_mask(sc, 6, mat_mask, 25, 35);
            make_strip_mask(sc, 7, mat_mask, 35, 45);
            make_strip_mask(sc, 7, mat_mask, 45, 55);

            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 10, 1);           // strips 0..4 -> Red
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 20, 1);         // strip 5 -> Green
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 5.0f, kLayerDefault, 30, 1);          // strip 6 -> Blue
            make_sprite_go(sc, full_sp, kPalette[3], mat_trans, 5.0f, kLayerDefault, 40, 1);    // strip 7 -> Yellow
            make_sprite_go(sc, full_sp, kPalette[4], mat_trans, 5.0f, kLayerDefault, 50, 1);    // strip 7 ONLY -> Magenta

            render::render_camera_scene(cam);
            bool ok = true;
            for (int k = 0; k < 8; ++k) {
                uint8_t s[4] = {};
                if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                    ok = false;
                    break;
                }
                const bool want = (k < 5)    ? is_red(s)
                                  : (k == 5) ? is_green(s)
                                  : (k == 6) ? is_blue(s)
                                             : matches_color(s, kPalette[4]);
                if (!want) ok = false;
            }
            expect(ok, label);
        };
        run_union_eviction(">4 SpriteMask ranges: evicting a 5-range union slot leaves zero stale pixels on reused bit");

        // 5m.9: Failed fullscreen clear fallback: when default_sprite_material() has a ShaderData with missing/null
        // GPU programs (so clear_sprite_mask_bits cannot actually emit a draw), evicting a >4-mask union slot MUST
        // NOT falsely report success and MUST fall back to geometry-redraw clearing with zero stale bit leakage.
        {
            render::Material* def_mat = render::default_sprite_material();
            render::Shader* saved_shader = def_mat->shader;

            auto* broken_sh = new render::Shader();
            broken_sh->name = "Test/NullPrograms";
            auto sd = std::make_shared<render::ShaderData>();
            sd->name = broken_sh->name;
            sd->ok = true;
            render::SubShader sub;
            render::ShaderPass pass;
            render::ProgramVariant empty_vs, empty_ps;
            empty_vs.materialized = true;  // program == nullptr -> cannot draw
            empty_ps.materialized = true;  // program == nullptr -> cannot draw
            pass.vs.variants.push_back(std::move(empty_vs));
            pass.ps.variants.push_back(std::move(empty_ps));
            sub.passes.push_back(std::move(pass));
            sd->subshaders.push_back(std::move(sub));
            broken_sh->data = std::move(sd);

            def_mat->shader = broken_sh;
            run_union_eviction(
                ">4 SpriteMask ranges: failed fullscreen clear (null shader programs) falls back to geometry clear cleanly");

            def_mat->shader = saved_shader;
            retire_object(broken_sh);
            flush_graveyard();
        }

        // 5m.10: Cached tinted SpriteShapeRenderer with transient vertex ring rollover during dynamic mask draw.
        // The SpriteShapeRenderer uses a prepared cached mesh + non-white constant color (upload_transient_constant_color).
        // Materializing its 6th mask range submits >4 MiB of uncached transient mask vertices, forcing g_ring[0] to
        // replace its underlying GPU buffer; mask materialization must happen BEFORE constant-color upload so col_buf
        // is never left dangling.
        {
            SceneScope sc;
            // Dense uncached mask sprite: 30,000 vertices (~600 KiB transient VB per draw) with 2 real triangles covering strip 5.
            // Setting simplified_quad forces draw_sprite_mask onto the canonical transient upload path.
            auto* heavy_sp = new render::Sprite();
            heavy_sp->rect = {0, 0, 1.25f, 10.0f};
            heavy_sp->pixels_per_unit = 1.0f;
            heavy_sp->pivot_norm = {0.5f, 0.5f};
            heavy_sp->positions.resize(30000, {0.0f, 0.0f, 0.0f});
            heavy_sp->positions[0] = {-0.625f, -5.0f, 0.0f};
            heavy_sp->positions[1] = {-0.625f, 5.0f, 0.0f};
            heavy_sp->positions[2] = {0.625f, 5.0f, 0.0f};
            heavy_sp->positions[3] = {0.625f, -5.0f, 0.0f};
            heavy_sp->uvs.resize(30000, {0.5f, 0.5f});
            heavy_sp->indices = {0, 1, 2, 0, 2, 3};
            heavy_sp->recompute_bounds();
            heavy_sp->simplified_quad = std::make_unique<render::Sprite::SimpleQuad>();

            // Ranges 0..4 (strips 0..4) + range 5 (8 heavy masks on strip 5 -> 8 * 600 KiB = 4.8 MiB > 4 MiB ring!).
            for (int k = 0; k < 5; ++k) make_strip_mask(sc, k, mat_mask, k * 10, k * 10 + 10);
            for (int m = 0; m < 8; ++m) {
                GameObject* hm = make_left_mask_go(sc, heavy_sp, mat_mask, true, kLayerDefault, 50, kLayerDefault, 60);
                hm->transform()->local_position = {strip_world_x(5), 0.0f, 5.0f};
            }

            // First masked drawable at order 5 (range 0) gets pre-warmed; the SpriteShapeRenderer at order 55
            // (range 5) triggers mid-scene materialization & ring rollover inside draw_sprite_shape_renderer!
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 5, 1);
            GameObject* shape_go = make_shape_go(sc, kPalette[4], mat_trans, 5.0f, kLayerDefault, 55, 1);
            render::SpriteShapeRenderer* ss = nullptr;
            for (Component* c : shape_go->components)
                if (c && c->class_id == ClassID::SpriteShapeRenderer) ss = static_cast<render::SpriteShapeRenderer*>(c);
            ss->prepared = true;  // enters cached geometry_pool + upload_transient_constant_color path
            // Pre-populate static geometry_pool VB/IB before sampling buffers_created so the delta proves
            // strictly transient vertex ring replacement (not initial geometry_pool page creation).
            gfx::Buffer *pre_vb = nullptr, *pre_ib = nullptr;
            uint32_t pre_vb_off = 0, pre_ib_off = 0;
            const bool shape_cached = ss->ensure_gpu_geometry(pre_vb, pre_vb_off, pre_ib, pre_ib_off);

            const uint64_t bufs_before = gfx::counters().buffers_created;
            render::render_camera_scene(cam);
            const bool rolled_over = gfx::counters().buffers_created > bufs_before;
            bool ok = true;
            for (int k = 0; k < 8; ++k) {
                uint8_t s[4] = {};
                if (!read_rt_px(rt, strip_px_x(k), 32, s)) {
                    ok = false;
                    break;
                }
                const bool want = (k == 0) ? is_red(s) : (k == 5 ? matches_color(s, kPalette[4]) : is_bg(s));
                if (!want) ok = false;
            }
            expect(shape_cached && ok && rolled_over,
                   ">4 SpriteMask ranges: cached tinted SpriteShapeRenderer survives transient ring rollover during dynamic mask draw");
            retire_object(heavy_sp);
            flush_graveyard();
        }

        // 5m.11: Successful fullscreen clear via clear_sprite_mask_bits when default_sprite_material() has a working
        // shader: evicting a 5-range union slot uses 1 fullscreen quad clear (15 draws total) instead of 5 mask redraws (19 draws).
        {
            render::Material* def_mat = render::default_sprite_material();
            render::Shader* saved_shader = def_mat->shader;
            def_mat->shader = mat_trans->shader;
            const uint64_t draws_before = gfx::counters().draws;
            run_union_eviction(
                ">4 SpriteMask ranges: successful fullscreen clear evicts 5-range union with zero stale pixels");
            const uint64_t draws_delta = gfx::counters().draws - draws_before;
            // Expected draws: 5 union writes + 1 sprite + 3*(1 mask + 1 sprite) + 1 fullscreen clear + 1 mask + 1 sprite = 15.
            expect(draws_delta == 15,
                   ">4 SpriteMask ranges: working default_sprite_material uses 1 fullscreen quad clear (15 draws, not 19)");
            def_mat->shader = saved_shader;
        }

        retire_object(strip_sp);
        flush_graveyard();
    }

    // 6. One-submesh renderer with multiple materials in different queues must draw material 0
    //    exactly once (extra material slots beyond submesh_count must not enqueue duplicate draws).
    {
        SceneScope sc;
        auto* mesh1 = new render::Mesh();
        const Vector3 pos[4] = {{-2, -2, 0}, {-2, 2, 0}, {2, 2, 0}, {2, -2, 0}};
        const Vector2 uv[4] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
        const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
        mesh1->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4);
        mesh1->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4);
        mesh1->set_submesh_count(1);
        mesh1->set_indices(0, 0, idx, 6, true, 0);
        mesh1->center = {0, 0, 0};
        mesh1->extents = {2, 2, 0.1f};

        auto* go = new GameObject();
        auto* tr = new Transform();
        tr->local_position = {0, 0, 5.0f};
        go->add_component(tr);
        auto* mf = new render::MeshFilter();
        mf->shared_mesh = mesh1;
        go->add_component(mf);
        auto* mr = new render::MeshRenderer();
        // Material 0 opaque (queue 2000), extra unused material 1 transparent (queue 3000).
        mr->set_shared_material(0, mat_opaque);
        mr->set_shared_material(1, mat_trans);
        go->add_component(mr);
        go->set_active_self(true);
        sc.track(go);

        for (int pass = 0; pass < 2; ++pass) {
            const uint64_t draws_before = gfx::counters().draws;
            render::render_camera_scene(cam);
            const uint64_t draws_delta = gfx::counters().draws - draws_before;
            expect(draws_delta == 1,
                   pass == 0 ? "1-submesh renderer with 2 queues (cold cull): material 0 drawn exactly once"
                             : "1-submesh renderer with 2 queues (warm cull): material 0 drawn exactly once");
        }
        retire_object(mesh1);
        flush_graveyard();
    }

    // 7. SortingGroup atomic sorting (single groups, internal child order, mixed renderers, group world-distance
    //    tie-breaking, nested SortingGroups with sortAtRoot false vs true, disabled SortingGroup, runtime reorder).
    {
        auto make_sg_go = [&](SceneScope& sc, int32_t layer_id, int32_t order, bool sort_at_root = false,
                              Transform* parent = nullptr, float z = 5.0f, render::SortingGroup** out_sg = nullptr) {
            auto* go = new GameObject();
            auto* tr = new Transform();
            go->add_component(tr);
            if (parent) tr->set_parent(parent, false);
            tr->local_position = {0.0f, 0.0f, z};
            auto* sg = new render::SortingGroup();
            sg->sorting_layer_id = layer_id;
            sg->sorting_order = order;
            sg->sort_at_root = sort_at_root;
            go->add_component(sg);
            go->set_active_self(true);
            if (out_sg) *out_sg = sg;
            return sc.track(go);
        };

        // 7a. Two overlapping SortingGroups with interleaved child sortingOrders render atomically:
        //     GroupA (order=1) has child A_lo (order=0, red) and A_hi (order=100, blue).
        //     GroupB (order=2) has child B_lo (order=5, green) and B_hi (order=10, yellow).
        //     Without SortingGroup, A_hi (100) would draw last (blue on top).
        //     With SortingGroup, all of GroupA draws before all of GroupB, and inside GroupB B_hi (10) draws over B_lo (5)!
        {
            SceneScope sc;
            GameObject* grp_a = make_sg_go(sc, kLayerDefault, 1);
            GameObject* grp_b = make_sg_go(sc, kLayerDefault, 2);
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 5.0f, kLayerDefault, 100, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 5, 0, grp_b->transform());
            make_sprite_go(sc, full_sp, Color{1.0f, 1.0f, 0.0f, 1.0f}, mat_trans, 5.0f, kLayerDefault, 10, 0,
                           grp_b->transform());
            uint8_t px[4] = {};
            expect(render_and_sample(cam, rt, px) && is_rgb(px, 255, 255, 0),
                   "SortingGroup: overlapping groups render atomically (GroupB child 10 over GroupA child 100)");

            // Verify internal order inside GroupB: raise B_lo to order 20 so green draws on top of yellow, still over GroupA.
            for (Transform* ch : grp_b->transform()->children) {
                for (Component* c : ch->game_object->components) {
                    if (c->class_id == ClassID::SpriteRenderer) {
                        auto* sr = static_cast<render::SpriteRenderer*>(c);
                        if (sr->sorting_order == 5) sr->sorting_order = 20;
                    }
                }
            }
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "SortingGroup: children sort internally inside their group (B child 20 over B child 10)");
        }

        // 7b. Group sortingLayerID beats ungrouped renderer and lower-layer group even with lower child sortingOrder.
        {
            SceneScope sc;
            GameObject* grp_fg = make_sg_go(sc, kLayerFg, 0);
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerBg, -50, 0, grp_fg->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerMid, 999, 0);  // ungrouped on Mid:999
            uint8_t px[4] = {};
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "SortingGroup: Fg:0 group with Bg:-50 child draws over ungrouped Mid:999 sprite");
        }

        // 7c. Two SortingGroups tying on (sortingLayer, sortingOrder) tie-break by group world-position distance
        //     back-to-front, even when their children have inverted world Z positions.
        {
            SceneScope sc;
            // GroupFar at z=8 (farther from cam at z=-10), child at world z=1 (closer!).
            // GroupNear at z=2 (closer to cam), child at world z=9 (farther!).
            // GroupNear must draw AFTER GroupFar (green on top of red).
            GameObject* grp_far = make_sg_go(sc, kLayerDefault, 5, false, nullptr, 8.0f);
            GameObject* grp_near = make_sg_go(sc, kLayerDefault, 5, false, nullptr, 2.0f);
            make_sprite_go(sc, full_sp, kRed, mat_trans, -7.0f, kLayerDefault, 0, 0, grp_far->transform());   // world z=1
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 7.0f, kLayerDefault, 0, 0, grp_near->transform()); // world z=9
            uint8_t px[4] = {};
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "SortingGroup: tied groups break ties by group world distance back-to-front");
        }

        // 7d. Nested SortingGroup: sortAtRoot=false stays atomic inside parent group; sortAtRoot=true detaches to root.
        {
            SceneScope sc;
            render::SortingGroup* inner_sg = nullptr;
            GameObject* outer = make_sg_go(sc, kLayerDefault, 1);
            GameObject* inner = make_sg_go(sc, kLayerDefault, 50, false, outer->transform(), 0.0f, &inner_sg);
            GameObject* other = make_sg_go(sc, kLayerDefault, 10);
            // Outer(order=1) contains Inner(order=50, sortAtRoot=false) -> green sprite.
            // Other(order=10) contains red sprite.
            // While inner.sortAtRoot == false, Outer(1) < Other(10), so Other's red draws on top!
            make_sprite_go(sc, full_sp, kGreen, mat_trans, 5.0f, kLayerDefault, 0, 0, inner->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, other->transform());
            uint8_t px[4] = {};
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "SortingGroup nested (sortAtRoot=false): inner(50) stays inside outer(1) behind other(10)");

            // Flip inner.sortAtRoot = true: inner detaches to root at order=50 > other(10), so green draws on top!
            inner_sg->sort_at_root = true;
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "SortingGroup nested (sortAtRoot=true): inner(50) detaches to root in front of other(10)");

            // Grandchild group (sortAtRoot=false, order=1) under inner(sortAtRoot=true, order=50) stays inside inner(50),
            // so it still draws in front of other(10) (blue on top).
            GameObject* grandchild = make_sg_go(sc, kLayerDefault, 1, false, inner->transform());
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 5.0f, kLayerDefault, 0, 0, grandchild->transform());
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "SortingGroup grandchild (sortAtRoot=false) under sortAtRoot=true group sorts inside it");
        }

        // 7e. Disabled SortingGroup stops grouping its children AND stops scoping SpriteMasks.
        {
            SceneScope sc;
            render::SortingGroup* sg_a = nullptr;
            GameObject* grp_a = make_sg_go(sc, kLayerDefault, 1, false, nullptr, 5.0f, &sg_a);
            GameObject* grp_b = make_sg_go(sc, kLayerDefault, 2);
            // GroupA(1) holds child at order=100 (blue). GroupB(2) holds child at order=5 (red).
            make_sprite_go(sc, full_sp, kBlue, mat_trans, 5.0f, kLayerDefault, 100, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 5, 0, grp_b->transform());
            uint8_t px[4] = {};
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "SortingGroup enabled: GroupA(1) child(100) stays behind GroupB(2)");

            // Disable GroupA: its child (order=100) is now ungrouped at root, so 100 > GroupB(2) -> blue on top!
            sg_a->enabled = false;
            expect(render_and_sample(cam, rt, px) && is_blue(px),
                   "SortingGroup disabled: child(100) ungroups to root and draws over GroupB(2)");
        }
        {
            // Disabled SortingGroup also stops isolating SpriteMask: mask inside disabled GroupA masks ungrouped sprite.
            SceneScope sc;
            render::SortingGroup* sg_a = nullptr;
            GameObject* grp_a = make_sg_go(sc, kLayerDefault, 0, false, nullptr, 5.0f, &sg_a);
            make_left_mask_go(sc, half_sp, mat_mask, false, 0, 0, 0, 0, grp_a->transform());
            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 1);  // ungrouped VisibleInsideMask
            expect(render_and_sample_lr(cam, rt, left, right) && is_bg(left) && is_bg(right),
                   "SortingGroup enabled: mask inside GroupA isolates from ungrouped VisibleInsideMask sprite");
            sg_a->enabled = false;
            expect(render_and_sample_lr(cam, rt, left, right) && is_red(left) && is_bg(right),
                   "SortingGroup disabled: mask falls through to root and masks ungrouped VisibleInsideMask sprite");
        }

        // 7f. Runtime SortingGroup.sortingOrder mutation via icall dynamically reorders on the next pass (warm cache).
        {
            auto sg_set_order = reinterpret_cast<void (*)(intptr_t, int32_t)>(
                icalls::registered_for_test("UnityEngine.Rendering.SortingGroup::set_sortingOrder_Injected(System.IntPtr,System.Int32)"));
            expect(sg_set_order != nullptr, "SortingGroup.set_sortingOrder_Injected icall registered");
            if (sg_set_order) {
                SceneScope sc;
                render::SortingGroup *sg_a = nullptr, *sg_b = nullptr;
                GameObject* grp_a = make_sg_go(sc, kLayerDefault, 1, false, nullptr, 5.0f, &sg_a);
                GameObject* grp_b = make_sg_go(sc, kLayerDefault, 10, false, nullptr, 5.0f, &sg_b);
                make_sprite_go(sc, full_sp, kBlue, mat_trans, 5.0f, kLayerDefault, 50, 0, grp_a->transform());
                make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, grp_b->transform());
                uint8_t px[4] = {};
                expect(render_and_sample(cam, rt, px) && is_red(px),
                       "SortingGroup runtime reorder (before): GroupB(10) draws over GroupA(1)");
                sg_set_order(reinterpret_cast<intptr_t>(sg_a), 20);
                expect(render_and_sample(cam, rt, px) && is_blue(px),
                       "SortingGroup runtime reorder (after set_sortingOrder=20): GroupA(20) draws over GroupB(10)");
            }
        }

        // 7g. Mixed renderer types (SpriteRenderer + transparent MeshRenderer) inside a SortingGroup sort atomically.
        {
            SceneScope sc;
            auto* quad_mesh = new render::Mesh();
            const Vector3 pos[4] = {{-5, -5, 0}, {-5, 5, 0}, {5, 5, 0}, {5, -5, 0}};
            const Vector2 uv[4] = {{0, 0}, {0, 1}, {1, 1}, {1, 0}};
            const uint8_t col_green[16] = {0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255};
            const uint32_t idx[6] = {0, 1, 2, 0, 2, 3};
            quad_mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 4);
            quad_mesh->set_channel(3, gfx::AttribFormat::UNorm8, 4, col_green, 4);
            quad_mesh->set_channel(4, gfx::AttribFormat::Float32, 2, reinterpret_cast<const uint8_t*>(uv), 4);
            quad_mesh->set_submesh_count(1);
            quad_mesh->set_indices(0, 0, idx, 6, true, 0);
            quad_mesh->center = {0, 0, 0};
            quad_mesh->extents = {5, 5, 0.1f};

            // GroupA(order=1) has transparent MeshRenderer (order=100, green).
            // GroupB(order=2) has SpriteRenderer (order=0, red).
            // GroupB(2) draws AFTER GroupA(1) -> red on top, despite MeshRenderer having sortingOrder=100.
            GameObject* grp_a = make_sg_go(sc, kLayerDefault, 1);
            GameObject* grp_b = make_sg_go(sc, kLayerDefault, 2);
            auto* mgo = new GameObject();
            auto* mtr = new Transform();
            mgo->add_component(mtr);
            mtr->set_parent(grp_a->transform(), false);
            mtr->local_position = {0, 0, 0};
            auto* mf = new render::MeshFilter();
            mf->shared_mesh = quad_mesh;
            mgo->add_component(mf);
            auto* mr = new render::MeshRenderer();
            mr->set_shared_material(0, mat_trans);
            mr->sorting_layer_id = kLayerDefault;
            mr->sorting_order = 100;
            mgo->add_component(mr);
            mgo->set_active_self(true);
            sc.track(mgo);

            make_sprite_go(sc, full_sp, kRed, mat_trans, 5.0f, kLayerDefault, 0, 0, grp_b->transform());
            uint8_t px[4] = {};
            expect(render_and_sample(cam, rt, px) && is_red(px),
                   "SortingGroup mixed renderers: transparent MeshRenderer(100) in GroupA(1) stays behind SpriteRenderer(0) in GroupB(2)");

            // Raise GroupA above GroupB: now MeshRenderer(100, green) in GroupA draws over GroupB(red).
            for (Component* c : grp_a->components)
                if (c->class_id == ClassID::SortingGroup) static_cast<render::SortingGroup*>(c)->sorting_order = 5;
            expect(render_and_sample(cam, rt, px) && is_green(px),
                   "SortingGroup mixed renderers: raising GroupA(5) moves transparent MeshRenderer over GroupB(2)");

            retire_object(quad_mesh);
            flush_graveyard();
        }
    }

    // Clean up persistent test objects.
    player::destroy_immediate(cam->game_object);
    flush_graveyard();

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

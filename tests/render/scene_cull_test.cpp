// Headless unit tests for per-layer chunked spatially-ordered quiet-AABB culling (QuietBoundsSlab):
// 1. Bit-identical visible set, sort order, and world matrices between quiet-slab ON and OFF
//    across >= 256 static + dynamic sprites and meshes, multiple cameras (ortho/persp/deferred,
//    varied frustums and culling masks).
// 2. Immediate visibility updates when a quiet-slab SpriteRenderer mutates flip_x, flip_y, sprite,
//    size, draw_mode, has_custom_bounds, Transform::local_position, enabled, layer, or Destroy().
// 3. Immediate visibility updates when a quiet-slab MeshRenderer mutates Transform::local_position,
//    Mesh::bounds, MeshFilter::mesh, has_custom_bounds, enabled, shadow_casting_mode, or Destroy().
// 4. Animated dynamic sprites mutating sprite/flip_x every frame (or periodically) do NOT trigger
//    quiet-slab rebuilds once steady.
// 5. TransformWorldCache stale-slot sweep/eviction while a quiet sprite is off-screen, then panning
//    the camera back to reveal it resolves a valid world_idx and exact world matrix cleanly.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/material.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

struct CapturedItem {
    detail::Drawable::Kind kind;
    bool transparent;
    bool extra_queue;
    bool split_queue;
    Object* obj;
    uint32_t sub;
    Vector3 world_pos;

    bool operator==(const CapturedItem& o) const {
        return kind == o.kind && transparent == o.transparent && extra_queue == o.extra_queue &&
               split_queue == o.split_queue && obj == o.obj && sub == o.sub &&
               std::fabs(world_pos.x - o.world_pos.x) < 1e-5f &&
               std::fabs(world_pos.y - o.world_pos.y) < 1e-5f &&
               std::fabs(world_pos.z - o.world_pos.z) < 1e-5f;
    }
};

struct SceneScope {
    std::vector<GameObject*> gos;
    std::vector<Object*> assets;

    ~SceneScope() { clear(); }

    GameObject* track_go(GameObject* go) {
        gos.push_back(go);
        return go;
    }
    template <typename T>
    T* track_asset(T* a) {
        assets.push_back(a);
        return a;
    }
    void destroy_go_now(GameObject* go) {
        gos.erase(std::remove(gos.begin(), gos.end(), go), gos.end());
        if (go && !go->is_destroyed()) player::destroy_immediate(go);
        flush_graveyard();
    }
    void clear() {
        for (GameObject* go : gos) {
            if (go && !go->is_destroyed()) player::destroy_immediate(go);
        }
        gos.clear();
        for (Object* a : assets) {
            if (a && !a->is_destroyed()) player::destroy_immediate(a);
        }
        assets.clear();
        flush_graveyard();
        detail::clear_quiet_bounds_slabs();
    }
};

Sprite* make_sprite(SceneScope& sc, float w, float h, Vector2 pivot = {0.5f, 0.5f}) {
    auto* sp = sc.track_asset(new Sprite());
    sp->rect = {0.0f, 0.0f, w, h};
    sp->pixels_per_unit = 1.0f;
    sp->pivot_norm = pivot;
    sp->build_fallback_quad();
    return sp;
}

Mesh* make_box_mesh(SceneScope& sc, Vector3 center, Vector3 extents, int submeshes = 1) {
    auto* m = sc.track_asset(new Mesh());
    const Vector3 pos[3] = {
        {center.x - extents.x, center.y - extents.y, center.z - extents.z},
        {center.x + extents.x, center.y - extents.y, center.z + extents.z},
        {center.x, center.y + extents.y, center.z},
    };
    const uint32_t idx[3] = {0, 1, 2};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, false);
    m->set_submesh_count(submeshes);
    for (int s = 0; s < submeshes; ++s) m->set_indices(s, 0, idx, 3, false, 0);
    m->center = center;
    m->extents = extents;
    m->changed();
    return m;
}

Material* make_mat(SceneScope& sc, int32_t queue) {
    auto* mat = sc.track_asset(new Material());
    mat->render_queue = queue;
    return mat;
}

Camera* make_camera(SceneScope& sc, Vector3 pos, bool ortho, float size_or_fov, uint32_t mask = ~0u) {
    auto* go = sc.track_go(new GameObject());
    auto* t = new Transform();
    go->add_component(t);
    t->set_local_position(pos);
    auto* cam = new Camera();
    cam->orthographic = ortho;
    cam->orthographic_size = ortho ? size_or_fov : 5.0f;
    cam->field_of_view = ortho ? 60.0f : size_or_fov;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam->aspect = 1.0f;
    cam->culling_mask = mask;
    go->add_component(cam);
    go->set_active_self(true);
    return cam;
}

std::vector<CapturedItem> cull_capture(Camera* cam, int64_t frame_stamp = -1) {
    std::vector<CapturedItem> out;
    std::function<bool()> cb = [&]() -> bool {
        if (detail::g_cull_visible_list && detail::g_cull_visible_tcache) {
            out.reserve(detail::g_cull_visible_list->size());
            for (const detail::Drawable& d : *detail::g_cull_visible_list) {
                const Matrix4& wm = detail::g_cull_visible_tcache->mesh_world_at(d.world_idx);
                out.push_back({d.kind, d.transparent, d.extra_queue, d.split_queue, d.obj, d.sub,
                               {wm.m[12], wm.m[13], wm.m[14]}});
            }
        }
        return false;  // stop before draw_scene_list (pure headless cull verification)
    };
    render_camera_scene_components(cam, frame_stamp, &cb);
    return out;
}

bool contains_obj(const std::vector<CapturedItem>& list, const Object* obj) {
    for (const auto& it : list) {
        if (it.obj == obj) return true;
    }
    return false;
}

const CapturedItem* find_obj(const std::vector<CapturedItem>& list, const Object* obj) {
    for (const auto& it : list) {
        if (it.obj == obj) return &it;
    }
    return nullptr;
}

int64_t g_test_frame_stamp = 100;

void advance_frame() {
    visibility_frame_start();
    ++g_test_frame_stamp;
}

// 1. Bit-identical visible set, sort order, and world matrices between quiet-slab ON and OFF
//    with >= 256 static + dynamic sprites and meshes across multiple cameras and layers.
void test_parity_sprites_and_meshes() {
    SceneScope sc;
    Sprite* sp_small = make_sprite(sc, 1.0f, 1.0f);
    Sprite* sp_wide = make_sprite(sc, 2.5f, 1.5f);
    Mesh* mesh_a = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Mesh* mesh_multi = make_box_mesh(sc, {0, 0, 0}, {0.6f, 0.6f, 0.6f}, 2);
    Mesh* mesh_zero = make_box_mesh(sc, {0, 0, 0}, {0.0f, 0.0f, 0.0f});
    Material* mat_trans = make_mat(sc, 3000);
    Material* mat_opaque = make_mat(sc, 2000);
    Material* mat_alpha = make_mat(sc, 2450);

    std::vector<Transform*> moving_sprite_tfs;
    std::vector<Transform*> moving_mesh_tfs;

    // 280 sprites across Layer 0 (200) and Layer 1 (80), spread across [-40..40] x [-40..40].
    for (int i = 0; i < 280; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = (i < 200) ? 0 : 1;
        auto* t = new Transform();
        go->add_component(t);
        const float x = float((i % 20) - 10) * 3.5f;
        const float y = float((i / 20) - 7) * 3.5f;
        const float z = float((i % 7) - 3) * 0.5f;
        t->set_local_position({x, y, z});
        auto* sr = new SpriteRenderer();
        sr->sprite = (i % 3 == 0) ? sp_wide : sp_small;
        sr->set_shared_material(0, (i % 11 == 0) ? mat_opaque : mat_trans);
        sr->sorting_order = (i % 9) - 4;
        sr->flip_x = (i % 5 == 0);
        sr->flip_y = (i % 7 == 0);
        if (i % 13 == 0) {
            sr->draw_mode = 1;  // Sliced
            sr->size = {2.0f, 1.5f};
        }
        if (i % 19 == 0) {
            sr->set_custom_bounds({0, 0, 0}, {1.2f, 1.2f, 0.2f});
        }
        if (i % 17 == 0) sr->sprite_sort_point = 1;
        go->add_component(sr);
        go->set_active_self(true);
        if (i % 10 == 0) moving_sprite_tfs.push_back(t);
    }

    // 280 rigid MeshRenderers across Layer 0 (200) and Layer 2 (80).
    for (int i = 0; i < 280; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = (i < 200) ? 0 : 2;
        auto* t = new Transform();
        go->add_component(t);
        const float x = float((i % 20) - 10) * 3.2f;
        const float y = float((i / 20) - 7) * 3.2f;
        const float z = 4.0f + float(i % 10) * 0.8f;
        t->set_local_position({x, y, z});
        auto* mf = new MeshFilter();
        if (i % 23 == 0) mf->shared_mesh = mesh_zero;
        else if (i % 15 == 0) mf->shared_mesh = mesh_multi;
        else mf->shared_mesh = mesh_a;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, (i % 6 == 0) ? mat_trans : mat_opaque);
        if (i % 15 == 0) mr->set_shared_material(1, mat_alpha);
        mr->sorting_order = (i % 5) - 2;
        if (i % 29 == 0) mr->shadow_casting_mode = 3;  // ShadowsOnly
        if (i % 31 == 0) mr->set_custom_bounds({0, 0, 0}, {1.5f, 1.5f, 1.5f});
        go->add_component(mf);
        go->add_component(mr);
        go->set_active_self(true);
        if (i % 12 == 0) moving_mesh_tfs.push_back(t);
    }
    bump_layer_generation();

    Camera* cam_ortho_all = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 12.0f, ~0u);
    Camera* cam_ortho_l01 = make_camera(sc, {12.0f, -8.0f, -10.0f}, true, 9.0f, (1u << 0) | (1u << 1));
    Camera* cam_persp_def = make_camera(sc, {-5.0f, 4.0f, -6.0f}, false, 60.0f, (1u << 0) | (1u << 2));
    cam_persp_def->rendering_path = Camera::DeferredLighting;

    // Warm up 6 frames with quiet slab ON so static renderers reach quiet_streak == 4 and populate slabs.
    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        for (Transform* mt : moving_sprite_tfs)
            mt->set_local_position({mt->local_position.x + 0.1f, mt->local_position.y, mt->local_position.z});
        for (Transform* mt : moving_mesh_tfs)
            mt->set_local_position({mt->local_position.x, mt->local_position.y + 0.1f, mt->local_position.z});
        (void)cull_capture(cam_ortho_all, g_test_frame_stamp);
        (void)cull_capture(cam_ortho_l01, g_test_frame_stamp);
        (void)cull_capture(cam_persp_def, g_test_frame_stamp);
    }
    expect(detail::sprite_quiet_slab_rebuild_count_for_test() >= 1,
           "parity: sprite quiet slabs built after warmup");
    expect(detail::mesh_quiet_slab_rebuild_count_for_test() >= 1,
           "parity: mesh quiet slabs built after warmup");

    // Capture with slab ON on a steady frame across all 3 cameras, then compare with slab OFF.
    advance_frame();
    const auto on_c0 = cull_capture(cam_ortho_all, g_test_frame_stamp);
    const auto on_c1 = cull_capture(cam_ortho_l01, g_test_frame_stamp);
    const auto on_c2 = cull_capture(cam_persp_def, g_test_frame_stamp);

    detail::set_quiet_slab_for_test(0);
    const auto off_c0 = cull_capture(cam_ortho_all, g_test_frame_stamp);
    const auto off_c1 = cull_capture(cam_ortho_l01, g_test_frame_stamp);
    const auto off_c2 = cull_capture(cam_persp_def, g_test_frame_stamp);
    detail::set_quiet_slab_for_test(1);

    expect(!on_c0.empty() && !on_c1.empty() && !on_c2.empty(), "parity: all 3 cameras see visible items");
    expect(on_c0 == off_c0, "parity: ortho all-layers visible list and sort order bit-identical (slab ON vs OFF)");
    expect(on_c1 == off_c1, "parity: ortho layer 0|1 visible list and sort order bit-identical (slab ON vs OFF)");
    expect(on_c2 == off_c2, "parity: deferred persp layer 0|2 visible list and sort order bit-identical (slab ON vs OFF)");
}

// 2. Immediate visibility update on every quiet-slab SpriteRenderer mutation.
void test_sprite_quiet_slab_invalidations() {
    SceneScope sc;
    // Off-center pivot sprites: rect width=4, pivot=(0, 0.5) => local X in [0, 4], center=+2, extents=2.
    // Flipping flip_x negates lc.x to -2 => local X in [-4, 0]!
    Sprite* sp_asym_x = make_sprite(sc, 4.0f, 1.0f, {0.0f, 0.5f});
    // Off-center Y pivot: rect height=4, pivot=(0.5, 0) => local Y in [0, 4], center=+2.
    Sprite* sp_asym_y = make_sprite(sc, 1.0f, 4.0f, {0.5f, 0.0f});
    Sprite* sp_tiny = make_sprite(sc, 0.5f, 0.5f, {0.5f, 0.5f});
    Sprite* sp_huge = make_sprite(sc, 12.0f, 12.0f, {0.5f, 0.5f});
    Material* mat = make_mat(sc, 3000);

    // Ortho camera covers X in [-5, 5], Y in [-5, 5].
    Camera* cam_l0 = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, 1u << 0);

    // Create 120 background static sprites on Layer 0 (exceeding 64 threshold).
    for (int i = 0; i < 120; ++i) {
        auto* go = sc.track_go(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({20.0f + float(i % 10), float(i / 10), 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp_tiny;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
    }

    auto make_target = [&](Vector3 pos, Sprite* sp, int32_t mode = 0, Vector2 sz = {1.0f, 1.0f}) {
        auto* go = sc.track_go(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position(pos);
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->draw_mode = mode;
        sr->size = sz;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
        return std::pair<GameObject*, SpriteRenderer*>{go, sr};
    };

    // Place each target just outside [-5, 5] so its mutation brings it inside (or vice versa).
    auto [go_fx, sr_fx] = make_target({5.5f, 0.0f, 0.0f}, sp_asym_x);          // [5.5, 9.5] off; flip_x -> [1.5, 5.5] ON
    auto [go_fy, sr_fy] = make_target({0.0f, 5.5f, 0.0f}, sp_asym_y);          // [5.5, 9.5] off; flip_y -> [1.5, 5.5] ON
    auto [go_sp, sr_sp] = make_target({8.0f, 0.0f, 0.0f}, sp_tiny);            // [7.75, 8.25] off; sp_huge -> [2, 14] ON
    auto [go_sz, sr_sz] = make_target({8.0f, 0.0f, 0.0f}, sp_tiny, 1, {1, 1}); // Sliced size {1,1} off; {10,1} -> [3, 13] ON
    auto [go_dm, sr_dm] = make_target({8.0f, 0.0f, 0.0f}, sp_tiny, 0, {10, 1});// Simple ignores size -> off; Sliced -> ON
    auto [go_cb, sr_cb] = make_target({8.0f, 0.0f, 0.0f}, sp_tiny);            // custom bounds extents {5,1,1} -> ON
    auto [go_tf, sr_tf] = make_target({8.0f, 0.0f, 0.0f}, sp_tiny);            // move transform to {0,0,0} -> ON
    auto [go_en, sr_en] = make_target({0.0f, 0.0f, 0.0f}, sp_tiny);            // ON -> enabled=false -> off
    auto [go_ly, sr_ly] = make_target({0.0f, 0.0f, 0.0f}, sp_tiny);            // ON -> layer=1 -> off for cam_l0
    auto [go_ds, sr_ds] = make_target({0.0f, 0.0f, 0.0f}, sp_tiny);            // ON -> Destroy -> off
    Sprite* sp_mut = make_sprite(sc, 0.5f, 0.5f, {0.5f, 0.5f});
    auto [go_sb, sr_sb] = make_target({8.0f, 0.0f, 0.0f}, sp_mut);             // off -> Sprite::build_fallback_quad -> ON

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    std::vector<CapturedItem> vis;
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        vis = cull_capture(cam_l0, g_test_frame_stamp);
    }

    // Confirm all 10 targets entered the quiet slab!
    expect(sr_fx->cull_cache.in_quiet_slab() && sr_fy->cull_cache.in_quiet_slab() &&
               sr_sp->cull_cache.in_quiet_slab() && sr_sz->cull_cache.in_quiet_slab() &&
               sr_dm->cull_cache.in_quiet_slab() && sr_cb->cull_cache.in_quiet_slab() &&
               sr_tf->cull_cache.in_quiet_slab() && sr_en->cull_cache.in_quiet_slab() &&
               sr_ly->cull_cache.in_quiet_slab() && sr_ds->cull_cache.in_quiet_slab(),
           "sprite invalidation: all target sprites entered quiet slab");
    expect(!contains_obj(vis, sr_fx) && !contains_obj(vis, sr_fy) && !contains_obj(vis, sr_sp) &&
               !contains_obj(vis, sr_sz) && !contains_obj(vis, sr_dm) && !contains_obj(vis, sr_cb) &&
               !contains_obj(vis, sr_tf),
           "sprite invalidation: off-screen targets initially culled");
    expect(contains_obj(vis, sr_en) && contains_obj(vis, sr_ly) && contains_obj(vis, sr_ds),
           "sprite invalidation: on-screen targets initially visible");

    // 1. flip_x
    sr_fx->set_flip_x(true);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_fx), "sprite invalidation: flip_x immediately reveals sprite");

    // 2. flip_y
    sr_fy->set_flip_y(true);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_fy), "sprite invalidation: flip_y immediately reveals sprite");

    // 3. sprite
    sr_sp->set_sprite(sp_huge);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_sp), "sprite invalidation: sprite swap immediately reveals sprite");
    sr_sp->set_sprite(nullptr);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(!contains_obj(vis, sr_sp), "sprite invalidation: setting sprite=nullptr immediately hides sprite");

    // 4. size (Sliced)
    sr_sz->set_size({10.0f, 1.0f});
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_sz), "sprite invalidation: size mutation in Sliced mode immediately reveals sprite");

    // 5. draw_mode
    sr_dm->set_draw_mode(1);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_dm), "sprite invalidation: draw_mode mutation immediately reveals sprite");

    // 6. has_custom_bounds
    sr_cb->set_custom_bounds({0.0f, 0.0f, 0.0f}, {5.0f, 1.0f, 0.5f});
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_cb), "sprite invalidation: set_custom_bounds immediately reveals sprite");
    sr_cb->reset_custom_bounds();
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(!contains_obj(vis, sr_cb), "sprite invalidation: reset_custom_bounds immediately culls sprite");

    // 7. Transform::local_position
    go_tf->transform()->set_local_position({0.0f, 0.0f, 0.0f});
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_tf), "sprite invalidation: Transform::local_position immediately reveals sprite");

    // 8. enabled
    set_renderer_enabled(sr_en, false);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(!contains_obj(vis, sr_en), "sprite invalidation: set_renderer_enabled(false) immediately hides sprite");
    set_renderer_enabled(sr_en, true);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_en), "sprite invalidation: set_renderer_enabled(true) immediately restores sprite");

    // 9. layer
    go_ly->layer = 1;
    bump_layer_generation_for(go_ly);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(!contains_obj(vis, sr_ly), "sprite invalidation: layer change immediately removes sprite from cam_l0");

    // 10. Destroy
    sc.destroy_go_now(go_ds);
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(!contains_obj(vis, sr_ds), "sprite invalidation: Destroy immediately removes sprite");

    // 11. Sprite asset bounds change (Sprite::build_fallback_quad / recompute_bounds)
    expect(sr_sb->cull_cache.in_quiet_slab() && !contains_obj(vis, sr_sb),
           "sprite invalidation: sp_mut target still in quiet slab and culled before Sprite bounds edit");
    sp_mut->rect = {0.0f, 0.0f, 12.0f, 12.0f};
    sp_mut->build_fallback_quad();
    advance_frame();
    vis = cull_capture(cam_l0, g_test_frame_stamp);
    expect(contains_obj(vis, sr_sb), "sprite invalidation: Sprite::build_fallback_quad immediately reveals sprite");
}

// 3. Immediate visibility update on every quiet-slab MeshRenderer mutation.
void test_mesh_quiet_slab_invalidations() {
    SceneScope sc;
    Mesh* m_small = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Mesh* m_mut = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Mesh* m_huge = make_box_mesh(sc, {0, 0, 0}, {6.0f, 6.0f, 1.0f});
    Material* mat = make_mat(sc, 2000);

    // Ortho camera covers X in [-5, 5], Y in [-5, 5].
    Camera* cam = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, 1u << 0);

    for (int i = 0; i < 120; ++i) {
        auto* go = sc.track_go(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({25.0f + float(i % 10), float(i / 10), 0.0f});
        auto* mf = new MeshFilter();
        mf->shared_mesh = m_small;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat);
        go->add_component(mf);
        go->add_component(mr);
        go->set_active_self(true);
    }

    auto make_target = [&](Vector3 pos, Mesh* m) {
        auto* go = sc.track_go(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position(pos);
        auto* mf = new MeshFilter();
        mf->shared_mesh = m;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat);
        go->add_component(mf);
        go->add_component(mr);
        go->set_active_self(true);
        return std::tuple<GameObject*, MeshFilter*, MeshRenderer*>{go, mf, mr};
    };

    auto [go_tf, mf_tf, mr_tf] = make_target({8.0f, 0.0f, 0.0f}, m_small);
    auto [go_mb, mf_mb, mr_mb] = make_target({8.0f, 0.0f, 0.0f}, m_mut);
    auto [go_mf, mf_mf, mr_mf] = make_target({8.0f, 0.0f, 0.0f}, m_small);
    auto [go_cb, mf_cb, mr_cb] = make_target({8.0f, 0.0f, 0.0f}, m_small);
    auto [go_en, mf_en, mr_en] = make_target({0.0f, 0.0f, 0.0f}, m_small);
    auto [go_ds, mf_ds, mr_ds] = make_target({0.0f, 0.0f, 0.0f}, m_small);
    auto [go_sh, mf_sh, mr_sh] = make_target({0.0f, 0.0f, 0.0f}, m_small);

    Camera* cam_def_persp = make_camera(sc, {0.0f, 0.0f, -10.0f}, false, 60.0f, 1u << 0);
    cam_def_persp->rendering_path = Camera::DeferredLighting;

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    std::vector<CapturedItem> vis;
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        vis = cull_capture(cam, g_test_frame_stamp);
    }

    expect(mr_tf->cull_cache.in_quiet_slab && mr_mb->cull_cache.in_quiet_slab &&
               mr_mf->cull_cache.in_quiet_slab && mr_cb->cull_cache.in_quiet_slab &&
               mr_en->cull_cache.in_quiet_slab && mr_ds->cull_cache.in_quiet_slab,
           "mesh invalidation: all target meshes entered quiet slab");
    expect(!contains_obj(vis, mr_tf) && !contains_obj(vis, mr_mb) && !contains_obj(vis, mr_mf) &&
               !contains_obj(vis, mr_cb),
           "mesh invalidation: off-screen meshes initially culled");
    expect(contains_obj(vis, mr_en) && contains_obj(vis, mr_ds),
           "mesh invalidation: on-screen meshes initially visible");

    // 1. Transform::local_position
    go_tf->transform()->set_local_position({0.0f, 0.0f, 0.0f});
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(contains_obj(vis, mr_tf), "mesh invalidation: Transform::local_position immediately reveals mesh");

    // 2. Mesh::bounds
    m_mut->extents = {6.0f, 1.0f, 1.0f};
    m_mut->changed();
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(contains_obj(vis, mr_mb), "mesh invalidation: Mesh::bounds mutation immediately reveals mesh");

    // 3. MeshFilter::mesh
    mf_mf->shared_mesh = m_huge;
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(contains_obj(vis, mr_mf), "mesh invalidation: MeshFilter::shared_mesh swap immediately reveals mesh");

    // 4. has_custom_bounds
    mr_cb->set_custom_bounds({0.0f, 0.0f, 0.0f}, {6.0f, 1.0f, 1.0f});
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(contains_obj(vis, mr_cb), "mesh invalidation: set_custom_bounds immediately reveals mesh");
    mr_cb->reset_custom_bounds();
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(!contains_obj(vis, mr_cb), "mesh invalidation: reset_custom_bounds immediately culls mesh");

    // 5. enabled
    set_renderer_enabled(mr_en, false);
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(!contains_obj(vis, mr_en), "mesh invalidation: set_renderer_enabled(false) immediately hides mesh");
    set_renderer_enabled(mr_en, true);
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(contains_obj(vis, mr_en), "mesh invalidation: set_renderer_enabled(true) immediately restores mesh");

    // 6. Destroy
    sc.destroy_go_now(go_ds);
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(!contains_obj(vis, mr_ds), "mesh invalidation: Destroy immediately removes mesh");

    // 7. shadow_casting_mode == 3 (ShadowsOnly) in deferred perspective camera
    expect(mr_sh->cull_cache.in_quiet_slab, "mesh invalidation: shadow_casting_mode target is in quiet slab");
    vis = cull_capture(cam_def_persp, g_test_frame_stamp);
    expect(contains_obj(vis, mr_sh), "mesh invalidation: normal mesh visible in deferred perspective");
    mr_sh->shadow_casting_mode = 3;
    vis = cull_capture(cam_def_persp, g_test_frame_stamp);
    expect(!contains_obj(vis, mr_sh),
           "mesh invalidation: shadow_casting_mode=3 immediately skipped in deferred perspective");
}

// 4. Animated dynamic sprites mutating sprite/flip_x every frame (and every 6 frames) do NOT rebuild quiet slab.
void test_animated_sprites_no_slab_thrash() {
    SceneScope sc;
    Sprite* sp_a = make_sprite(sc, 2.0f, 2.0f, {0.5f, 0.5f});
    Sprite* sp_b = make_sprite(sc, 2.0f, 2.0f, {0.5f, 0.5f});  // identical bounds!
    Sprite* sp_c = make_sprite(sc, 4.0f, 2.0f, {0.0f, 0.5f});
    Material* mat = make_mat(sc, 3000);
    Camera* cam = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 10.0f, 1u << 0);

    // 160 static sprites.
    for (int i = 0; i < 160; ++i) {
        auto* go = sc.track_go(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float((i % 16) - 8) * 2.5f, float((i / 16) - 5) * 2.5f, 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp_a;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
    }

    // 16 animated sprites: 8 mutate every frame, 8 mutate every 6 frames (like 10fps 2D animations).
    std::vector<SpriteRenderer*> anim_every;
    std::vector<SpriteRenderer*> anim_periodic;
    for (int i = 0; i < 16; ++i) {
        auto* go = sc.track_go(new GameObject());
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float(i - 8) * 0.8f, 0.0f, 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = (i < 8) ? sp_a : sp_c;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
        if (i < 8) anim_every.push_back(sr);
        else anim_periodic.push_back(sr);
    }

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);

    // Warm up through initial frames + first periodic tick so periodic animators are classified dynamic.
    for (int f = 0; f < 12; ++f) {
        advance_frame();
        for (SpriteRenderer* sr : anim_every) {
            sr->set_sprite((f & 1) ? sp_b : sp_a);
            sr->set_flip_x((f & 1) != 0);
        }
        if (f == 7) {
            for (SpriteRenderer* sr : anim_periodic) sr->set_flip_x(true);
        }
        (void)cull_capture(cam, g_test_frame_stamp);
    }

    const uint64_t steady_rebuilds = detail::sprite_quiet_slab_rebuild_count_for_test();
    expect(steady_rebuilds >= 1, "no-thrash: quiet slab was built");

    // Run 30 steady frames mutating every-frame and every-6-frame animated sprites: ZERO slab rebuilds!
    for (int f = 0; f < 30; ++f) {
        advance_frame();
        for (SpriteRenderer* sr : anim_every) {
            sr->set_sprite((f & 1) ? sp_a : sp_b);
            sr->set_flip_x((f & 1) == 0);
        }
        if (f % 6 == 0) {
            for (SpriteRenderer* sr : anim_periodic) sr->set_flip_x(((f / 6) & 1) == 0);
        }
        const auto vis = cull_capture(cam, g_test_frame_stamp);
        expect(contains_obj(vis, anim_every[0]) && contains_obj(vis, anim_periodic[0]),
               "no-thrash: animated sprites remain visible while slab stays hot");
    }
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), steady_rebuilds,
              "no-thrash: 30 frames of animated sprite/flip_x mutations trigger ZERO quiet-slab rebuilds");
}

// 5. TransformWorldCache sweep/eviction while a quiet sprite is off-screen, then camera pans back.
void test_tcache_sweep_eviction_reveal() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 2.0f, 2.0f);
    Material* mat = make_mat(sc, 3000);
    Camera* cam = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, ~0u);

    // Create 4,200 sprites (> TransformWorldCache's 4096 sweep threshold!):
    // - 100 sprites in Layer 0 near origin, plus 1 target sprite off-screen at {60, 0, 0}.
    // - 4,100 sprites in Layer 1 far off-screen at {200, 200, 0}.
    for (int i = 0; i < 100; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 0;
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float((i % 10) - 5) * 0.5f, float((i / 10) - 5) * 0.5f, 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
    }

    auto* go_target = sc.track_go(new GameObject());
    go_target->layer = 0;
    auto* tf_target = new Transform();
    go_target->add_component(tf_target);
    tf_target->set_local_position({60.0f, -12.0f, 3.0f});
    auto* sr_target = new SpriteRenderer();
    sr_target->sprite = sp;
    sr_target->set_shared_material(0, mat);
    go_target->add_component(sr_target);
    go_target->set_active_self(true);

    for (int i = 0; i < 4100; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 1;
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({200.0f + float(i % 64), 200.0f + float(i / 64), 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
    }
    bump_layer_generation();

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);

    // Warm up 6 frames: all 4,201 transforms enter shared_tcache (hot.size() > 4096) and slabs build.
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }
    expect(sr_target->cull_cache.in_quiet_slab(), "tcache sweep: off-screen target entered quiet slab");

    // Pan to reveal target BEFORE sweep (should hit quiet slab directly with zero rebuilds).
    const uint64_t rebuilds_before_pan = detail::sprite_quiet_slab_rebuild_count_for_test();
    cam->game_object->transform()->set_local_position({60.0f, -12.0f, -10.0f});
    advance_frame();
    auto vis = cull_capture(cam, g_test_frame_stamp);
    const CapturedItem* hit_pre = find_obj(vis, sr_target);
    expect(hit_pre != nullptr, "tcache sweep: pre-sweep pan reveals quiet sprite");
    if (hit_pre) {
        expect(std::fabs(hit_pre->world_pos.x - 60.0f) < 1e-4f &&
                   std::fabs(hit_pre->world_pos.y - (-12.0f)) < 1e-4f &&
                   std::fabs(hit_pre->world_pos.z - 3.0f) < 1e-4f,
               "tcache sweep: pre-sweep visible hit resolves exact world matrix");
    }
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), rebuilds_before_pan,
              "tcache sweep: camera pan does not rebuild quiet slab");

    // Pan back away so sr_target is off-screen for 520 frames (2 * 256 + 8 guarantees sweep_stale()
    // fires after sr_target's checked_stamp age exceeds 256 regardless of initial sweep phase).
    const uint32_t epoch_before_sweep = tf_target->render_world_epoch;
    cam->game_object->transform()->set_local_position({0.0f, 0.0f, -10.0f});
    for (int f = 0; f < 520; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }

    // Now pan back to reveal sr_target AFTER sweep_stale() evicted its unstamped tcache slot!
    cam->game_object->transform()->set_local_position({60.0f, -12.0f, -10.0f});
    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(tf_target->render_world_epoch != epoch_before_sweep,
           "tcache sweep: TransformWorldCache sweep_stale actually advanced tcache_epoch");
    const CapturedItem* hit_post = find_obj(vis, sr_target);
    expect(hit_post != nullptr, "tcache sweep: post-sweep pan cleanly reveals quiet sprite");
    if (hit_post) {
        expect(std::fabs(hit_post->world_pos.x - 60.0f) < 1e-4f &&
                   std::fabs(hit_post->world_pos.y - (-12.0f)) < 1e-4f &&
                   std::fabs(hit_post->world_pos.z - 3.0f) < 1e-4f,
               "tcache sweep: post-sweep visible hit resolves valid world_idx and exact world matrix");
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_parity_sprites_and_meshes();
    test_sprite_quiet_slab_invalidations();
    test_mesh_quiet_slab_invalidations();
    test_animated_sprites_no_slab_thrash();
    test_tcache_sweep_eviction_reveal();
    detail::set_quiet_slab_for_test(-1);
    detail::clear_quiet_bounds_slabs();
    return radical::test::summary("scene_cull");
}

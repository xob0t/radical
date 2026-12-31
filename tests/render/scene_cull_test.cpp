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
#include "render/ui.h"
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

// 5. TransformWorldCache::sweep_stale() preserves live QuietBoundsSlabs (sprites + meshes + ancestor
//    chains) with ZERO slab rebuilds while still reclaiming dead dynamic slots.
void test_tcache_sweep_eviction_reveal() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 2.0f, 2.0f);
    Mesh* mesh = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Material* mat = make_mat(sc, 3000);
    Material* mat_opaque = make_mat(sc, 2000);
    Camera* cam = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, ~0u);

    // Create 4,200+ sprites (> TransformWorldCache's 4096 sweep threshold!):
    // - 100 sprites in Layer 0 near origin.
    // - 1 hierarchical target sprite (grandparent -> parent -> child) off-screen at {60, -12, 3}.
    // - 100 static meshes in Layer 0 (99 near origin + 1 hierarchical target off-screen at {60, -10, 2}).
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

    auto* go_gp = sc.track_go(new GameObject());
    auto* tf_gp = new Transform();
    go_gp->add_component(tf_gp);
    tf_gp->set_local_position({40.0f, -10.0f, 1.0f});
    go_gp->set_active_self(true);

    auto* go_p = sc.track_go(new GameObject());
    auto* tf_p = new Transform();
    go_p->add_component(tf_p);
    tf_p->set_parent(tf_gp, false);
    tf_p->set_local_position({15.0f, -2.0f, 1.0f});
    go_p->set_active_self(true);

    auto* go_target = sc.track_go(new GameObject());
    go_target->layer = 0;
    auto* tf_target = new Transform();
    go_target->add_component(tf_target);
    tf_target->set_parent(tf_p, false);
    tf_target->set_local_position({5.0f, 0.0f, 1.0f});  // world = {60, -12, 3}
    auto* sr_target = new SpriteRenderer();
    sr_target->sprite = sp;
    sr_target->set_shared_material(0, mat);
    go_target->add_component(sr_target);
    go_target->set_active_self(true);

    for (int i = 0; i < 99; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 0;
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float((i % 10) - 5) * 0.6f, float((i / 10) - 5) * 0.6f, 2.0f});
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat_opaque);
        go->add_component(mf);
        go->add_component(mr);
        go->set_active_self(true);
    }

    auto* go_mesh_target = sc.track_go(new GameObject());
    go_mesh_target->layer = 0;
    auto* tf_mesh_target = new Transform();
    go_mesh_target->add_component(tf_mesh_target);
    tf_mesh_target->set_parent(tf_p, false);
    tf_mesh_target->set_local_position({5.0f, 2.0f, 0.0f});  // world = {60, -10, 2}
    auto* mf_target = new MeshFilter();
    mf_target->shared_mesh = mesh;
    auto* mr_target = new MeshRenderer();
    mr_target->set_shared_material(0, mat_opaque);
    go_mesh_target->add_component(mf_target);
    go_mesh_target->add_component(mr_target);
    go_mesh_target->set_active_self(true);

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

    // Spawn 32 transient sprites near origin that enter tcache during warmup and are then destroyed
    // so sweep_stale() genuinely has dead slots to reclaim and advance tcache_epoch.
    std::vector<GameObject*> transient_gos;
    for (int i = 0; i < 32; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 0;
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float(i % 8) * 0.2f, float(i / 8) * 0.2f, 0.5f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
        transient_gos.push_back(go);
    }
    bump_layer_generation();

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);

    // Warm up 6 frames: all transforms enter shared_tcache (hot.size() > 4096) and slabs build.
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }
    expect(sr_target->cull_cache.in_quiet_slab(), "tcache sweep: off-screen target sprite entered quiet slab");
    expect(mr_target->cull_cache.in_quiet_slab, "tcache sweep: off-screen target mesh entered quiet slab");

    // Pan to reveal targets BEFORE sweep (should hit quiet slabs directly with zero rebuilds).
    const uint64_t sp_rebuilds_before = detail::sprite_quiet_slab_rebuild_count_for_test();
    const uint64_t mr_rebuilds_before = detail::mesh_quiet_slab_rebuild_count_for_test();
    cam->game_object->transform()->set_local_position({60.0f, -12.0f, -10.0f});
    advance_frame();
    auto vis = cull_capture(cam, g_test_frame_stamp);
    const CapturedItem* hit_pre = find_obj(vis, sr_target);
    const CapturedItem* hit_mesh_pre = find_obj(vis, mr_target);
    expect(hit_pre != nullptr && hit_mesh_pre != nullptr,
           "tcache sweep: pre-sweep pan reveals quiet sprite and quiet mesh");
    if (hit_pre) {
        expect(std::fabs(hit_pre->world_pos.x - 60.0f) < 1e-4f &&
                   std::fabs(hit_pre->world_pos.y - (-12.0f)) < 1e-4f &&
                   std::fabs(hit_pre->world_pos.z - 3.0f) < 1e-4f,
               "tcache sweep: pre-sweep visible hit resolves exact hierarchical world matrix");
    }
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds_before,
              "tcache sweep: camera pan does not rebuild sprite quiet slab");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds_before,
              "tcache sweep: camera pan does not rebuild mesh quiet slab");

    // Destroy the 32 transient sprites so their tcache slots become stale and eligible for sweep_stale().
    for (GameObject* go : transient_gos) sc.destroy_go_now(go);
    transient_gos.clear();

    // Pan back away so targets & Layer 1 sprites stay off-screen for 520 frames (2 * 256 + 8 guarantees
    // sweep_stale() fires after the destroyed dynamic entries' checked_stamp age exceeds 256).
    const uint32_t epoch_before_sweep = tf_target->render_world_epoch;
    cam->game_object->transform()->set_local_position({0.0f, 0.0f, -10.0f});
    for (int f = 0; f < 520; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }

    // Verify ZERO slab rebuilds across sweep_stale(), while dead dynamic slots WERE reclaimed and
    // tcache_epoch advanced + re-stamped onto all preserved quiet transforms and ancestors!
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds_before,
              "tcache sweep: ZERO sprite quiet-slab rebuilds across sweep_stale()");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds_before,
              "tcache sweep: ZERO mesh quiet-slab rebuilds across sweep_stale()");
    expect(tf_target->render_world_epoch != epoch_before_sweep,
           "tcache sweep: sweep_stale reclaimed dead slots and re-stamped live quiet transform to new epoch");
    expect_eq(tf_p->render_world_epoch, tf_target->render_world_epoch,
              "tcache sweep: parent ancestor re-stamped to new epoch");
    expect_eq(tf_gp->render_world_epoch, tf_target->render_world_epoch,
              "tcache sweep: grandparent ancestor re-stamped to new epoch");
    expect_eq(tf_mesh_target->render_world_epoch, tf_target->render_world_epoch,
              "tcache sweep: quiet mesh transform re-stamped to new epoch");

    // Pan back to reveal targets AFTER sweep_stale() and verify free_slots reclamation, valid ancestor chain,
    // exact world matrices, and parity with slab OFF.
    cam->game_object->transform()->set_local_position({60.0f, -12.0f, -10.0f});
    advance_frame();
    size_t reclaimed_free_slots = 0;
    bool target_chain_valid = false;
    bool mesh_chain_valid = false;
    vis.clear();
    {
        std::function<bool()> cb = [&]() -> bool {
            if (detail::g_cull_visible_list && detail::g_cull_visible_tcache) {
                reclaimed_free_slots = detail::g_cull_visible_tcache->free_slots.size();
                target_chain_valid = detail::g_cull_visible_tcache->chain_unchanged_since_cull(tf_target);
                mesh_chain_valid = detail::g_cull_visible_tcache->chain_unchanged_since_cull(tf_mesh_target);
                for (const detail::Drawable& d : *detail::g_cull_visible_list) {
                    const Matrix4& wm = detail::g_cull_visible_tcache->mesh_world_at(d.world_idx);
                    vis.push_back({d.kind, d.transparent, d.extra_queue, d.split_queue, d.obj, d.sub,
                                   {wm.m[12], wm.m[13], wm.m[14]}});
                }
            }
            return false;
        };
        render_camera_scene_components(cam, g_test_frame_stamp, &cb);
    }
    expect(reclaimed_free_slots >= 32u,
           "tcache sweep: dead dynamic slots were reclaimed into free_slots");
    expect(target_chain_valid && mesh_chain_valid,
           "tcache sweep: full ancestor chain of offscreen quiet sprite & mesh stayed live in tcache");
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds_before,
              "tcache sweep: revealing offscreen quiet sprite after sweep causes 0 rebuilds");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds_before,
              "tcache sweep: revealing offscreen quiet mesh after sweep causes 0 rebuilds");
    const CapturedItem* hit_post = find_obj(vis, sr_target);
    const CapturedItem* hit_mesh_post = find_obj(vis, mr_target);
    expect(hit_post != nullptr && hit_mesh_post != nullptr,
           "tcache sweep: post-sweep pan cleanly reveals quiet sprite and mesh");
    if (hit_post) {
        expect(std::fabs(hit_post->world_pos.x - 60.0f) < 1e-4f &&
                   std::fabs(hit_post->world_pos.y - (-12.0f)) < 1e-4f &&
                   std::fabs(hit_post->world_pos.z - 3.0f) < 1e-4f,
               "tcache sweep: post-sweep sprite resolves exact world matrix");
    }
    if (hit_mesh_post) {
        expect(std::fabs(hit_mesh_post->world_pos.x - 60.0f) < 1e-4f &&
                   std::fabs(hit_mesh_post->world_pos.y - (-10.0f)) < 1e-4f &&
                   std::fabs(hit_mesh_post->world_pos.z - 2.0f) < 1e-4f,
               "tcache sweep: post-sweep mesh resolves exact world matrix");
    }

    // Verify steady-state sweep with NO dead entries keeps tcache_epoch unchanged and 0 rebuilds.
    const uint32_t epoch_steady = tf_target->render_world_epoch;
    cam->game_object->transform()->set_local_position({0.0f, 0.0f, -10.0f});
    for (int f = 0; f < 520; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }
    expect_eq(tf_target->render_world_epoch, epoch_steady,
              "tcache sweep: steady-state sweep with no dead entries leaves tcache_epoch unchanged");
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds_before,
              "tcache sweep: steady-state 520 frames trigger 0 sprite slab rebuilds");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds_before,
              "tcache sweep: steady-state 520 frames trigger 0 mesh slab rebuilds");
}

    // 6. Incremental dynamic add/remove/destroy and quiet tombstone with ZERO slab rebuilds.
void test_incremental_add_remove_zero_rebuilds() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 1.0f, 1.0f);
    Mesh* mesh = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Material* mat_sp = make_mat(sc, 3000);
    Material* mat_mr = make_mat(sc, 2000);
    Camera* cam = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 6.0f, 1u << 0);

    std::vector<GameObject*> quiet_sp_gos;
    std::vector<SpriteRenderer*> quiet_srs;
    std::vector<GameObject*> quiet_mr_gos;
    std::vector<MeshRenderer*> quiet_mrs;

    for (int i = 0; i < 120; ++i) {
        const float x = (i < 10) ? float(i - 5) * 0.8f : 25.0f + float(i % 12);
        const float y = (i < 10) ? 0.0f : float(i / 12);
        auto* go_s = sc.track_go(new GameObject());
        auto* ts = new Transform();
        go_s->add_component(ts);
        ts->set_local_position({x, y, 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, mat_sp);
        go_s->add_component(sr);
        go_s->set_active_self(true);
        quiet_sp_gos.push_back(go_s);
        quiet_srs.push_back(sr);

        auto* go_m = sc.track_go(new GameObject());
        auto* tm = new Transform();
        go_m->add_component(tm);
        tm->set_local_position({x, y + 1.0f, 2.0f});
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat_mr);
        go_m->add_component(mf);
        go_m->add_component(mr);
        go_m->set_active_self(true);
        quiet_mr_gos.push_back(go_m);
        quiet_mrs.push_back(mr);
    }

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }
    const uint64_t sp_rebuilds0 = detail::sprite_quiet_slab_rebuild_count_for_test();
    const uint64_t mr_rebuilds0 = detail::mesh_quiet_slab_rebuild_count_for_test();
    expect(sp_rebuilds0 >= 1 && mr_rebuilds0 >= 1, "incremental: initial sprite & mesh slabs built");
    expect(quiet_srs[0]->cull_cache.in_quiet_slab() && quiet_mrs[0]->cull_cache.in_quiet_slab,
           "incremental: visible static renderers entered quiet slab");

    // 1. Add a visible dynamic SpriteRenderer and MeshRenderer on the same layer: 0 rebuilds!
    auto* dyn_sp_go = sc.track_go(new GameObject());
    auto* dyn_sp_tf = new Transform();
    dyn_sp_go->add_component(dyn_sp_tf);
    dyn_sp_tf->set_local_position({0.5f, -1.0f, 0.0f});
    auto* dyn_sr = new SpriteRenderer();
    dyn_sr->sprite = sp;
    dyn_sr->set_shared_material(0, mat_sp);
    dyn_sp_go->add_component(dyn_sr);
    dyn_sp_go->set_active_self(true);

    auto* dyn_mr_go = sc.track_go(new GameObject());
    auto* dyn_mr_tf = new Transform();
    dyn_mr_go->add_component(dyn_mr_tf);
    dyn_mr_tf->set_local_position({-0.5f, -1.0f, 2.0f});
    auto* dyn_mf = new MeshFilter();
    dyn_mf->shared_mesh = mesh;
    auto* dyn_mr = new MeshRenderer();
    dyn_mr->set_shared_material(0, mat_mr);
    dyn_mr_go->add_component(dyn_mf);
    dyn_mr_go->add_component(dyn_mr);
    dyn_mr_go->set_active_self(true);

    advance_frame();
    auto vis = cull_capture(cam, g_test_frame_stamp);
    expect(contains_obj(vis, dyn_sr) && contains_obj(vis, dyn_mr),
           "incremental: newly added dynamic sprite & mesh immediately visible");
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0,
              "incremental: adding dynamic sprite triggers 0 slab rebuilds");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds0,
              "incremental: adding dynamic mesh triggers 0 slab rebuilds");

    // 2. Toggle dynamic renderers off/on repeatedly + spawn/destroy transient objects (bumping gy_epoch): 0 rebuilds!
    for (int iter = 0; iter < 5; ++iter) {
        set_renderer_enabled(dyn_sr, false);
        set_renderer_enabled(dyn_mr, false);
        advance_frame();
        vis = cull_capture(cam, g_test_frame_stamp);
        expect(!contains_obj(vis, dyn_sr) && !contains_obj(vis, dyn_mr),
               "incremental: disabled dynamic sprite & mesh immediately culled");

        auto* tmp_go = sc.track_go(new GameObject());
        auto* tmp_tf = new Transform();
        tmp_go->add_component(tmp_tf);
        tmp_tf->set_local_position({0.0f, 0.0f, 0.0f});
        auto* tmp_sr = new SpriteRenderer();
        tmp_sr->sprite = sp;
        tmp_sr->set_shared_material(0, mat_sp);
        tmp_go->add_component(tmp_sr);
        tmp_go->set_active_self(true);
        advance_frame();
        vis = cull_capture(cam, g_test_frame_stamp);
        expect(contains_obj(vis, tmp_sr), "incremental: transient sprite visible before destroy");
        sc.destroy_go_now(tmp_go);  // retires + flush_graveyard()!

        set_renderer_enabled(dyn_sr, true);
        set_renderer_enabled(dyn_mr, true);
        advance_frame();
        vis = cull_capture(cam, g_test_frame_stamp);
        expect(contains_obj(vis, dyn_sr) && contains_obj(vis, dyn_mr) && !contains_obj(vis, tmp_sr),
               "incremental: re-enabled dynamic visible and destroyed transient gone");
    }

    // 3. Destroy visible QUIET renderers (tombstone path) + flush_graveyard(), then keep rendering: 0 rebuilds!
    SpriteRenderer* dead_quiet_sr = quiet_srs[0];
    MeshRenderer* dead_quiet_mr = quiet_mrs[0];
    sc.destroy_go_now(quiet_sp_gos[0]);
    sc.destroy_go_now(quiet_mr_gos[0]);
    // Also disable (tombstone) and re-enable another quiet sprite/mesh.
    set_renderer_enabled(quiet_srs[1], false);
    set_renderer_enabled(quiet_mrs[1], false);

    advance_frame();
    vis = cull_capture(cam, g_test_frame_stamp);
    expect(!contains_obj(vis, dead_quiet_sr) && !contains_obj(vis, dead_quiet_mr),
           "incremental: destroyed quiet renderers tombstoned and never dereferenced");
    expect(!contains_obj(vis, quiet_srs[1]) && !contains_obj(vis, quiet_mrs[1]),
           "incremental: disabled quiet renderers tombstoned");
    expect(contains_obj(vis, quiet_srs[2]) && contains_obj(vis, quiet_mrs[2]),
           "incremental: untouched quiet renderers remain visible");
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0,
              "incremental: 0 sprite slab rebuilds across dynamic toggles, graveyard flushes, and quiet tombstones");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds0,
              "incremental: 0 mesh slab rebuilds across dynamic toggles, graveyard flushes, and quiet tombstones");

    // Verify bit-identical parity against quiet-slab OFF!
    detail::set_quiet_slab_for_test(0);
    const auto vis_off = cull_capture(cam, g_test_frame_stamp);
    detail::set_quiet_slab_for_test(1);
    expect(vis == vis_off, "incremental: visible list and sort order bit-identical to slab OFF");
}

// 7. Moving 1 quiet transform (on same layer or different layer) surgically demotes ONLY that renderer
//    to slab.dynamic with 0 full Morton-sort rebuilds and exact visibility.
void test_surgical_demote_on_quiet_transform_move() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 1.0f, 1.0f);
    Sprite* sp_asym = make_sprite(sc, 4.0f, 1.0f, {0.0f, 0.5f});
    Mesh* mesh = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Material* mat_sp = make_mat(sc, 3000);
    Material* mat_mr = make_mat(sc, 2000);
    Camera* cam_all = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, (1u << 0) | (1u << 1));

    std::vector<SpriteRenderer*> l0_srs, l1_srs;
    std::vector<MeshRenderer*> l0_mrs, l1_mrs;
    auto populate_layer = [&](int layer, int count, std::vector<SpriteRenderer*>& srs,
                              std::vector<MeshRenderer*>& mrs) {
        for (int i = 0; i < count; ++i) {
            const bool vis_init = (i < 8);
            const float x = vis_init ? float(i - 4) * 0.9f : 20.0f + float(i % 10);
            const float y = vis_init ? float(layer) * 1.5f : float(i / 10);
            auto* go_s = sc.track_go(new GameObject());
            go_s->layer = layer;
            auto* ts = new Transform();
            go_s->add_component(ts);
            ts->set_local_position({x, y, 0.0f});
            auto* sr = new SpriteRenderer();
            sr->sprite = (i == 9) ? sp_asym : sp;
            sr->set_shared_material(0, mat_sp);
            go_s->add_component(sr);
            go_s->set_active_self(true);
            srs.push_back(sr);

            auto* go_m = sc.track_go(new GameObject());
            go_m->layer = layer;
            auto* tm = new Transform();
            go_m->add_component(tm);
            tm->set_local_position({x, y - 0.5f, 2.0f});
            auto* mf = new MeshFilter();
            mf->shared_mesh = mesh;
            auto* mr = new MeshRenderer();
            mr->set_shared_material(0, mat_mr);
            go_m->add_component(mf);
            go_m->add_component(mr);
            go_m->set_active_self(true);
            mrs.push_back(mr);
        }
    };
    populate_layer(0, 120, l0_srs, l0_mrs);
    populate_layer(1, 80, l1_srs, l1_mrs);
    // Place l0_srs[9] (sp_asym: [5.5, 9.5]) just outside +5 so set_flip_x brings it in.
    l0_srs[9]->game_object->transform()->set_local_position({5.5f, 0.0f, 0.0f});
    bump_layer_generation();

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam_all, g_test_frame_stamp);
    }
    const uint64_t sp_rebuilds0 = detail::sprite_quiet_slab_rebuild_count_for_test();
    const uint64_t mr_rebuilds0 = detail::mesh_quiet_slab_rebuild_count_for_test();
    expect(sp_rebuilds0 >= 2 && mr_rebuilds0 >= 2, "surgical demote: both layers built slabs");
    expect(l0_srs[15]->cull_cache.in_quiet_slab() && l0_mrs[15]->cull_cache.in_quiet_slab &&
               l1_srs[15]->cull_cache.in_quiet_slab() && l1_mrs[15]->cull_cache.in_quiet_slab,
           "surgical demote: targets initially in quiet slabs");

    // Move 1 off-screen quiet sprite & 1 quiet mesh on Layer 0 into view.
    l0_srs[15]->game_object->transform()->set_local_position({0.25f, 0.25f, 0.0f});
    l0_mrs[15]->game_object->transform()->set_local_position({-0.25f, 0.25f, 2.0f});
    // Also mutate flip_x on l0_srs[9] (bumps g_sprite_quiet_slab_gen).
    l0_srs[9]->set_flip_x(true);

    advance_frame();
    auto vis = cull_capture(cam_all, g_test_frame_stamp);
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0,
              "surgical demote: moving Layer 0 quiet sprite + flip_x causes 0 slab rebuilds");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds0,
              "surgical demote: moving Layer 0 quiet mesh causes 0 slab rebuilds");
    expect(!l0_srs[15]->cull_cache.in_quiet_slab() && !l0_mrs[15]->cull_cache.in_quiet_slab &&
               !l0_srs[9]->cull_cache.in_quiet_slab(),
           "surgical demote: moved/mutated renderers demoted out of quiet slab");
    expect(l0_srs[0]->cull_cache.in_quiet_slab() && l0_mrs[0]->cull_cache.in_quiet_slab &&
               l1_srs[15]->cull_cache.in_quiet_slab() && l1_mrs[15]->cull_cache.in_quiet_slab,
           "surgical demote: untouched renderers on same & other layer remain in quiet slab");

    const CapturedItem* hit_sp = find_obj(vis, l0_srs[15]);
    const CapturedItem* hit_mr = find_obj(vis, l0_mrs[15]);
    expect(hit_sp != nullptr && std::fabs(hit_sp->world_pos.x - 0.25f) < 1e-4f,
           "surgical demote: moved sprite visible at exact new position");
    expect(hit_mr != nullptr && std::fabs(hit_mr->world_pos.x - (-0.25f)) < 1e-4f,
           "surgical demote: moved mesh visible at exact new position");
    expect(contains_obj(vis, l0_srs[9]), "surgical demote: flip_x mutated sprite immediately visible");

    // Now move 1 quiet sprite & 1 quiet mesh on Layer 1 (different layer from Layer 0).
    l1_srs[15]->game_object->transform()->set_local_position({1.0f, -1.0f, 0.0f});
    l1_mrs[15]->game_object->transform()->set_local_position({-1.0f, -1.0f, 2.0f});
    advance_frame();
    vis = cull_capture(cam_all, g_test_frame_stamp);
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0,
              "surgical demote: moving Layer 1 quiet sprite causes 0 slab rebuilds on either layer");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds0,
              "surgical demote: moving Layer 1 quiet mesh causes 0 slab rebuilds on either layer");
    expect(contains_obj(vis, l1_srs[15]) && contains_obj(vis, l1_mrs[15]),
           "surgical demote: Layer 1 moved renderers visible at new positions");
    expect(l0_srs[0]->cull_cache.in_quiet_slab() && l0_mrs[0]->cull_cache.in_quiet_slab,
           "surgical demote: Layer 0 quiet renderers untouched by Layer 1 move");

    detail::set_quiet_slab_for_test(0);
    const auto vis_off = cull_capture(cam_all, g_test_frame_stamp);
    detail::set_quiet_slab_for_test(1);
    expect(vis == vis_off, "surgical demote: visible list bit-identical to slab OFF");
}

// 8. Tombstone compaction triggers cleanly once tombstones >= quiet.size() / 4 and respects
//    RADICAL_CULL_QUIET_SLAB=0 kill-switch parity.
void test_tombstone_compaction_and_kill_switch_parity() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 1.0f, 1.0f);
    Mesh* mesh = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Material* mat_sp = make_mat(sc, 3000);
    Material* mat_mr = make_mat(sc, 2000);
    Camera* cam = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 12.0f, 1u << 0);

    std::vector<SpriteRenderer*> srs;
    std::vector<MeshRenderer*> mrs;
    for (int i = 0; i < 100; ++i) {
        const float x = float((i % 10) - 5) * 1.5f;
        const float y = float((i / 10) - 5) * 1.5f;
        auto* go_s = sc.track_go(new GameObject());
        auto* ts = new Transform();
        go_s->add_component(ts);
        ts->set_local_position({x, y, 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, mat_sp);
        go_s->add_component(sr);
        go_s->set_active_self(true);
        srs.push_back(sr);

        auto* go_m = sc.track_go(new GameObject());
        auto* tm = new Transform();
        go_m->add_component(tm);
        tm->set_local_position({x, y, 2.0f});
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat_mr);
        go_m->add_component(mf);
        go_m->add_component(mr);
        go_m->set_active_self(true);
        mrs.push_back(mr);
    }

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam, g_test_frame_stamp);
    }
    const uint64_t sp_rebuilds0 = detail::sprite_quiet_slab_rebuild_count_for_test();
    const uint64_t mr_rebuilds0 = detail::mesh_quiet_slab_rebuild_count_for_test();
    expect(sp_rebuilds0 >= 1 && mr_rebuilds0 >= 1, "compaction: initial slabs built (100 entries each)");

    // Tombstone 24 out of 100 (24 * 4 = 96 < 100): must NOT rebuild.
    for (int i = 0; i < 24; ++i) {
        set_renderer_enabled(srs[size_t(i)], false);
        set_renderer_enabled(mrs[size_t(i)], false);
    }
    advance_frame();
    auto vis_24 = cull_capture(cam, g_test_frame_stamp);
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0,
              "compaction: 24/100 tombstones trigger 0 sprite slab rebuilds");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds0,
              "compaction: 24/100 tombstones trigger 0 mesh slab rebuilds");
    expect(!contains_obj(vis_24, srs[23]) && contains_obj(vis_24, srs[24]),
           "compaction: exact visibility with 24 tombstones");

    // Tombstone the 25th out of 100 (25 * 4 = 100 >= 100): must trigger compaction rebuild!
    set_renderer_enabled(srs[24], false);
    set_renderer_enabled(mrs[24], false);
    advance_frame();
    const auto vis_25_on = cull_capture(cam, g_test_frame_stamp);
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0 + 1,
              "compaction: 25/100 tombstones triggers exactly 1 sprite slab compaction rebuild");
    expect_eq(detail::mesh_quiet_slab_rebuild_count_for_test(), mr_rebuilds0 + 1,
              "compaction: 25/100 tombstones triggers exactly 1 mesh slab compaction rebuild");
    expect(srs[25]->cull_cache.in_quiet_slab() && mrs[25]->cull_cache.in_quiet_slab,
           "compaction: remaining live entries re-entered compacted quiet slab");

    // Kill-switch parity (RADICAL_CULL_QUIET_SLAB=0).
    detail::set_quiet_slab_for_test(0);
    const auto vis_25_off = cull_capture(cam, g_test_frame_stamp);
    detail::set_quiet_slab_for_test(1);
    expect(vis_25_on == vis_25_off, "compaction: compacted slab output bit-identical to kill-switch OFF");
}

// 9. Multi-camera parity (MainCamera + SecondaryCamera + HudCamera Canvas-only in same frame)
//    and clear_quiet_bounds_slabs() / full scene unload zero memory retention.
void test_multicamera_hud_and_unload_cleanup() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 1.0f, 1.0f);
    Mesh* mesh = make_box_mesh(sc, {0, 0, 0}, {0.5f, 0.5f, 0.5f});
    Material* mat_sp = make_mat(sc, 3000);
    Material* mat_mr = make_mat(sc, 2000);

    Camera* cam_main = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 6.0f, 1u << 0);
    Camera* cam_mini = make_camera(sc, {3.0f, 2.0f, -10.0f}, true, 8.0f, 1u << 0);
    Camera* cam_hud = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, 1u << 5);

    // Add a SortingGroup on Layer 0 so SortingGroup skipping on Canvas-only HudCamera is exercised.
    auto* sg_go = sc.track_go(new GameObject());
    sg_go->layer = 0;
    sg_go->add_component(new Transform());
    auto* sg = new SortingGroup();
    sg->sorting_order = 5;
    sg_go->add_component(sg);
    sg_go->set_active_self(true);

    // Add a ScreenSpaceCamera Canvas on Layer 5 targeting cam_hud.
    auto* hud_go = sc.track_go(new GameObject());
    hud_go->layer = 5;
    hud_go->add_component(new Transform());
    auto* hud_canvas = new Canvas();
    hud_canvas->render_mode = 1;  // ScreenSpaceCamera
    hud_canvas->world_camera = cam_hud;
    hud_go->add_component(hud_canvas);
    hud_go->set_active_self(true);

    std::vector<SpriteRenderer*> srs;
    std::vector<GameObject*> sp_gos;
    for (int i = 0; i < 100; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 0;
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float((i % 10) - 5) * 1.2f, float((i / 10) - 5) * 1.2f, 0.0f});
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, mat_sp);
        go->add_component(sr);
        go->set_active_self(true);
        sp_gos.push_back(go);
        srs.push_back(sr);
    }
    for (int i = 0; i < 100; ++i) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 0;
        auto* t = new Transform();
        go->add_component(t);
        t->set_local_position({float((i % 10) - 5) * 1.2f, float((i / 10) - 5) * 1.2f, 2.0f});
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat_mr);
        go->add_component(mf);
        go->add_component(mr);
        go->set_active_self(true);
    }
    bump_layer_generation();

    detail::reset_quiet_slab_stats_for_test();
    detail::set_quiet_slab_for_test(1);
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam_main, g_test_frame_stamp);
        (void)cull_capture(cam_mini, g_test_frame_stamp);
        (void)cull_capture(cam_hud, g_test_frame_stamp);
    }
    const uint64_t sp_rebuilds0 = detail::sprite_quiet_slab_rebuild_count_for_test();
    expect(detail::quiet_slab_heap_bytes_for_test() > 0, "multicamera: quiet slabs allocated heap memory");

    // Mutate scene: destroy 1 quiet sprite, move 1 quiet sprite, then render all 3 cameras in same frame!
    sc.destroy_go_now(sp_gos[0]);
    srs[1]->game_object->transform()->set_local_position({0.1f, 0.1f, 0.0f});
    advance_frame();
    const auto on_main = cull_capture(cam_main, g_test_frame_stamp);
    const auto on_mini = cull_capture(cam_mini, g_test_frame_stamp);
    const auto on_hud = cull_capture(cam_hud, g_test_frame_stamp);
    expect_eq(detail::sprite_quiet_slab_rebuild_count_for_test(), sp_rebuilds0,
              "multicamera: 0 slab rebuilds across 3 cameras in same frame after destroy + move");

    detail::set_quiet_slab_for_test(0);
    const auto off_main = cull_capture(cam_main, g_test_frame_stamp);
    const auto off_mini = cull_capture(cam_mini, g_test_frame_stamp);
    const auto off_hud = cull_capture(cam_hud, g_test_frame_stamp);
    detail::set_quiet_slab_for_test(1);
    expect(on_main == off_main, "multicamera: MainCamera bit-identical to slab OFF");
    expect(on_mini == off_mini, "multicamera: MiniMapCamera bit-identical to slab OFF");
    expect(on_hud == off_hud && contains_obj(on_hud, hud_canvas),
           "multicamera: Canvas-only HudCamera bit-identical to slab OFF and renders HUD canvas");

    // Rebuild slabs, then verify explicit clear_quiet_bounds_slabs() releases 100% of slab heap memory
    // and clears renderer slab slots cleanly.
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam_main, g_test_frame_stamp);
    }
    expect(detail::quiet_slab_heap_bytes_for_test() > 0 && srs[5]->quiet_slab_slot != 0,
           "cleanup: slabs active before clear_quiet_bounds_slabs()");
    detail::clear_quiet_bounds_slabs();
    expect_eq(detail::quiet_slab_heap_bytes_for_test(), size_t(0),
              "cleanup: clear_quiet_bounds_slabs() frees all slab memory");
    expect_eq(srs[5]->quiet_slab_slot, 0, "cleanup: clear_quiet_bounds_slabs() resets renderer quiet_slab_slot");
    expect(!srs[5]->cull_cache.in_quiet_slab(), "cleanup: clear_quiet_bounds_slabs() resets in_quiet_slab");

    // Rebuild slabs again, then destroy all scene GameObjects (simulating scene unload) WITHOUT calling
    // clear_quiet_bounds_slabs(): ActiveRendererTable::remove_locked() must free all slab memory on empty layer!
    for (int f = 0; f < 6; ++f) {
        advance_frame();
        (void)cull_capture(cam_main, g_test_frame_stamp);
    }
    expect(detail::quiet_slab_heap_bytes_for_test() > 0, "unload cleanup: slabs rebuilt before scene unload");
    for (GameObject* go : sc.gos) {
        if (go && !go->is_destroyed()) player::destroy_immediate(go);
    }
    sc.gos.clear();
    flush_graveyard();
    expect_eq(detail::quiet_slab_heap_bytes_for_test(), size_t(0),
              "unload cleanup: destroying all scene renderers releases 100% of slab heap memory");
}

// 10. Zero-allocation SortingGroup culling, packed SortKey preservation when 0 visible grouped
//     drawables exist, lazy unpacking on grouped drawables, >16 flat open-addressed hash table,
//     nested/sortAtRoot/duplicate SortingGroups, sibling parent cache, early-return flag cleanup,
//     and nested camera inside after_cull.
void test_sorting_group_zero_alloc_and_packed_keys() {
    SceneScope sc;
    Sprite* sp = make_sprite(sc, 1.0f, 1.0f);
    Material* mat_trans = make_mat(sc, 3000);
    Material* mat_opaque = make_mat(sc, 2000);

    std::vector<Transform*> all_tfs;
    auto all_sg_flags_clear = [&]() -> bool {
        for (const Transform* t : all_tfs) {
            if (t->has_changed_flags_ & Transform::kHasActiveSortingGroup) return false;
        }
        return true;
    };

    auto make_sg_go = [&](Vector3 pos, int32_t order, bool sort_at_root = false, Transform* parent = nullptr) {
        auto* go = sc.track_go(new GameObject());
        go->layer = 0;
        auto* t = new Transform();
        go->add_component(t);
        if (parent) t->set_parent(parent, false);
        t->set_local_position(pos);
        auto* sg = new SortingGroup();
        sg->sorting_order = order;
        sg->sort_at_root = sort_at_root;
        go->add_component(sg);
        go->set_active_self(true);
        all_tfs.push_back(t);
        return std::tuple<GameObject*, Transform*, SortingGroup*>{go, t, sg};
    };

    auto make_sr_go = [&](Vector3 pos, int32_t order, Material* mat, Transform* parent = nullptr, int layer = 0) {
        auto* go = sc.track_go(new GameObject());
        go->layer = layer;
        auto* t = new Transform();
        go->add_component(t);
        if (parent) t->set_parent(parent, false);
        t->set_local_position(pos);
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->sorting_order = order;
        sr->set_shared_material(0, mat);
        go->add_component(sr);
        go->set_active_self(true);
        all_tfs.push_back(t);
        return std::tuple<GameObject*, Transform*, SpriteRenderer*>{go, t, sr};
    };

    // --- Part A: Active SortingGroup present, ZERO visible transparent drawables under it ---
    // Put an active SortingGroup off-screen with a transparent child (culled), plus an opaque child on-screen
    // (opaque drawables ignore SortingGroups), plus ungrouped transparent siblings under a shared container.
    auto [sg_off_go, sg_off_tf, sg_off] = make_sg_go({50.0f, 0.0f, 0.0f}, 10);
    auto [sr_off_go, sr_off_tf, sr_off] = make_sr_go({0.0f, 0.0f, 0.0f}, 1, mat_trans, sg_off_tf);
    auto [sg_opq_go, sg_opq_tf, sg_opq] = make_sg_go({0.0f, 0.0f, 0.0f}, 99);
    auto [sr_opq_go, sr_opq_tf, sr_opq] = make_sr_go({0.0f, 0.0f, 0.0f}, 50, mat_opaque, sg_opq_tf);

    auto* ungrouped_root_go = sc.track_go(new GameObject());
    auto* ungrouped_root_tf = new Transform();
    ungrouped_root_go->add_component(ungrouped_root_tf);
    ungrouped_root_go->set_active_self(true);
    all_tfs.push_back(ungrouped_root_tf);

    auto [u0_go, u0_tf, u0_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 5, mat_trans, ungrouped_root_tf);
    auto [u1_go, u1_tf, u1_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 2, mat_trans, ungrouped_root_tf);
    auto [u2_go, u2_tf, u2_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 8, mat_trans, ungrouped_root_tf);

    Camera* cam_main = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, 1u << 0);
    Camera* cam_empty = make_camera(sc, {-100.0f, -100.0f, -10.0f}, true, 2.0f, 1u << 0);
    bump_layer_generation();

    advance_frame();
    const auto vis_packed = cull_capture(cam_main, g_test_frame_stamp);
    expect(detail::last_cull_used_packed_keys_for_test(),
           "sg packed: active SortingGroup with 0 visible grouped transparent drawables stays on 24B SortKey");
    expect(all_sg_flags_clear(),
           "sg packed: kHasActiveSortingGroup cleared on every Transform after non-empty pass");
    expect_eq(vis_packed.size(), size_t(4), "sg packed: opaque + 3 ungrouped transparent sprites visible");
    if (vis_packed.size() == 4) {
        expect(vis_packed[0].obj == sr_opq && vis_packed[1].obj == u1_sr && vis_packed[2].obj == u0_sr &&
                   vis_packed[3].obj == u2_sr,
               "sg packed: exact draw order (opaque, order 2, order 5, order 8)");
    }

    // Early-return path: camera culls EVERYTHING (raw_items.empty()) -> kHasActiveSortingGroup must still clear!
    const auto vis_empty = cull_capture(cam_empty, g_test_frame_stamp);
    expect(vis_empty.empty(), "sg early-return: cam_empty sees 0 items");
    expect(all_sg_flags_clear(),
           "sg early-return: kHasActiveSortingGroup cleared on every Transform when raw_items.empty()");

    // --- Part B: >16 active SortingGroups (open-addressed hash table), nested, sortAtRoot, duplicates,
    //     lazy unpack from packed SortKey -> FullSortItem, sibling parent cache, and nested camera in after_cull ---
    // Add 20 extra off-screen SortingGroups so total active SortingGroups > 16 (forces sg_hash path!).
    for (int i = 0; i < 20; ++i) {
        (void)make_sg_go({80.0f + float(i) * 2.0f, 0.0f, 0.0f}, i);
    }

    // Group A (order=4) with a DUPLICATE SortingGroup added second on the same GameObject (order=999 -> must be ignored!)
    auto [sg_a_go, sg_a_tf, sg_a] = make_sg_go({0.0f, 0.0f, 0.0f}, 4);
    auto* sg_a_dup = new SortingGroup();
    sg_a_dup->sorting_order = 999;  // second component on same GO: first (order=4) must win!
    sg_a_go->add_component(sg_a_dup);

    // Container inside Group A with two sibling sprites (exercises parent cache for grouped siblings!).
    auto* grp_container_go = sc.track_go(new GameObject());
    auto* grp_container_tf = new Transform();
    grp_container_go->add_component(grp_container_tf);
    grp_container_tf->set_parent(sg_a_tf, false);
    grp_container_go->set_active_self(true);
    all_tfs.push_back(grp_container_tf);

    auto [a0_go, a0_tf, a0_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 100, mat_trans, grp_container_tf);
    auto [a1_go, a1_tf, a1_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, -50, mat_trans, grp_container_tf);

    // Nested child SortingGroup inside Group A (order=10 -> between a1(-50) and a0(100))
    auto [sg_nested_go, sg_nested_tf, sg_nested] = make_sg_go({0.0f, 0.0f, 0.0f}, 10, false, sg_a_tf);
    auto [n0_go, n0_tf, n0_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 200, mat_trans, sg_nested_tf);

    // Detached sortAtRoot SortingGroup inside Group A (order=1 -> sorts at root BEFORE u1(2) and Group A(4)!)
    auto [sg_root_go, sg_root_tf, sg_root] = make_sg_go({0.0f, 0.0f, 0.0f}, 1, true, sg_a_tf);
    auto [r0_go, r0_tf, r0_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 500, mat_trans, sg_root_tf);

    // Layer 1 camera for nested camera call inside after_cull (verifies outer cleared flags before after_cull!).
    Camera* cam_nested = make_camera(sc, {0.0f, 0.0f, -10.0f}, true, 5.0f, 1u << 1);
    auto [l1_u_go, l1_u_tf, l1_u_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, 3, mat_trans, nullptr, 1);
    auto [l1_a_go, l1_a_tf, l1_a_sr] = make_sr_go({0.0f, 0.0f, 0.0f}, -10, mat_trans, sg_a_tf, 1);
    bump_layer_generation();

    advance_frame();
    bool flags_clear_in_after_cull = false;
    std::vector<CapturedItem> vis_nested;
    std::vector<CapturedItem> vis_grouped;
    {
        std::function<bool()> outer_cb = [&]() -> bool {
            flags_clear_in_after_cull = all_sg_flags_clear();
            if (detail::g_cull_visible_list && detail::g_cull_visible_tcache) {
                for (const detail::Drawable& d : *detail::g_cull_visible_list) {
                    const Matrix4& wm = detail::g_cull_visible_tcache->mesh_world_at(d.world_idx);
                    vis_grouped.push_back({d.kind, d.transparent, d.extra_queue, d.split_queue, d.obj, d.sub,
                                           {wm.m[12], wm.m[13], wm.m[14]}});
                }
            }
            // Invoke a nested camera cull inside after_cull!
            vis_nested = cull_capture(cam_nested, g_test_frame_stamp);
            return false;
        };
        render_camera_scene_components(cam_main, g_test_frame_stamp, &outer_cb);
    }

    expect(flags_clear_in_after_cull,
           "sg nested-cam: outer camera cleared all kHasActiveSortingGroup flags BEFORE after_cull ran");
    expect(all_sg_flags_clear(),
           "sg nested-cam: all kHasActiveSortingGroup flags clear after both outer & nested cameras return");
    expect(!detail::last_cull_used_packed_keys_for_test(),
           "sg hash: visible grouped drawables lazily transitioned from packed SortKey to FullSortItem");

    // Expected Layer 0 order:
    //   0: sr_opq (opaque)
    //   1: r0_sr  (sg_root: sortAtRoot order=1)
    //   2: u1_sr  (ungrouped order=2)
    //   3: a1_sr  (sg_a order=4 -> child order=-50)
    //   4: n0_sr  (sg_a order=4 -> sg_nested order=10 -> child order=200)
    //   5: a0_sr  (sg_a order=4 -> child order=100)
    //   6: u0_sr  (ungrouped order=5)
    //   7: u2_sr  (ungrouped order=8)
    const std::vector<Object*> want_l0 = {sr_opq, r0_sr, u1_sr, a1_sr, n0_sr, a0_sr, u0_sr, u2_sr};
    expect_eq(vis_grouped.size(), want_l0.size(), "sg hash: all 8 Layer 0 drawables visible");
    bool l0_ok = (vis_grouped.size() == want_l0.size());
    for (size_t i = 0; i < want_l0.size() && l0_ok; ++i) {
        if (vis_grouped[i].obj != want_l0[i]) l0_ok = false;
    }
    expect(l0_ok, "sg hash: exact order with >16 groups, duplicate SG, nested SG, sortAtRoot, and lazy unpack");

    // Expected Layer 1 nested camera order: l1_u_sr (ungrouped order=3) BEFORE l1_a_sr (in sg_a order=4)
    expect_eq(vis_nested.size(), size_t(2), "sg nested-cam: nested camera sees 2 Layer 1 sprites");
    if (vis_nested.size() == 2) {
        expect(vis_nested[0].obj == l1_u_sr && vis_nested[1].obj == l1_a_sr,
               "sg nested-cam: nested camera resolved SortingGroup hierarchy cleanly");
    }

    // Verify disabling all visible grouped sprites returns immediately to the packed 24B SortKey fast path!
    set_renderer_enabled(a0_sr, false);
    set_renderer_enabled(a1_sr, false);
    set_renderer_enabled(n0_sr, false);
    set_renderer_enabled(r0_sr, false);
    advance_frame();
    const auto vis_packed_again = cull_capture(cam_main, g_test_frame_stamp);
    expect(detail::last_cull_used_packed_keys_for_test(),
           "sg hash: returns to packed 24B SortKey when >16 active SortingGroups have 0 visible grouped drawables");
    expect_eq(vis_packed_again.size(), size_t(4), "sg hash: 4 ungrouped/opaque drawables remain visible");
    expect(all_sg_flags_clear(), "sg hash: all kHasActiveSortingGroup flags clear after packed-again pass");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_parity_sprites_and_meshes();
    test_sprite_quiet_slab_invalidations();
    test_mesh_quiet_slab_invalidations();
    test_animated_sprites_no_slab_thrash();
    test_tcache_sweep_eviction_reveal();
    test_incremental_add_remove_zero_rebuilds();
    test_surgical_demote_on_quiet_transform_move();
    test_tombstone_compaction_and_kill_switch_parity();
    test_multicamera_hud_and_unload_cleanup();
    test_sorting_group_zero_alloc_and_packed_keys();
    detail::set_quiet_slab_for_test(-1);
    detail::clear_quiet_bounds_slabs();
    return radical::test::summary("scene_cull");
}

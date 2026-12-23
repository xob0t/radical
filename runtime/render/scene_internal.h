// What sprite.cpp shares with the camera scene pass (scene_collect.cpp): the renderer indices, the transform
// cache, the sorted drawable list and its submission. Not for other areas.
#pragma once

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/class_cache.h"
#include "core/object.h"
#include "render/matrix.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "core/mutex.h"

namespace radical::render::detail {

inline void transform_aabb(const Matrix4& m, const Vector3& lc, const Vector3& le, Vector3& center, Vector3& extents) {
    center = m.point(lc);
    extents = {
        std::fabs(m.m[0]) * le.x + std::fabs(m.m[4]) * le.y + std::fabs(m.m[8]) * le.z,
        std::fabs(m.m[1]) * le.x + std::fabs(m.m[5]) * le.y + std::fabs(m.m[9]) * le.z,
        std::fabs(m.m[2]) * le.x + std::fabs(m.m[6]) * le.y + std::fabs(m.m[10]) * le.z,
    };
}

// RADICAL_CULL_CACHE=0 turns off the cull/sort caches (the indices below, the per-renderer cull cache).
bool cull_cache_enabled();
// RADICAL_CULL_PREFETCH=0 turns off the staged prefetching of the sprite cull and batching scans (for A/B runs).
bool scan_prefetch_enabled();

// Scene renderers of one ClassID bucketed by Unity layer (0..31), excluding persistent prefab assets.
// Rebuilt only when objects of that class are created/destroyed or any GameObject's layer changes.
struct CachedLayerList {
    uint64_t class_gen = ~uint64_t(0);
    uint64_t layer_gen = ~uint64_t(0);
    uint32_t non_empty_mask = 0;
    std::vector<Component*> by_layer[32];
    std::vector<Component*> unattached;  // had null game_object when built (rare: tests/deferred attach)

    void refresh(ClassID id) {
        const uint64_t cg = class_generation(id);
        const uint64_t lg = layer_generation();
        if (class_gen == cg && layer_gen == lg) return;
        for (int i = 0; i < 32; i++) by_layer[i].clear();
        unattached.clear();
        non_empty_mask = 0;
        const auto snap = objects_of_class_raw(id);
        for (Object* o : snap) {
            if (!o || o->persistent_asset) continue;
            auto* c = static_cast<Component*>(o);
            GameObject* go = c->game_object;
            if (!go) {
                unattached.push_back(c);
                continue;
            }
            if (go->persistent_asset) continue;
            const int layer = go->layer & 31;
            by_layer[layer].push_back(c);
            non_empty_mask |= (1u << layer);
        }
        class_gen = cg;
        layer_gen = lg;
    }

    bool empty() const { return non_empty_mask == 0 && unattached.empty(); }

    template <class F>
    void for_each_in_mask(uint32_t mask, F&& fn) const {
        uint32_t m = mask & non_empty_mask;
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            for (Component* c : by_layer[layer]) {
                if (c->persistent_asset) continue;
                GameObject* go = c->game_object;
                if (!go || go->persistent_asset) continue;
                fn(c);
            }
        }
        for (Component* c : unattached) {
            if (c->persistent_asset) continue;
            GameObject* go = c->game_object;
            if (!go || go->persistent_asset) continue;
            if (!((mask >> (go->layer & 31)) & 1u)) continue;
            fn(c);
        }
    }
};

// O(1)-maintained layer buckets of active, non-prefab scene Renderers of one ClassID.
// Updated via hooks on GameObject activity flips, component attach/unlink, and Renderer teardown.
struct ActiveRendererTable {
    platform::Mutex mutex;
    std::vector<Renderer*> by_layer[32];
    std::atomic<uint32_t> non_empty_mask{0};
    std::atomic<uint64_t> synced_layer_gen{0};

    void remove_locked(Renderer* r) {
        if (!r || r->active_slot < 0) return;
        const int layer = r->active_layer;
        auto& bucket = by_layer[layer];
        const size_t idx = size_t(r->active_slot);
        Renderer* last = bucket.back();
        bucket[idx] = last;
        last->active_slot = int32_t(idx);
        bucket.pop_back();
        if (bucket.empty()) non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) & ~(1u << layer), std::memory_order_release);
        r->active_slot = -1;
        r->active_layer = -1;
    }

    void sync_locked(Renderer* r) {
        if (!r) return;
        GameObject* go = r->game_object;
        const bool want = !r->is_destroyed() && !r->persistent_asset && go && !go->is_destroyed() &&
                          !go->persistent_asset && go->active_in_hierarchy();
        if (!want) {
            remove_locked(r);
            return;
        }
        const int layer = go->layer & 31;
        if (r->active_slot >= 0) {
            if (r->active_layer == layer) return;
            remove_locked(r);
        }
        auto& bucket = by_layer[layer];
        r->active_slot = int32_t(bucket.size());
        r->active_layer = int8_t(layer);
        bucket.push_back(r);
        non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) | (1u << layer), std::memory_order_release);
    }

    void sync_layers_locked() {
        const uint64_t lg = layer_generation();
        if (synced_layer_gen.load(std::memory_order_relaxed) == lg) return;
        uint32_t m = non_empty_mask.load(std::memory_order_relaxed);
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            auto& bucket = by_layer[layer];
            for (size_t i = 0; i < bucket.size();) {
                Renderer* r = bucket[i];
                GameObject* go = r->game_object;
                if (!go || r->is_destroyed() || go->is_destroyed() || r->persistent_asset || go->persistent_asset ||
                    !go->active_in_hierarchy()) {
                    remove_locked(r);
                    continue;
                }
                const int target = go->layer & 31;
                if (target != layer) {
                    remove_locked(r);
                    auto& dst = by_layer[target];
                    r->active_slot = int32_t(dst.size());
                    r->active_layer = int8_t(target);
                    dst.push_back(r);
                    non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) | (1u << target),
                                         std::memory_order_release);
                    continue;
                }
                i++;
            }
        }
        synced_layer_gen.store(lg, std::memory_order_release);
    }

    bool empty() const { return non_empty_mask.load(std::memory_order_acquire) == 0; }

    bool empty_in_mask(uint32_t mask) const {
        const uint32_t m = non_empty_mask.load(std::memory_order_acquire);
        if (m == 0) return true;
        return synced_layer_gen.load(std::memory_order_acquire) == layer_generation() && (m & mask) == 0;
    }

    void collect_in_mask(uint32_t mask, std::vector<Renderer*>& out) {
        out.clear();
        if (empty_in_mask(mask)) return;
        std::lock_guard<platform::Mutex> lock(mutex);
        sync_layers_locked();
        uint32_t m = mask & non_empty_mask.load(std::memory_order_relaxed);
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            const auto& bucket = by_layer[layer];
            out.insert(out.end(), bucket.begin(), bucket.end());
        }
    }
};

extern ActiveRendererTable g_active_sprites;
extern ActiveRendererTable g_active_meshes;
extern ActiveRendererTable g_active_shapes;
extern ActiveRendererTable g_active_lines;
extern ActiveRendererTable g_active_trails;
extern ActiveRendererTable g_active_masks;
extern ActiveRendererTable g_active_tilemaps;

extern CachedLayerList g_cache_meshes;
extern ClassCache<Object> g_cache_canvases;
extern ClassCache<Object> g_cache_tilemaps;
extern CachedLayerList g_cache_shapes;
extern CachedLayerList g_cache_lines;
extern CachedLayerList g_cache_trails;
extern CachedLayerList g_cache_masks;

// Moves whenever any Sprite's bounds change: a renderer's cull cache entry stamped with it needs no sprite check.
extern std::atomic<uint64_t> g_sprite_bounds_epoch;

// Persistent transform world-matrix cache across frames and cameras.
// Validates local TRS + parent world_ver at most once per frame/pass (`pass_stamp`), avoiding matrix
// math for static transforms while staying exact even when Transform fields are mutated directly.
// Uses dense direct-indexed storage (via Transform::render_world_slot on the shared cache) with
// hot/cold split so culled static sprites never pull 64B Matrix4 values into cache, and shares
// validated entries across cameras within the same render_frame() when no Transform changed.
struct TransformWorldCache {
    static constexpr uint32_t kInvalid = ~uint32_t(0);
    // NotExact leaves the affine test pending. Exact is also affine.
    enum class SpriteMatrix : uint8_t { Unknown, Exact, NotExact, Affine, Invalid };
    struct HotEntry {
        // The slot metadata and sprite classification fit in the first 32 bytes on ARMv7.
        const Transform* key = nullptr;
        const Transform* parent = nullptr;
        uint32_t creation = 0;
        uint32_t checked_stamp = 0;
        uint32_t world_ver = 0;
        uint32_t parent_ver = 0;
        uint32_t parent_slot = kInvalid;
        SpriteMatrix sprite_matrix = SpriteMatrix::Unknown;  // classified lazily by the sprite batcher
        bool is_identity = false;
        bool neg_det = false;
        // Local TRS snapshot (touched when validating a new pass).
        Vector3 pos{0, 0, 0};
        Quaternion rot{0, 0, 0, 1};
        Vector3 scale{1, 1, 1};
    };
    std::vector<HotEntry> hot;
    std::vector<Matrix4> worlds;      // cold: parallel to `hot`, untouched on static culled hits
    std::vector<Matrix4> world_invs;  // lazily populated parallel to `worlds` via world_inv_at()
    std::vector<uint32_t> inv_vers;   // world_ver matching world_invs[idx] (0 = stale)
    std::vector<uint32_t> free_slots; // recycled in-place by sweep_stale() so live indices never move
    std::unordered_map<const Transform*, uint32_t> fallback_slots;  // only used by nested non-shared cache
    bool use_inline_slots = false;
    uint32_t pass_stamp = 1;
    uint32_t next_world_ver = 1;
    uint32_t tcache_epoch = 1;
    int64_t last_frame_stamp = 0;
    uint64_t last_transform_gen = 0;

    explicit TransformWorldCache(bool inline_slots = false) : use_inline_slots(inline_slots) {}

    void reset_all() {
        hot.clear();
        worlds.clear();
        world_invs.clear();
        inv_vers.clear();
        free_slots.clear();
        fallback_slots.clear();
        last_frame_stamp = 0;
        last_transform_gen = 0;
        if (++pass_stamp == 0) pass_stamp = 1;
        if (++tcache_epoch == 0) tcache_epoch = 1;
    }

    void sweep_stale() {
        const uint32_t n = uint32_t(hot.size());
        for (uint32_t i = 0; i < n; ++i) {
            HotEntry& e = hot[i];
            if (e.key && (pass_stamp - e.checked_stamp > 256u)) {
                if (!use_inline_slots) fallback_slots.erase(e.key);
                e.key = nullptr;
                e.parent = nullptr;
                e.creation = 0;
                e.world_ver = 0;
                e.checked_stamp = 0;
                e.parent_slot = kInvalid;
                free_slots.push_back(i);
            }
        }
    }

    void begin_pass(bool persistent, int64_t frame_stamp) {
        if (!persistent) {
            reset_all();
            return;
        }
        const uint64_t tgen = transform_change_generation();
        if (frame_stamp > 0 && frame_stamp == last_frame_stamp && tgen == last_transform_gen) {
            return;  // same render_frame() and no Transform changed between cameras: keep pass_stamp
        }
        last_frame_stamp = frame_stamp;
        last_transform_gen = tgen;
        if (++pass_stamp == 0) {
            reset_all();
            return;
        }
        if (hot.size() > 4096u && (pass_stamp & 255u) == 0u) sweep_stale();
    }

    uint32_t lookup_slot(const Transform* t) const {
        if (use_inline_slots) {
            const uint32_t s = t->render_world_slot;
            if (s < hot.size() && hot[s].key == t && hot[s].creation == t->creation) return s;
            return kInvalid;
        }
        auto it = fallback_slots.find(t);
        if (it != fallback_slots.end()) {
            const uint32_t s = it->second;
            if (s < hot.size() && hot[s].key == t && hot[s].creation == t->creation) return s;
        }
        return kInvalid;
    }

    uint32_t alloc_slot(const Transform* t) {
        uint32_t idx;
        if (!free_slots.empty()) {
            idx = free_slots.back();
            free_slots.pop_back();
            hot[idx] = HotEntry{};
        } else {
            idx = uint32_t(hot.size());
            hot.emplace_back();
            worlds.emplace_back();
        }
        HotEntry& e = hot[idx];
        e.key = t;
        e.creation = t->creation;
        if (use_inline_slots) t->render_world_slot = idx;
        else fallback_slots[t] = idx;
        return idx;
    }

    static bool local_trs_equal(const HotEntry& e, const Transform* t) {
        static_assert(offsetof(HotEntry, rot) == offsetof(HotEntry, pos) + sizeof(Vector3),
                      "HotEntry TRS must be contiguous");
        static_assert(offsetof(HotEntry, scale) == offsetof(HotEntry, rot) + sizeof(Quaternion),
                      "HotEntry TRS must be contiguous");
        constexpr size_t kTrsBytes = sizeof(Vector3) + sizeof(Quaternion) + sizeof(Vector3);
        if (reinterpret_cast<const char*>(&t->local_rotation) ==
                reinterpret_cast<const char*>(&t->local_position) + sizeof(Vector3) &&
            reinterpret_cast<const char*>(&t->local_scale) ==
                reinterpret_cast<const char*>(&t->local_rotation) + sizeof(Quaternion)) {
            return std::memcmp(&e.pos, &t->local_position, kTrsBytes) == 0;
        }
        return std::memcmp(&e.pos, &t->local_position, sizeof(Vector3)) == 0 &&
               std::memcmp(&e.rot, &t->local_rotation, sizeof(Quaternion)) == 0 &&
               std::memcmp(&e.scale, &t->local_scale, sizeof(Vector3)) == 0;
    }

    uint32_t bump_ver() {
        // Monotonic across all TransformWorldCache instances (including nested non-shared cameras) so a fresh
        // nested cache cannot assign a world_ver that collides with a SpriteRenderer::CullCache entry.
        static uint32_t g_next_world_ver = 1;
        uint32_t v = ++g_next_world_ver;
        if (v == 0) v = ++g_next_world_ver;
        next_world_ver = v;
        return v;
    }

    uint32_t update_slot(uint32_t idx, const Transform* t, uint32_t parent_idx) {
        HotEntry& e = hot[idx];
        const Transform* p = t->parent;
        const uint32_t pver = (parent_idx != kInvalid) ? hot[parent_idx].world_ver : 0u;
        const bool is_rt = (t->class_id == ClassID::RectTransform);
        if (!is_rt && e.world_ver != 0u && e.parent == p && (!p || e.parent_ver == pver) && local_trs_equal(e, t)) {
            e.parent_slot = parent_idx;
            e.checked_stamp = pass_stamp;
            return idx;
        }
        const Matrix4 new_world =
            (parent_idx != kInvalid) ? compose_transform_local(worlds[parent_idx], t) : transform_local_matrix(t);
        const bool same_mat =
            (e.world_ver != 0u && std::memcmp(worlds[idx].m, new_world.m, sizeof(new_world.m)) == 0);
        e.parent = p;
        e.parent_ver = pver;
        e.parent_slot = parent_idx;
        e.pos = t->local_position;
        e.rot = t->local_rotation;
        e.scale = t->local_scale;
        if (!same_mat) {
            worlds[idx] = new_world;
            e.sprite_matrix = SpriteMatrix::Unknown;
            e.is_identity = new_world.m[12] == 0.0f && new_world.m[13] == 0.0f && new_world.m[14] == 0.0f &&
                            new_world.m[0] == 1.0f && new_world.m[5] == 1.0f && new_world.m[10] == 1.0f &&
                            new_world.m[15] == 1.0f && new_world.m[1] == 0.0f && new_world.m[2] == 0.0f &&
                            new_world.m[3] == 0.0f && new_world.m[4] == 0.0f && new_world.m[6] == 0.0f &&
                            new_world.m[7] == 0.0f && new_world.m[8] == 0.0f && new_world.m[9] == 0.0f &&
                            new_world.m[11] == 0.0f;
            e.neg_det = e.is_identity ? false : (matrix_det3(new_world) < 0.0f);
            e.world_ver = bump_ver();
        }
        e.checked_stamp = pass_stamp;
        return idx;
    }

    uint32_t resolve_idx_walk(const Transform* t, uint32_t hit, const Transform* p, uint32_t ps) {
        // General path: walk ancestors up to root or first ancestor already validated in this pass.
        // Record each ancestor's slot during the walk so the bottom-up update avoids a second lookup_slot().
        struct ChainNode {
            const Transform* t;
            uint32_t slot;
        };
        ChainNode small[64];
        std::vector<ChainNode> big;
        ChainNode* chain = small;
        size_t n = 0;
        small[n++] = {t, hit};
        small[n++] = {p, ps};
        uint32_t base_idx = kInvalid;
        uint32_t prev_slot = ps;
        for (const Transform* cur = p->parent; cur; cur = cur->parent) {
            uint32_t ci = kInvalid;
            if (prev_slot != kInvalid) {
                const uint32_t ps_cached = hot[prev_slot].parent_slot;
                if (ps_cached < hot.size() && hot[ps_cached].key == cur && hot[ps_cached].creation == cur->creation) {
                    ci = ps_cached;
                }
            }
            if (ci == kInvalid) ci = lookup_slot(cur);
            if (ci != kInvalid && hot[ci].checked_stamp == pass_stamp) {
                base_idx = ci;
                break;
            }
            if (n == 64) {
                big.assign(small, small + 64);
                big.push_back({cur, ci});
                chain = big.data();
                n = big.size();
            } else if (!big.empty()) {
                big.push_back({cur, ci});
                chain = big.data();
                n = big.size();
            } else {
                small[n++] = {cur, ci};
            }
            prev_slot = ci;
        }
        uint32_t parent_idx = base_idx;
        for (size_t i = n; i-- > 0;) {
            uint32_t ni = chain[i].slot;
            if (ni == kInvalid) ni = alloc_slot(chain[i].t);
            parent_idx = update_slot(ni, chain[i].t, parent_idx);
        }
        return parent_idx;
    }

    uint32_t resolve_idx_slow(const Transform* t, uint32_t hit) {
        // Fast path 2: root transform (no parent chain).
        const Transform* p = t->parent;
        if (!p) {
            if (hit == kInvalid) hit = alloc_slot(t);
            return update_slot(hit, t, kInvalid);
        }
        // Fast path 3a: cached parent slot already validated in this pass (avoids chasing Transform* p).
        if (hit != kInvalid) {
            const uint32_t ps_cached = hot[hit].parent_slot;
            if (ps_cached < hot.size() && hot[ps_cached].key == p && hot[ps_cached].creation == p->creation &&
                hot[ps_cached].checked_stamp == pass_stamp) {
                return update_slot(hit, t, ps_cached);
            }
        }
        // Fast path 3b: parent validated in this pass via its own slot.
        const uint32_t ps = lookup_slot(p);
        if (ps != kInvalid && hot[ps].checked_stamp == pass_stamp) {
            if (hit == kInvalid) hit = alloc_slot(t);
            return update_slot(hit, t, ps);
        }
        return resolve_idx_walk(t, hit, p, ps);
    }

    uint32_t resolve_idx(const Transform* t) {
        // Fast path 1: already validated in this camera pass (or earlier camera in same frame).
        const uint32_t hit = lookup_slot(t);
        if (hit != kInvalid && hot[hit].checked_stamp == pass_stamp) return hit;
        return resolve_idx_slow(t, hit);
    }

    // Starts loading the hot entry of `t` (inline slots only), for loops that know their next transforms early.
    void prefetch_entry(const Transform* t) const {
        if (!use_inline_slots) return;
        const uint32_t s = t->render_world_slot;
        if (s < hot.size()) {
            __builtin_prefetch(&hot[s], 0, 0);
            __builtin_prefetch(reinterpret_cast<const char*>(&hot[s]) + 32, 0, 0);
        }
    }

    const Matrix4& world_at(uint32_t idx) const { return worlds[idx]; }
    // Lazily computes and caches `worlds[idx].inverse_affine()`, invalidated automatically whenever
    // `hot[idx].world_ver` advances. Zero memory/CPU cost for scenes that never query world inverses.
    const Matrix4& world_inv_at(uint32_t idx) {
        if (idx >= inv_vers.size()) {
            const size_t n = worlds.size();
            inv_vers.resize(n, 0u);
            world_invs.resize(n);
        }
        const uint32_t wv = hot[idx].world_ver;
        if (inv_vers[idx] != wv || wv == 0u) {
            world_invs[idx] = worlds[idx].inverse_affine();
            inv_vers[idx] = wv;
        }
        return world_invs[idx];
    }
    // A static batch without a root has baked world-space vertices and needs no transform slot.
    const Matrix4& mesh_world_at(uint32_t idx) const {
        static const Matrix4 identity = Matrix4::identity();
        return idx == kInvalid ? identity : world_at(idx);
    }
    bool is_identity_at(uint32_t idx) const { return idx == kInvalid || hot[idx].is_identity; }
    bool neg_det_at(uint32_t idx) const { return idx != kInvalid && hot[idx].neg_det; }
    uint32_t world_ver_at(uint32_t idx) const { return hot[idx].world_ver; }

    Matrix4 world_of(const Transform* t) {
        if (!t) return Matrix4::identity();
        return worlds[resolve_idx(t)];
    }
};

// One entry of a camera's sorted scene list.
struct Drawable {
    enum Kind : uint8_t { SpriteR, MeshR, CanvasC, ParticleR, TilemapR, ShapeR, LineR, TrailR } kind = SpriteR;
    bool transparent = false;
    Object* obj = nullptr;
    uint32_t world_idx = 0;  // index into `tcache.worlds` / `tcache.hot` for SpriteR / MeshR / ShapeR
    uint32_t sub = 0;        // TilemapR: tile index or Tilemap::kNone; MeshR: int32_t primary render queue
};

// Shared submission for the camera and its directional shadow map.
void draw_mesh_renderer(const Renderer* renderer, const Matrix4& world, TransformWorldCache* tcache = nullptr,
                        uint32_t world_idx = TransformWorldCache::kInvalid);
// Fast shadow-caster submission (reuses precomputed world/inverse/det3 and optional skinned stream).
void draw_mesh_renderer_shadow(const Renderer* renderer, const Matrix4& world, const Matrix4* world_inv,
                               const float* precomputed_det3, int casting_mode,
                               const gfx::VertexStream* preskinned = nullptr);
// Skins `skin` once into a transient vertex stream for reuse across shadow cascades/faces.
bool skin_mesh_renderer_once(const SkinnedMeshRenderer* skin, const Matrix4& world, gfx::VertexStream& out_stream,
                             std::unique_ptr<gfx::Buffer>& out_large_buffer, TransformWorldCache* tcache = nullptr,
                             uint32_t world_idx = TransformWorldCache::kInvalid);
struct ShadowMesh {
    const Renderer* renderer;
    Vector3 center, extents;
    Matrix4 world;
    Vector3 local_center, local_extents;
    bool visible;
    bool has_world;
    bool has_local_bounds;
};
void collect_shadow_meshes(const Camera* cam, uint32_t mask, uint32_t rendering_mask, std::vector<ShadowMesh>& out);

// Culled visible drawable list for the camera currently inside render_camera_scene_components()'s
// after_cull callback (null outside it). Lets camera_needs_legacy_prepass_targets() inspect only
// renderers visible to `g_cull_visible_cam` instead of scanning every renderer in the scene.
extern const Camera* g_cull_visible_cam;
extern const std::vector<Drawable>* g_cull_visible_list;

// Draws `cam`'s sorted scene `list` (sprite.cpp), batching what it can, under the SpriteMasks the camera sees.
// `mask` is the culling mask the list was culled with; `cam_forward` is the camera's forward axis.
// `need_prepass` is true when Legacy Deferred prepass targets are active for this camera.
void draw_scene_list(Camera* cam, uint32_t mask, std::vector<Drawable>& list, TransformWorldCache& tcache,
                     const Vector3& cam_forward, bool use_fast, bool use_shared, bool need_prepass = true);

// Active sprite cull-bounds cache during draw_scene_list(): lets object_lights() reuse
// SpriteRenderer::cull_cache.(wc, we) validated by cull_sprites() without recomputing transforms.
struct SpriteBoundsCacheContext {
    const TransformWorldCache* tcache = nullptr;
    uint64_t tgen = 0;
    uint64_t ui_tgen = 0;
};
struct ScopedSpriteBoundsCache {
    explicit ScopedSpriteBoundsCache(const SpriteBoundsCacheContext* ctx);
    ~ScopedSpriteBoundsCache();
    ScopedSpriteBoundsCache(const ScopedSpriteBoundsCache&) = delete;
    ScopedSpriteBoundsCache& operator=(const ScopedSpriteBoundsCache&) = delete;

private:
    const SpriteBoundsCacheContext* saved_ = nullptr;
};

}  // namespace radical::render::detail

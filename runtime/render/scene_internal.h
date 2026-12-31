// What sprite.cpp shares with the camera scene pass (scene_collect.cpp): the renderer indices, the transform
// cache, the sorted drawable list and its submission. Not for other areas.
#pragma once

#include <atomic>
#include <cfloat>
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
// RADICAL_CULL_QUIET_SLAB=0 turns off the per-layer chunked spatially-ordered quiet-AABB culling slab (for A/B runs).
bool quiet_slab_enabled();
// Test-only override for quiet_slab_enabled(): -1 restores env/default, 0 off, 1 on.
void set_quiet_slab_for_test(int mode);
// Drops and frees all cached quiet-AABB culling slabs (safe across scene/test resets).
void clear_quiet_bounds_slabs();
// Test-only slab rebuild counters, heap-byte probe, and reset helper.
uint64_t sprite_quiet_slab_rebuild_count_for_test();
uint64_t mesh_quiet_slab_rebuild_count_for_test();
size_t quiet_slab_heap_bytes_for_test();
void reset_quiet_slab_stats_for_test();
// Test-only probe reporting whether the last non-empty SceneCull::sort_into() used packed 24B SortKeys.
bool last_cull_used_packed_keys_for_test();
// RADICAL_CULL_PREFETCH=0 turns off the staged prefetching of the sprite cull and batching scans (for A/B runs).
bool scan_prefetch_enabled();
// RADICAL_TBDR_OPAQUE_SORT: on PowerVR SGX543 (TBDR with hardware HSR; default on Vita, off on PC so
// PC golden hashes stay unchanged), sort opaque non-cutout drawables (queue <= 2400) by
// (queue, shader_id, material_id, mesh_id, dist) instead of (queue, dist) to minimize GXM state churn.
bool tbdr_opaque_sort_enabled();
// Test-only override for tbdr_opaque_sort_enabled(): -1 restores env/default, 0 off, 1 on.
void set_tbdr_opaque_sort_for_test(int mode);

inline constexpr int32_t kTbdrOpaqueMaxQueue = 2400;

inline uint32_t float_order_key(float f) {
    if (f == 0.0f) f = 0.0f;  // canonicalize -0.0f == +0.0f so float == matches uint32 ==
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    const uint32_t mask = (u & 0x80000000u) ? 0xffffffffu : 0x80000000u;
    return u ^ mask;
}

inline float order_key_to_float(uint32_t dk) {
    const uint32_t mask = (dk & 0x80000000u) ? 0x80000000u : 0xffffffffu;
    const uint32_t u = dk ^ mask;
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
}

inline bool pack_primary_sort_key(bool transparent, int32_t sl_order, int32_t sort_order, int32_t queue,
                                  uint32_t shader_id, uint32_t material_id, uint64_t& out) {
    if (queue < -(1 << 21) || queue >= (1 << 21)) return false;
    const uint64_t q = uint64_t(int64_t(queue) + (1LL << 21));  // 22 bits
    if (!transparent) {
        if (shader_id >= (1u << 21) || material_id >= (1u << 20)) return false;
        // bit 63 = 0 (opaque < transparent), bits 62..41 = queue ASC,
        // bits 40..20 = shader_id ASC (0 when TBDR sort off or queue > 2400),
        // bits 19..0  = material_id ASC (0 when TBDR sort off or queue > 2400).
        out = (q << 41) | (uint64_t(shader_id) << 20) | uint64_t(material_id);
        return true;
    }
    if (sl_order < -32768 || sl_order > 32767 || sort_order < -32768 || sort_order > 32767) return false;
    const uint64_t sl = uint64_t(int64_t(sl_order) + 32768);    // 16 bits
    const uint64_t so = uint64_t(int64_t(sort_order) + 32768);  // 16 bits
    out = (uint64_t(1) << 63) | (sl << 47) | (so << 31) | (q << 9);
    return true;
}

struct SortKey {
    uint64_t key0 = 0;
    uint64_t key1 = 0;
    uint32_t key_mid = 0;  // opaque TBDR mesh/geometry sort ID (0 when off, queue > 2400, or transparent)
    uint32_t idx = 0;
};
static_assert(sizeof(SortKey) == 24, "SortKey stays 24 bytes");

inline bool sort_key_less(const SortKey& a, const SortKey& b) {
    if (a.key0 != b.key0) return a.key0 < b.key0;
    if (a.key_mid != b.key_mid) return a.key_mid < b.key_mid;
    if (a.key1 != b.key1) return a.key1 < b.key1;
    return a.idx < b.idx;
}

// Per-camera resolved SortingGroup hierarchy node (populated only when active scene SortingGroups exist).
struct SortGroupNode {
    int32_t parent_idx = -1;  // enclosing active SortingGroup index, or -1 for root / sort_at_root
    int32_t root_idx = -1;    // top-level root SortingGroup index (self when parent_idx == -1)
    uint16_t depth = 0;       // 0 for root-level group, parent.depth + 1 for nested groups
    int32_t sorting_layer_order = 0;
    int32_t sorting_order = 0;
    float dist = 0.0f;
    uint32_t tie = 0;         // SortingGroup::creation
};

struct FullSortItem {
    uint32_t idx = 0;
    int32_t sorting_layer_order = 0;
    int32_t sorting_order = 0;
    int32_t queue = 3000;
    uint32_t shader_id = 0;
    uint32_t material_id = 0;
    uint32_t mesh_id = 0;
    float dist = 0.0f;
    uint32_t tie = 0;
    int32_t group_idx = -1;   // index into camera's SortGroupNode table, or -1 when ungrouped
    bool transparent = true;
};

inline bool full_sort_item_less(const FullSortItem& a, const FullSortItem& b) {
    if (a.transparent != b.transparent) return !a.transparent;
    if (!a.transparent) {
        if (a.queue != b.queue) return a.queue < b.queue;
        if (a.shader_id != b.shader_id) return a.shader_id < b.shader_id;
        if (a.material_id != b.material_id) return a.material_id < b.material_id;
        if (a.mesh_id != b.mesh_id) return a.mesh_id < b.mesh_id;
        if (a.dist != b.dist) return a.dist < b.dist;
        if (a.tie != b.tie) return a.tie < b.tie;
        return a.idx < b.idx;
    }
    if (a.sorting_layer_order != b.sorting_layer_order) return a.sorting_layer_order < b.sorting_layer_order;
    if (a.sorting_order != b.sorting_order) return a.sorting_order < b.sorting_order;
    if (a.queue != b.queue) return a.queue < b.queue;
    if (a.dist != b.dist) return a.dist > b.dist;
    if (a.tie != b.tie) return a.tie < b.tie;
    return a.idx < b.idx;
}

inline bool sort_transparent_node_less(int32_t a_sl, int32_t a_so, int32_t a_q, float a_dist, uint32_t a_tie,
                                       bool a_is_leaf, uint32_t a_idx, int32_t b_sl, int32_t b_so, int32_t b_q,
                                       float b_dist, uint32_t b_tie, bool b_is_leaf, uint32_t b_idx) {
    if (a_sl != b_sl) return a_sl < b_sl;
    if (a_so != b_so) return a_so < b_so;
    if (a_q != b_q) return a_q < b_q;
    if (a_dist != b_dist) return a_dist > b_dist;
    if (a_tie != b_tie) return a_tie < b_tie;
    if (a_is_leaf != b_is_leaf) return !a_is_leaf;
    return a_idx < b_idx;
}

// Strict total order over transparent drawables honoring atomic SortingGroup hierarchies (including nested
// SortingGroups and sortAtRoot). Compares two items at the shallowest tree level where their group paths diverge.
inline bool full_sort_item_less_grouped(const FullSortItem& a, const FullSortItem& b,
                                        const std::vector<SortGroupNode>& groups) {
    if (a.transparent != b.transparent) return !a.transparent;
    if (!a.transparent || a.group_idx == b.group_idx) return full_sort_item_less(a, b);

    constexpr int32_t kGroupQueue = 3000;
    auto group_less_group = [&](int32_t ga, int32_t gb) {
        const SortGroupNode& na = groups[size_t(ga)];
        const SortGroupNode& nb = groups[size_t(gb)];
        return sort_transparent_node_less(na.sorting_layer_order, na.sorting_order, kGroupQueue, na.dist, na.tie, false,
                                          uint32_t(ga), nb.sorting_layer_order, nb.sorting_order, kGroupQueue, nb.dist,
                                          nb.tie, false, uint32_t(gb));
    };
    auto group_less_leaf = [&](int32_t ga, const FullSortItem& leaf) {
        const SortGroupNode& na = groups[size_t(ga)];
        return sort_transparent_node_less(na.sorting_layer_order, na.sorting_order, kGroupQueue, na.dist, na.tie, false,
                                          uint32_t(ga), leaf.sorting_layer_order, leaf.sorting_order, leaf.queue,
                                          leaf.dist, leaf.tie, true, leaf.idx);
    };
    auto leaf_less_group = [&](const FullSortItem& leaf, int32_t gb) {
        const SortGroupNode& nb = groups[size_t(gb)];
        return sort_transparent_node_less(leaf.sorting_layer_order, leaf.sorting_order, leaf.queue, leaf.dist, leaf.tie,
                                          true, leaf.idx, nb.sorting_layer_order, nb.sorting_order, kGroupQueue,
                                          nb.dist, nb.tie, false, uint32_t(gb));
    };

    if (a.group_idx < 0) return leaf_less_group(a, groups[size_t(b.group_idx)].root_idx);
    if (b.group_idx < 0) return group_less_leaf(groups[size_t(a.group_idx)].root_idx, b);

    int32_t ga = a.group_idx;
    int32_t gb = b.group_idx;
    const int32_t ra = groups[size_t(ga)].root_idx;
    const int32_t rb = groups[size_t(gb)].root_idx;
    if (ra != rb) return group_less_group(ra, rb);

    uint16_t da = groups[size_t(ga)].depth;
    uint16_t db = groups[size_t(gb)].depth;
    if (da > db) {
        while (da > db + 1) {
            ga = groups[size_t(ga)].parent_idx;
            --da;
        }
        if (groups[size_t(ga)].parent_idx == gb) return group_less_leaf(ga, b);
        ga = groups[size_t(ga)].parent_idx;
        --da;
    } else if (db > da) {
        while (db > da + 1) {
            gb = groups[size_t(gb)].parent_idx;
            --db;
        }
        if (groups[size_t(gb)].parent_idx == ga) return leaf_less_group(a, gb);
        gb = groups[size_t(gb)].parent_idx;
        --db;
    }
    while (ga != gb && groups[size_t(ga)].parent_idx != groups[size_t(gb)].parent_idx) {
        ga = groups[size_t(ga)].parent_idx;
        gb = groups[size_t(gb)].parent_idx;
    }
    return group_less_group(ga, gb);
}

inline FullSortItem unpack_sort_key(const SortKey& sk) {
    FullSortItem f;
    f.idx = sk.idx;
    f.transparent = (sk.key0 >> 63) != 0;
    if (!f.transparent) {
        f.queue = int32_t(int64_t((sk.key0 >> 41) & 0x3fffffull) - (1LL << 21));
        f.shader_id = uint32_t((sk.key0 >> 20) & 0x1fffffull);
        f.material_id = uint32_t(sk.key0 & 0xfffffull);
        f.mesh_id = sk.key_mid;
    } else {
        f.sorting_layer_order = int32_t(int64_t((sk.key0 >> 47) & 0xffffull) - 32768);
        f.sorting_order = int32_t(int64_t((sk.key0 >> 31) & 0xffffull) - 32768);
        f.queue = int32_t(int64_t((sk.key0 >> 9) & 0x3fffffull) - (1LL << 21));
    }
    uint32_t dk = uint32_t(sk.key1 >> 32);
    if (f.transparent) dk = ~dk;
    f.dist = order_key_to_float(dk);
    f.tie = uint32_t(sk.key1);
    return f;
}

inline bool make_sort_key(uint32_t idx, bool transparent, int32_t sl_order, int32_t sort_order, int32_t queue,
                          uint32_t shader_id, uint32_t material_id, uint32_t mesh_id, float dist, uint32_t tie,
                          bool tbdr_opaque, SortKey& out) {
    const bool use_tbdr = tbdr_opaque && !transparent && queue <= kTbdrOpaqueMaxQueue;
    const uint32_t s_id = use_tbdr ? shader_id : 0u;
    const uint32_t m_id = use_tbdr ? material_id : 0u;
    const uint32_t g_id = use_tbdr ? mesh_id : 0u;
    uint64_t k0 = 0;
    if (!pack_primary_sort_key(transparent, sl_order, sort_order, queue, s_id, m_id, k0)) return false;
    const uint32_t dk = float_order_key(dist);
    const uint64_t k1 = (uint64_t(transparent ? ~dk : dk) << 32) | uint64_t(tie);
    out = {k0, k1, g_id, idx};
    return true;
}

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

// Per-layer spatially-ordered quiet-AABB culling slab.
// Active renderers in a layer >= 64 are partitioned into:
// - `quiet`: stationary renderers with validated finite AABBs, sorted by 3D quantized Morton code
//   and grouped into 32-entry chunks with conservative bounding boxes so off-screen chunks reject
//   32 renderers with a single AABB check without touching Renderer/Transform/Sprite memory.
// - `dynamic`: moving, warming-up, newly-added, custom-bounds, unbounded, skinned, static-batched,
//   or banned renderers processed by the standard per-renderer loop.
// Membership (`quiet[i].r`, `dynamic`, `tombstones`, `built`, and `Renderer::quiet_slab_slot`) is
// maintained incrementally in O(1) under the owning ActiveRendererTable::mutex.
struct QuietBoundsSlab {
    static constexpr size_t kMinLayerSize = 64;
    static constexpr size_t kMinQuietToBuild = 16;
    static constexpr size_t kChunkSize = 32;
    static constexpr uint32_t kPromoteCheckIntervalFrames = 16;

    struct Entry {
        Vector3 wc;
        Vector3 we;
        Renderer* r;
    };
    struct Chunk {
        Vector3 c;
        Vector3 e;
        uint32_t begin;
        uint32_t end;
    };
    static_assert(sizeof(Entry) == (sizeof(void*) == 4 ? 28 : 32), "QuietBoundsSlab::Entry compact layout");
    static_assert(sizeof(Chunk) == 32, "QuietBoundsSlab::Chunk fits one 32B cache line");

    std::vector<Entry> quiet;
    std::vector<Chunk> chunks;
    std::vector<Renderer*> dynamic;

    size_t tombstones = 0;
    bool built = false;
    bool needs_rebuild = false;
    uint64_t bounds_epoch = 0;
    uint64_t slab_gen = 0;
    uint32_t quiet_tgen = 0;
    uint32_t tcache_epoch = 0;
    uint32_t last_promote_check_frame = 0;

    static int32_t encode_quiet_slot(size_t qi) noexcept { return int32_t(qi) + 1; }
    static int32_t encode_dynamic_slot(size_t di) noexcept { return -1 - int32_t(di); }
    static size_t decode_quiet_slot(int32_t slot) noexcept { return size_t(slot - 1); }
    static size_t decode_dynamic_slot(int32_t slot) noexcept { return size_t(-1 - slot); }

    static void clear_renderer_slab_state(Renderer* r) noexcept {
        r->quiet_slab_slot = 0;
        if (r->class_id == ClassID::SpriteRenderer)
            static_cast<SpriteRenderer*>(r)->cull_cache.set_in_quiet_slab(false);
        else if (r->class_id == ClassID::MeshRenderer)
            static_cast<MeshRenderer*>(r)->cull_cache.in_quiet_slab = false;
    }

    bool needs_compaction() const noexcept {
        return tombstones > 0 &&
               (tombstones * 4 >= quiet.size() || quiet.size() - tombstones < kMinQuietToBuild);
    }

    size_t heap_bytes() const noexcept {
        return quiet.capacity() * sizeof(Entry) + chunks.capacity() * sizeof(Chunk) +
               dynamic.capacity() * sizeof(Renderer*);
    }

    void clear_renderer_links() noexcept {
        for (Entry& e : quiet) {
            if (!e.r) continue;
            clear_renderer_slab_state(e.r);
            e.r = nullptr;
        }
        for (Renderer* r : dynamic) {
            if (r) clear_renderer_slab_state(r);
        }
    }

    void release_memory_locked() {
        clear_renderer_links();
        std::vector<Entry>().swap(quiet);
        std::vector<Chunk>().swap(chunks);
        std::vector<Renderer*>().swap(dynamic);
        tombstones = 0;
        built = false;
        needs_rebuild = false;
    }
};

// O(1)-maintained layer buckets of active, enabled, non-prefab scene Renderers of one ClassID.
// Updated via hooks on GameObject activity flips, component attach/unlink, Renderer enabled /
// force_rendering_off changes, and Renderer teardown.
struct ActiveRendererTable {
    platform::Mutex mutex;
    std::vector<Renderer*> by_layer[32];
    uint64_t layer_struct_gen[32]{};
    std::atomic<uint32_t> non_empty_mask{0};
    std::atomic<uint64_t> synced_layer_gen{0};
    QuietBoundsSlab* quiet_slabs = nullptr;

    explicit ActiveRendererTable(QuietBoundsSlab* slabs = nullptr) : quiet_slabs(slabs) {}

    void add_to_layer_locked(Renderer* r, int layer) {
        auto& bucket = by_layer[layer];
        r->active_slot = int32_t(bucket.size());
        r->active_layer = int8_t(layer);
        bucket.push_back(r);
        ++layer_struct_gen[layer];
        non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) | (1u << layer),
                             std::memory_order_release);
        if (quiet_slabs && quiet_slabs[layer].built) {
            QuietBoundsSlab& slab = quiet_slabs[layer];
            r->quiet_slab_slot = QuietBoundsSlab::encode_dynamic_slot(slab.dynamic.size());
            slab.dynamic.push_back(r);
            if (r->class_id == ClassID::SpriteRenderer)
                static_cast<SpriteRenderer*>(r)->cull_cache.set_in_quiet_slab(false);
            else if (r->class_id == ClassID::MeshRenderer)
                static_cast<MeshRenderer*>(r)->cull_cache.in_quiet_slab = false;
        } else {
            QuietBoundsSlab::clear_renderer_slab_state(r);
        }
    }

    void remove_locked(Renderer* r) {
        if (!r || r->active_slot < 0) return;
        const int layer = r->active_layer;
        auto& bucket = by_layer[layer];
        const size_t idx = size_t(r->active_slot);
        Renderer* last = bucket.back();
        bucket[idx] = last;
        last->active_slot = int32_t(idx);
        bucket.pop_back();
        ++layer_struct_gen[layer];
        if (quiet_slabs && quiet_slabs[layer].built) {
            QuietBoundsSlab& slab = quiet_slabs[layer];
            const int32_t slot = r->quiet_slab_slot;
            if (slot > 0) {
                const size_t qi = QuietBoundsSlab::decode_quiet_slot(slot);
                if (qi < slab.quiet.size() && slab.quiet[qi].r == r) {
                    slab.quiet[qi].r = nullptr;
                    ++slab.tombstones;
                }
            } else if (slot < 0) {
                const size_t di = QuietBoundsSlab::decode_dynamic_slot(slot);
                if (di < slab.dynamic.size() && slab.dynamic[di] == r) {
                    Renderer* dlast = slab.dynamic.back();
                    slab.dynamic[di] = dlast;
                    dlast->quiet_slab_slot = slot;
                    slab.dynamic.pop_back();
                }
            }
            if (bucket.empty()) slab.release_memory_locked();
        }
        QuietBoundsSlab::clear_renderer_slab_state(r);
        if (bucket.empty()) {
            non_empty_mask.store(non_empty_mask.load(std::memory_order_relaxed) & ~(1u << layer),
                                 std::memory_order_release);
        }
        r->active_slot = -1;
        r->active_layer = -1;
    }

    void sync_locked(Renderer* r) {
        if (!r) return;
        GameObject* go = r->game_object;
        const bool want = !r->is_destroyed() && !r->persistent_asset && r->enabled && !r->force_rendering_off &&
                          go && !go->is_destroyed() && !go->persistent_asset && go->active_in_hierarchy();
        if (!want) {
            remove_locked(r);
            return;
        }
        const int layer = go->layer & 31;
        if (r->active_slot >= 0) {
            if (r->active_layer == layer) return;
            remove_locked(r);
        }
        add_to_layer_locked(r, layer);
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
                    !r->enabled || r->force_rendering_off || !go->active_in_hierarchy()) {
                    remove_locked(r);
                    continue;
                }
                const int target = go->layer & 31;
                if (target != layer) {
                    remove_locked(r);
                    add_to_layer_locked(r, target);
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

extern QuietBoundsSlab g_sprite_slabs[32];
extern QuietBoundsSlab g_mesh_slabs[32];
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
// Validates per-Transform `transform_version` + parent `world_ver` at most once per frame/pass (`pass_stamp`),
// avoiding matrix math and 40-byte local TRS comparisons for static transforms.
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
        enum class WorldKind : uint8_t { Unknown, Identity, Negative, Other };
        mutable WorldKind kind = WorldKind::Unknown;
        mutable bool invertible = false;  // valid when kind is known
        uint64_t local_ver = 0;  // Transform::transform_version snapshot at last validation
    };
    static_assert(sizeof(HotEntry) <= (sizeof(void*) == 4 ? 40 : 48), "HotEntry size budget");
    std::vector<HotEntry> hot;
    std::vector<Matrix4> worlds;      // cold: parallel to `hot`, untouched on static culled hits
    std::vector<Matrix4> world_invs;  // lazily populated parallel to `worlds` via world_inv_at()
    std::vector<uint32_t> inv_vers;   // world_ver matching world_invs[idx] (0 = stale)
    std::vector<uint32_t> free_slots; // recycled in-place by sweep_stale() so live indices never move
    std::unordered_map<const Transform*, uint32_t> fallback_slots;  // only used by nested non-shared cache
    bool use_inline_slots = false;
    bool invalidated_in_pass = false;
    uint32_t pass_stamp = 1;
    uint32_t passes_since_sweep = 0;
    // Only inline caches publish cross-pass validity. Unique tokens also isolate test
    // caches and reconstructed caches at the same address. Reset never visits retired keys.
    static uint32_t new_inline_epoch() {
        static uint32_t epoch = 0;
        if (++epoch == 0) ++epoch;
        return epoch;
    }
    uint32_t tcache_epoch = 1;
    uint64_t validation_token() const { return use_inline_slots ? (uint64_t(tcache_epoch) << 32) | pass_stamp : 0; }
    int64_t last_frame_stamp = 0;
    uint64_t last_transform_gen = 0;
    uint64_t last_ui_transform_gen = 0;

    explicit TransformWorldCache(bool inline_slots = false) : use_inline_slots(inline_slots) {
        if (inline_slots) tcache_epoch = new_inline_epoch();
    }

    TransformWorldCache(const TransformWorldCache&) = delete;
    TransformWorldCache& operator=(const TransformWorldCache&) = delete;

    void reset_all() {
        hot.clear();
        worlds.clear();
        world_invs.clear();
        inv_vers.clear();
        free_slots.clear();
        fallback_slots.clear();
        invalidated_in_pass = false;
        passes_since_sweep = 0;
        last_frame_stamp = 0;
        last_transform_gen = 0;
        last_ui_transform_gen = 0;
        if (++pass_stamp == 0) pass_stamp = 1;
        if (use_inline_slots) tcache_epoch = new_inline_epoch();
        else if (++tcache_epoch == 0) tcache_epoch = 1;
    }

    void sweep_stale() {
        const uint32_t n = uint32_t(hot.size());
        bool freed = false;
        for (uint32_t i = 0; i < n; ++i) {
            HotEntry& e = hot[i];
            if (e.key && (pass_stamp - e.checked_stamp > 256u)) {
                if (!use_inline_slots) {
                    auto it = fallback_slots.find(e.key);
                    if (it != fallback_slots.end() && it->second == i) fallback_slots.erase(it);
                }
                e.key = nullptr;
                e.parent = nullptr;
                e.creation = 0;
                e.world_ver = 0;
                e.checked_stamp = 0;
                e.parent_slot = kInvalid;
                e.local_ver = 0;
                free_slots.push_back(i);
                freed = true;
            }
        }
        if (freed && use_inline_slots) tcache_epoch = new_inline_epoch();
    }

    // Bumps `pass_stamp` in place without clearing `hot`/`worlds` (preserving existing
    // `Drawable::world_idx` indices) whenever transforms changed mid-pass (e.g. inside
    // OnBecameVisible / OnWillRenderObject / OnPreRender). Subsequent `resolve_idx()` calls
    // re-check `local_ver == transform_version` in O(1) and only recompute moved transforms.
    // Marks `invalidated_in_pass` so post-cull passes (shadows, skinning, sprite masks) do not
    // mutate `worlds[world_idx]` between depth submission and color draw.
    void invalidate_checked_stamp() {
        const uint64_t tgen = transform_change_generation();
        const uint64_t ui_tgen = ui_transform_change_generation();
        if (tgen == last_transform_gen && ui_tgen == last_ui_transform_gen) return;
        last_transform_gen = tgen;
        last_ui_transform_gen = ui_tgen;
        invalidated_in_pass = true;
        if (++pass_stamp == 0) {
            if (use_inline_slots) tcache_epoch = new_inline_epoch();
            for (HotEntry& e : hot) e.checked_stamp = 0;
            pass_stamp = 1;
        }
    }

    // Returns true when `defer_sweep` is true and a stale-slot sweep is due (caller must run sweep_stale()).
    bool begin_pass(bool persistent, int64_t frame_stamp, bool allow_reset_or_sweep = true,
                    bool defer_sweep = false) {
        const uint64_t tgen = transform_change_generation();
        const uint64_t ui_tgen = ui_transform_change_generation();
        invalidated_in_pass = false;
        if (!persistent) {
            if (allow_reset_or_sweep) {
                reset_all();
            } else if (++pass_stamp == 0) {
                if (use_inline_slots) tcache_epoch = new_inline_epoch();
                for (HotEntry& e : hot) e.checked_stamp = 0;
                pass_stamp = 1;
            }
            last_transform_gen = tgen;
            last_ui_transform_gen = ui_tgen;
            return false;
        }
        if (frame_stamp > 0 && frame_stamp == last_frame_stamp && tgen == last_transform_gen &&
            ui_tgen == last_ui_transform_gen) {
            return false;  // same render_frame() and no Transform changed between cameras: keep pass_stamp
        }
        last_frame_stamp = frame_stamp;
        last_transform_gen = tgen;
        last_ui_transform_gen = ui_tgen;
        if (++pass_stamp == 0) {
            if (allow_reset_or_sweep) {
                reset_all();
                last_transform_gen = tgen;
                last_ui_transform_gen = ui_tgen;
                return false;
            }
            if (use_inline_slots) tcache_epoch = new_inline_epoch();
            for (HotEntry& e : hot) e.checked_stamp = 0;
            pass_stamp = 1;
        }
        if (allow_reset_or_sweep) {
            if (passes_since_sweep < 256u) ++passes_since_sweep;
            if (passes_since_sweep >= 256u && hot.size() > 4096u) {
                passes_since_sweep = 0;
                if (defer_sweep) return true;
                sweep_stale();
            }
        }
        return false;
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

    // Read-only check that `t` and every ancestor still match their cull-time transform_version,
    // parent link, and world_ver snapshot without mutating `hot`/`worlds` or allocating slots during draw_scene_list().
    bool chain_unchanged_since_cull(const Transform* t, uint32_t cull_stamp = 0u, bool check_leaf_stamp = true) const {
        if (!t) return false;
        const uint32_t expected_stamp = cull_stamp ? cull_stamp : pass_stamp;
        int depth = 0;
        for (const Transform* cur = t; cur; cur = cur->parent) {
            if (++depth > 256 || cur->is_destroyed() || cur->class_id == ClassID::RectTransform) return false;
            const uint32_t s = lookup_slot(cur);
            if (s == kInvalid) return false;
            const HotEntry& e = hot[s];
            // Cross-frame hits stamp just the leaf. The local and parent snapshots
            // below still validate the whole chain, including unstamped ancestors.
            if (check_leaf_stamp && cur == t && e.checked_stamp != expected_stamp && e.checked_stamp != pass_stamp)
                return false;
            if (e.parent != cur->parent) return false;
            if (e.local_ver != cur->transform_version) return false;
            if (cur->parent) {
                if (e.parent_slot >= hot.size() || hot[e.parent_slot].key != cur->parent ||
                    hot[e.parent_slot].creation != cur->parent->creation ||
                    hot[e.parent_slot].world_ver != e.parent_ver)
                    return false;
            }
        }
        return true;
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
        if (use_inline_slots) {
            t->world_cache_flags_ &= ~Transform::kTcacheWorldValid;
            t->render_world_slot = idx;
            t->render_world_epoch = tcache_epoch;
        } else {
            fallback_slots[t] = idx;
        }
        return idx;
    }

    uint32_t bump_ver() {
        // Monotonic across all TransformWorldCache instances (including nested non-shared cameras) so a fresh
        // nested cache cannot assign a world_ver that collides with a SpriteRenderer::CullCache entry.
        static uint32_t g_next_world_ver = 1;
        uint32_t v = ++g_next_world_ver;
        if (v == 0) v = ++g_next_world_ver;
        return v;
    }

    uint32_t update_slot(uint32_t idx, const Transform* t, uint32_t parent_idx) {
        HotEntry& e = hot[idx];
        const Transform* p = t->parent;
        const uint32_t pver = (parent_idx != kInvalid) ? hot[parent_idx].world_ver : 0u;
        const bool is_rt = (t->class_id == ClassID::RectTransform);
        const uint64_t lver = t->transform_version;
        // update_slot runs bottom-up. A valid parent has already marked every ancestor,
        // and a RectTransform breaks the chain because layout can move it independently.
        if (use_inline_slots) {
            t->render_world_slot = idx;
            t->render_world_epoch = tcache_epoch;
            if (!is_rt && (!p || (p->world_cache_flags_ & Transform::kTcacheWorldValid)))
                t->world_cache_flags_ |= Transform::kTcacheWorldValid | Transform::kSubtreeHasCache;
            else
                t->world_cache_flags_ &= ~Transform::kTcacheWorldValid;
        }
        if (!is_rt && e.world_ver != 0u && e.parent == p && (!p || e.parent_ver == pver) && e.local_ver == lver) {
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
        e.local_ver = lver;
        if (!same_mat) {
            worlds[idx] = new_world;
            e.sprite_matrix = SpriteMatrix::Unknown;
            e.kind = HotEntry::WorldKind::Unknown;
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

    // Read-only inline validation for stationary transforms across passes/frames.
    // Returns the live slot index if `t` and every ancestor are guaranteed unchanged in this
    // inline cache epoch without dirtying HotEntry::checked_stamp (so culled objects stay read-only).
    uint32_t inline_valid_slot(const Transform* t) const {
        if (!use_inline_slots || !t) return kInvalid;
        if (t->render_world_epoch != tcache_epoch ||
            !(t->world_cache_flags_ & Transform::kTcacheWorldValid))
            return kInvalid;
        const uint32_t s = t->render_world_slot;
        if (s >= hot.size()) return kInvalid;
        const HotEntry& e = hot[s];
        if (e.key != t || e.creation != t->creation ||
            e.local_ver != t->transform_version || e.parent != t->parent)
            return kInvalid;
        return s;
    }

    void stamp_slot(uint32_t idx) { hot[idx].checked_stamp = pass_stamp; }

    uint32_t resolve_idx(const Transform* t) {
        // Fast path 1: already validated in this camera pass (or earlier camera in same frame).
        const uint32_t hit = lookup_slot(t);
        if (hit != kInvalid) {
            HotEntry& e = hot[hit];
            if (e.checked_stamp == pass_stamp) return hit;
            if (use_inline_slots && t->render_world_epoch == tcache_epoch &&
                (t->world_cache_flags_ & Transform::kTcacheWorldValid) &&
                e.local_ver == t->transform_version && e.parent == t->parent) {
                e.checked_stamp = pass_stamp;
                return hit;
            }
        }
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
    // Classify on the render thread, including skin roots and ancestors before worker dispatch.
    // Keep winding independent of invertibility for negative subnormal determinants.
    HotEntry::WorldKind world_kind(uint32_t idx) const {
        using Kind = HotEntry::WorldKind;
        if (idx == kInvalid) return Kind::Identity;
        const auto& e = hot[idx];
        if (e.kind == Kind::Unknown) {
            const Matrix4& m = worlds[idx];
            const bool identity = m.is_identity();
            const float det = identity ? 1.0f : matrix_det3(m);
            e.invertible = std::isfinite(det) && std::fabs(det) >= FLT_MIN;
            e.kind = identity ? Kind::Identity : det < 0.0f ? Kind::Negative : Kind::Other;
        }
        return e.kind;
    }
    bool invertible_at(uint32_t idx) const {
        if (idx == kInvalid) return true;
        world_kind(idx);
        return hot[idx].invertible;
    }
    bool is_identity_at(uint32_t idx) const { return world_kind(idx) == HotEntry::WorldKind::Identity; }
    bool neg_det_at(uint32_t idx) const { return world_kind(idx) == HotEntry::WorldKind::Negative; }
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
    // A mixed-queue mesh still has exactly one primary entry for visibility and depth.
    bool extra_queue = false;
    bool split_queue = false;
    Object* obj = nullptr;
    uint32_t world_idx = 0;  // index into `tcache.worlds` / `tcache.hot` for SpriteR / MeshR / ShapeR
    uint32_t sub = 0;        // TilemapR: tile index or Tilemap::kNone; MeshR: render queue for this entry

    // Depth submission walks every submesh, including opaque submeshes
    // when the renderer's first material is transparent.
    bool primary_mesh() const { return kind == MeshR && !extra_queue; }

    Drawable() = default;
    Drawable(Kind k, bool trans, Object* object, uint32_t world = 0, uint32_t index = 0, bool extra = false)
        : kind(k), transparent(trans), extra_queue(extra), split_queue(extra), obj(object), world_idx(world), sub(index) {}
};

// Shared submission for the camera and its directional shadow map.
void draw_mesh_renderer(const Renderer* renderer, const Matrix4& world, TransformWorldCache* tcache = nullptr,
                        uint32_t world_idx = TransformWorldCache::kInvalid);
// Fast shadow-caster submission (reuses precomputed world/inverse/det3 and optional skinned stream).
void draw_mesh_renderer_shadow(const Renderer* renderer, const Matrix4& world, const Matrix4* world_inv,
                               const float* precomputed_det3, int casting_mode,
                               const gfx::VertexStream* preskinned = nullptr);
// Opaque camera-depth pass submission for DepthTextureMode.Depth (shares per-frame skinning cache).
void draw_mesh_renderer_depth(const Renderer* renderer, const Matrix4& world,
                              TransformWorldCache* tcache = nullptr,
                              uint32_t world_idx = TransformWorldCache::kInvalid);
void preskin_visible_skinned_meshes(const std::vector<Drawable>& list, TransformWorldCache& tcache);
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
struct CameraDepthMesh {
    const Renderer* renderer;
    Matrix4 world;
};
bool material_has_opaque_shadow_caster(const Material* material);
// Standard transparency has a dithered shadow pass even above the opaque queue.
bool material_has_dithered_shadow_caster(const Material* material);
void collect_camera_depth_meshes(const Camera* cam, std::vector<CameraDepthMesh>& out);

// Culled visible drawable list for the camera currently inside render_camera_scene_components()'s
// after_cull callback (null outside it). Lets camera_needs_legacy_prepass_targets() inspect only
// renderers visible to `g_cull_visible_cam` instead of scanning every renderer in the scene.
extern const Camera* g_cull_visible_cam;
extern const std::vector<Drawable>* g_cull_visible_list;
extern TransformWorldCache* g_cull_visible_tcache;
TransformWorldCache* clean_visible_tcache(const Camera* cam);

// Draws `cam`'s sorted scene `list` (sprite.cpp), batching what it can, under the SpriteMasks the camera sees.
// `mask` is the culling mask the list was culled with; `cam_forward` is the camera's forward axis.
// `need_prepass` is true when Legacy Deferred prepass targets are active for this camera.
// `has_opaque_static_batch` may be false only when no opaque MeshRenderer in `list` has `batch_count > 0`.
void draw_scene_list(Camera* cam, uint32_t mask, std::vector<Drawable>& list, TransformWorldCache& tcache,
                     const Vector3& cam_forward, bool use_fast, bool use_shared, bool need_prepass = true,
                     bool has_opaque_static_batch = true, uint8_t kind_mask = 0xffu);

// Active sprite cull-bounds cache during draw_scene_list(): lets object_lights() reuse
// SpriteRenderer::cull_cache.(wc, we) validated by cull_sprites() without recomputing transforms.
struct SpriteBoundsCacheContext {
    const TransformWorldCache* tcache = nullptr;
    uint64_t tgen = 0;
    uint64_t ui_tgen = 0;
    uint32_t cull_pass_stamp = 0;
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

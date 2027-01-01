#include "core/object.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "animation/objects.h"
#include "core/animation_curve.h"
#include "core/cond_var.h"
#include "core/det_math.h"
#include "core/gradient.h"
#include "core/log.h"
#include "core/native_handle_table.h"
#include "core/profile.h"
#include "core/rect_offset.h"
#include "player/director.h"
#include "core/mutex.h"

namespace radical {

namespace {

// Ref-counted intern pool for CompactName: repeated scene/prefab names share one heap block, and
// entries are freed when their last CompactName drops them. Allocated once and intentionally
// leaked at process exit so static destruction order cannot race with global/test Objects.
struct NameInternPool {
    platform::Mutex mtx;
    std::unordered_map<std::string_view, CompactName::Entry*> by_text;
};

NameInternPool& name_pool() {
    static NameInternPool* p = new NameInternPool();
    return *p;
}

}  // namespace

CompactName::Entry* CompactName::intern_acquire(const char* s, size_t n) {
    if (!s || n == 0) return nullptr;
    NameInternPool& pool = name_pool();
    std::lock_guard<platform::Mutex> lock(pool.mtx);
    std::string_view sv(s, n);
    if (auto it = pool.by_text.find(sv); it != pool.by_text.end()) {
        Entry* cur = it->second;
        // Increment only while refs > 0; an entry at 0 is dying and owned by its releasing thread,
        // so it must never be revived (otherwise two threads could race to free the same entry).
        uint32_t c = cur->refs.load(std::memory_order_relaxed);
        while (c > 0) {
            if (cur->refs.compare_exchange_weak(c, c + 1, std::memory_order_acq_rel, std::memory_order_relaxed))
                return cur;
        }
        // cur is dying (refs == 0): detach it from the table and insert a fresh Entry below.
        // Its releasing thread still owns freeing cur and will see the table no longer points to cur.
        pool.by_text.erase(it);
    }
    const size_t bytes = offsetof(Entry, data) + n + 1;
    auto* e = static_cast<Entry*>(std::malloc(bytes));
    if (!e) throw std::bad_alloc();
    new (&e->refs) std::atomic<uint32_t>(1);
    e->len = uint32_t(n);
    std::memcpy(e->data, s, n);
    e->data[n] = '\0';
    try {
        pool.by_text.emplace(std::string_view(e->data, e->len), e);
    } catch (...) {
        std::free(e);
        throw;
    }
    return e;
}

CompactName::Entry* CompactName::intern_retain(Entry* e) {
    if (!e) return nullptr;
    e->refs.fetch_add(1, std::memory_order_relaxed);
    return e;
}

void CompactName::intern_release(Entry* e) {
    if (!e) return;
    if (e->refs.fetch_sub(1, std::memory_order_acq_rel) > 1) return;
    // Exactly one thread observes the 1 -> 0 transition and owns freeing `e`.
    {
        NameInternPool& pool = name_pool();
        std::lock_guard<platform::Mutex> lock(pool.mtx);
        if (auto it = pool.by_text.find(std::string_view(e->data, e->len));
            it != pool.by_text.end() && it->second == e) {
            pool.by_text.erase(it);
        }
    }
    std::free(e);
}

namespace {

// The object tables, protected by g_objects_mutex (icalls and stub placeholders can run on worker threads).
// Every fresh slot n gets the run-time instance id -(n + 1), which finds g_slots[n] directly without a map
// entry while no slots have been reused. Runtime ids are assigned from a single strictly decreasing counter
// (g_next_runtime_id: -1, -2, -3, ...) whether a slot is fresh or reused, so creation order is preserved in
// instance_id comparisons and reused slots never collide with stale ids or invert relative ordering across
// g_free_slots boundaries. Objects whose id differs from -(slot + 1) are indexed in g_recycled_pages / g_moved.
// g_live answers "is this pointer a live object" for m_CachedPtr values; g_classes lists each class's live
// objects with O(1) swap-and-pop removal via Object::class_index.
platform::Mutex g_objects_mutex;
platform::CondVar g_snapshot_cv;
size_t g_active_snapshots = 0;
size_t g_blocked_snapshots = 0;  // snapshots held by threads currently blocked inside begin_destroy()
size_t g_destroy_waiters = 0;
size_t g_main_snapshot_depth = 0;
thread_local size_t t_snapshot_depth = 0;
size_t& current_snapshot_depth(bool on_main) { return on_main ? g_main_snapshot_depth : t_snapshot_depth; }
std::atomic<bool> g_allow_destroy_under_snapshot_for_test{false};
std::vector<Object*> g_slots;
std::vector<uint32_t> g_free_slots;
// Per-tag_id buckets of live GameObjects for non-zero tags (id 0 "Untagged" is not bucketed so untagged
// create/destroy pays zero index cost). Protected by g_objects_mutex; O(1) swap-and-pop via tag_index_slot_.
std::vector<std::vector<Object*>> g_tag_buckets;
size_t g_live_count = 0;
std::atomic<uint32_t> g_next_creation{0};
int32_t g_next_runtime_id = -1;

// Sparse 2-level paged array for monotonic dense instance IDs (positive even persistent IDs from
// assets::finish() and negative runtime IDs from g_next_runtime_id whose slot was reused). Empty 8 KiB pages are freed
// immediately when their last occupant is destroyed, so repeated scene reloads never accumulate dead slots.
struct PagedObjectTable {
    static constexpr size_t kPageShift = 10;
    static constexpr size_t kPageSize = size_t(1) << kPageShift;
    static constexpr size_t kPageMask = kPageSize - 1;
    struct Page {
        uint16_t live = 0;
        Object* entries[kPageSize] = {};
    };
    std::vector<std::unique_ptr<Page>> pages;
    size_t live_count = 0;
    size_t page_count = 0;
    size_t high_water_pages = 0;

    Object* find(size_t idx) const {
        const size_t p = idx >> kPageShift;
        if (p >= pages.size() || !pages[p]) return nullptr;
        return pages[p]->entries[idx & kPageMask];
    }
    bool can_hold(size_t idx) const {
        const size_t p = idx >> kPageShift;
        // Reject sparse/arbitrary test IDs far past the high-water frontier so they fall back to g_moved,
        // while keeping paged storage active after large scenes unload and pop empty trailing pages.
        return p <= high_water_pages + 64;
    }
    void insert(size_t idx, Object* o) {
        const size_t p = idx >> kPageShift;
        const size_t off = idx & kPageMask;
        if (p >= pages.size()) {
            pages.resize(p + 1);
            if (pages.size() > high_water_pages) high_water_pages = pages.size();
        }
        if (!pages[p]) {
            pages[p] = std::make_unique<Page>();
            page_count++;
        }
        Object*& slot_ref = pages[p]->entries[off];
        if (!slot_ref) {
            pages[p]->live++;
            live_count++;
        }
        slot_ref = o;
    }
    bool erase(size_t idx, Object* o) {
        const size_t p = idx >> kPageShift;
        if (p >= pages.size() || !pages[p]) return false;
        const size_t off = idx & kPageMask;
        if (pages[p]->entries[off] != o) return false;
        pages[p]->entries[off] = nullptr;
        live_count--;
        if (--pages[p]->live == 0) {
            pages[p].reset();
            page_count--;
            while (!pages.empty() && !pages.back()) pages.pop_back();
        }
        return true;
    }
    void add_memory(HeapBytes& h) const {
        h.add(pages.capacity() * sizeof(std::unique_ptr<Page>));
        h.add_repeated(page_count, sizeof(Page));
    }
};

PagedObjectTable g_persistent_pages;  // id > 0 && (id & 1) == 0 -> idx = (id >> 1) - 1
PagedObjectTable g_recycled_pages;    // negative moved runtime id -> idx = -id - 1
std::unordered_map<int32_t, Object*> g_moved;
std::unordered_map<int32_t, std::vector<Object*>> g_classes;

// Open addressing (linear probing, backward-shift deletion) over object pointers.
// 70% max load factor with 1.5x growth and Lemire fast-range indexing keeps probe chains short
// while avoiding 2x overshoot on large scenes.
struct PointerSet {
    std::vector<const Object*> slots;
    size_t used = 0;
    static uint32_t hash(const Object* p) {
        uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(p)) >> 3;
        x *= 0x9E3779B97F4A7C15ull;
        return uint32_t((x ^ (x >> 29)) >> 32);
    }
    size_t home_of(const Object* p) const {
        return size_t((uint64_t(hash(p)) * uint64_t(slots.size())) >> 32);
    }
    size_t next_idx(size_t i) const { return (i + 1 == slots.size()) ? 0 : (i + 1); }
    void insert(const Object* p) {
        if ((used + 1) * 10 > slots.size() * 7) {
            const size_t next_cap = slots.empty() ? 1024 : (slots.size() + (slots.size() >> 1));
            std::vector<const Object*> grown(next_cap, nullptr);
            std::vector<const Object*> old;
            old.swap(slots);
            slots.swap(grown);
            for (const Object* o : old)
                if (o) place(o);
        }
        place(p);
        used++;
    }
    void place(const Object* p) {
        size_t i = home_of(p);
        while (slots[i]) i = next_idx(i);
        slots[i] = p;
    }
    bool contains(const Object* p) const {
        if (slots.empty()) return false;
        for (size_t i = home_of(p); slots[i]; i = next_idx(i))
            if (slots[i] == p) return true;
        return false;
    }
    void erase(const Object* p) {
        if (slots.empty()) return;
        const size_t cap = slots.size();
        size_t i = home_of(p);
        while (slots[i] && slots[i] != p) i = next_idx(i);
        if (!slots[i]) return;
        for (size_t j = next_idx(i); slots[j]; j = next_idx(j)) {
            size_t home = home_of(slots[j]);
            size_t dist_home = (j >= home) ? (j - home) : (cap - home + j);
            size_t dist_hole = (j >= i) ? (j - i) : (cap - i + j);
            if (dist_home >= dist_hole) {
                slots[i] = slots[j];
                i = j;
            }
        }
        slots[i] = nullptr;
        used--;
    }
};
PointerSet g_live;
// Start epochs at 1 so zero-initialized cache entries never match.
//
// Main-thread lookup cache ownership & lifetime contract:
// - The main thread owns g_main_cache exclusively (no worker ever reads or writes g_main_cache).
// - In production, Objects are freed only via flush_graveyard() on the main thread and re-IDed only
//   via assets::adopt() on the main thread, so main-thread cache hits are single-threaded with respect
//   to frees and re-IDs. flush_graveyard() refuses off-main execution (deferring to the main thread),
//   and off-main begin_destroy() / set_instance_id() log a one-time warning and bump g_main_*_epoch.
// - Main-thread lookups match the entry in g_main_cache first and then compare its stored 32-bit epoch
//   against g_main_*_epoch.load(relaxed): on a hit we only return the already-cached main-thread pointer
//   (no off-main side effects to acquire), and on a miss we immediately acquire g_objects_mutex. Using a
//   32-bit relaxed atomic avoids ARMv7's 64-bit ldrexd/clrex + dmb ish on every object_from_ptr().
// - Worker threads bypass g_main_cache (no worker TLS epoch cache) and validate directly under
//   g_objects_mutex so a paused worker can never return a stale epoch-cached object after a main-thread
//   destroy or re-ID.
std::atomic<uint32_t> g_main_destroy_epoch{1};
std::atomic<uint32_t> g_main_id_epoch{1};

// Under g_objects_mutex: bumps a 32-bit invalidation epoch, skipping 0 (the empty-entry sentinel).
void bump_epoch32_locked(std::atomic<uint32_t>& ep) noexcept {
    uint32_t next = ep.load(std::memory_order_relaxed) + 1u;
    if (next == 0) next = 1u;
    ep.store(next, std::memory_order_release);
}
std::atomic<uint64_t> g_object_retire_epoch{1};
std::atomic<uint64_t> g_anim_retire_epoch{1};
std::atomic<uint64_t> g_cull_retire_epoch{1};
std::atomic<uint64_t> g_anim_asset_retire_epoch{1};
std::atomic<uint64_t> g_sprite_retire_epoch{1};
std::atomic<uint64_t> g_texture_asset_retire_epoch{1};
std::atomic<uint64_t> g_physics3d_retire_epoch{1};

constexpr bool is_physics3d_retire_class(ClassID cid) noexcept {
    switch (cid) {
        case ClassID::Transform:
        case ClassID::RectTransform:
        case ClassID::GameObject:
        case ClassID::Rigidbody:
        case ClassID::MeshCollider:
        case ClassID::BoxCollider:
        case ClassID::ConstantForce:
        case ClassID::PhysicsMaterial:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
        case ClassID::CharacterController:
        case ClassID::CharacterJoint:
        case ClassID::Mesh:
        case ClassID::MonoBehaviour:
            return true;
        default:
            return false;
    }
}
std::atomic<uint64_t> g_instance_id_change_epoch{1};
std::atomic<uint64_t> g_compact_name_rename_epoch{1};
std::atomic<uint64_t> g_compact_name_any_write_epoch{1};
std::atomic<uint64_t> g_mesh_cull_epoch{1};
std::atomic<uint64_t> g_cull_graveyard_epoch{1};
std::atomic<uint64_t> g_live_classes_generation{1};
std::atomic<uint64_t> g_managed_class_epoch{1};
std::atomic<uint32_t> g_quiet_transform_gen{1};
std::atomic<uint64_t> g_bone_transform_gen{1};
std::atomic<uint64_t> g_joint2d_transform_gen{1};

template <size_t Bits>
size_t hash_ptr_bits(const Object* p) {
    if constexpr (sizeof(uintptr_t) == 4) {
        // Heap allocations on 32-bit targets (including PS Vita) are 8-byte aligned.
        const uint32_t x = uint32_t(reinterpret_cast<uintptr_t>(p)) >> 3;
        return size_t((x * 2654435761u) >> (32 - Bits));
    } else {
        const uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(p)) >> 4;
        return size_t((x * 11400714819323198485ull) >> (64 - Bits));
    }
}

// Main-thread object validation and instance-id cache: compact set-associative tables sized to stay a
// small fraction of Vita's 256 KiB L2 cache while holding large 3D scenes/skeletons without thrashing
// into g_objects_mutex (live: 512 sets x 6 ways = 3,072 live pointers, 16 KiB on Vita; ids: 128 sets
// x 2 ways = 256 id entries, 4 KiB on Vita). Each set fits in one L1D cache line (32 B on 32-bit ARMv7,
// 64 B on 64-bit x86_64).
struct MainObjectCache {
    static constexpr size_t kLiveBits = 9;
    static constexpr size_t kLiveSets = size_t(1) << kLiveBits;  // 512 sets x 6 ways = 3072 live entries (16 KiB on Vita)
    static constexpr size_t kLiveWays = 6;
    static constexpr size_t kIdBits = 7;
    static constexpr size_t kIdSets = size_t(1) << kIdBits;  // 128 sets x 2 ways = 256 id entries (4 KiB on Vita)
    static constexpr size_t kIdWays = 2;
    static constexpr size_t kSetAlign = sizeof(void*) == 4 ? 32 : 64;

    struct alignas(kSetAlign) LiveSet {
        Object* ptr[kLiveWays] = {};
        uint32_t epoch = 0;
        uint8_t next_way = 0;
    };
    struct alignas(kSetAlign) IdSet {
        uint32_t epoch = 0;
        Object* ptr[kIdWays] = {};
        int32_t id[kIdWays] = {};
        uint8_t next_way = 0;
    };

    LiveSet live[kLiveSets] = {};
    IdSet ids[kIdSets] = {};

    static size_t live_index(const Object* p) { return hash_ptr_bits<kLiveBits>(p); }
    static size_t id_index(int32_t id) { return size_t((uint32_t(id) * 2654435761u) >> (32 - kIdBits)); }

    bool find_live_entry(const Object* o, uint32_t& out_epoch) const {
        const LiveSet& s = live[live_index(o)];
        if (s.ptr[0] == o || s.ptr[1] == o || s.ptr[2] == o || s.ptr[3] == o || s.ptr[4] == o || s.ptr[5] == o) {
            out_epoch = s.epoch;
            return true;
        }
        return false;
    }

    void insert_live(Object* o, uint32_t ep) {
        LiveSet& s = live[live_index(o)];
        if (s.epoch != ep) {
            s.ptr[0] = o;
            for (size_t w = 1; w < kLiveWays; w++) s.ptr[w] = nullptr;
            s.epoch = ep;
            s.next_way = 1;
            return;
        }
        size_t empty = kLiveWays;
        for (size_t w = 0; w < kLiveWays; w++) {
            if (s.ptr[w] == o) return;
            if (!s.ptr[w] && empty == kLiveWays) empty = w;
        }
        if (empty < kLiveWays) {
            s.ptr[empty] = o;
            return;
        }
        const uint8_t victim = s.next_way;
        s.ptr[victim] = o;
        s.next_way = uint8_t(victim + 1u < kLiveWays ? victim + 1u : 0u);
    }

    void evict_live(const Object* o) {
        LiveSet& s = live[live_index(o)];
        for (size_t w = 0; w < kLiveWays; w++) {
            if (s.ptr[w] == o) s.ptr[w] = nullptr;
        }
    }

    Object* lookup_id_entry(int32_t id, uint32_t& out_epoch) const {
        const IdSet& s = ids[id_index(id)];
        if (s.id[0] == id) {
            out_epoch = s.epoch;
            return s.ptr[0];
        }
        if (s.id[1] == id) {
            out_epoch = s.epoch;
            return s.ptr[1];
        }
        return nullptr;
    }

    void insert_id(int32_t id, Object* o, uint32_t ep) {
        IdSet& s = ids[id_index(id)];
        if (s.epoch != ep) {
            s.epoch = ep;
            s.id[0] = id;
            s.ptr[0] = o;
            s.id[1] = 0;
            s.ptr[1] = nullptr;
            s.next_way = 1;
            return;
        }
        if (s.id[0] == id) {
            s.ptr[0] = o;
            return;
        }
        if (s.id[1] == id) {
            s.ptr[1] = o;
            return;
        }
        if (s.id[0] == 0) {
            s.id[0] = id;
            s.ptr[0] = o;
            return;
        }
        if (s.id[1] == 0) {
            s.id[1] = id;
            s.ptr[1] = o;
            return;
        }
        const uint8_t victim = s.next_way & 1u;
        s.id[victim] = id;
        s.ptr[victim] = o;
        s.next_way = uint8_t(victim ^ 1u);
    }

    void evict_id(int32_t id) {
        IdSet& s = ids[id_index(id)];
        if (s.id[0] == id) {
            s.id[0] = 0;
            s.ptr[0] = nullptr;
        }
        if (s.id[1] == id) {
            s.id[1] = 0;
            s.ptr[1] = nullptr;
        }
    }
};
static_assert(sizeof(MainObjectCache::LiveSet) == MainObjectCache::kSetAlign, "LiveSet fits in one cache line");
static_assert(sizeof(MainObjectCache::IdSet) == MainObjectCache::kSetAlign, "IdSet fits in one cache line");

MainObjectCache g_main_cache;

void cache_live_object(Object* o) {
    if (profile::on_main()) g_main_cache.insert_live(o, g_main_destroy_epoch.load(std::memory_order_relaxed));
}

void evict_main_live(const Object* o) { g_main_cache.evict_live(o); }

void evict_main_id(int32_t id) { g_main_cache.evict_id(id); }

std::atomic<ObjectDestroyHook> g_destroy_hook{nullptr};
std::atomic<ObjectRetireHook> g_retire_hook{nullptr};
constexpr size_t kMaxActivityHooks = 16;
platform::Mutex g_hooks_mutex;
std::atomic<GameObjectActivityHook> g_activity_hooks[kMaxActivityHooks] = {};
std::atomic<uint16_t> g_activity_hook_masks[kMaxActivityHooks] = {};
std::atomic<size_t> g_activity_hook_count{0};
std::atomic<ComponentAttachHook> g_component_attach_hooks[kMaxActivityHooks] = {};
std::atomic<size_t> g_component_attach_hook_count{0};
std::atomic<PlaceholderRetireHook> g_placeholder_retire_hooks[kMaxActivityHooks] = {};
std::atomic<size_t> g_placeholder_retire_hook_count{0};

uint16_t activity_observer_bit(const Component* c) {
    if (!c) return 0;
    switch (c->class_id) {
        case ClassID::SpriteRenderer: return GameObject::kObserverSpriteRenderer;
        case ClassID::MeshRenderer:
        case ClassID::SkinnedMeshRenderer:
        case ClassID::SpriteShapeRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
        case ClassID::TilemapRenderer:
        case ClassID::SpriteMask:
            return GameObject::kObserverSceneRenderer;
        case ClassID::Animator: return GameObject::kObserverAnimator;
        case ClassID::Animation: return GameObject::kObserverLegacyAnimation;
        case ClassID::Canvas: return GameObject::kObserverCanvas;
        case ClassID::Camera: return GameObject::kObserverCamera;
        case ClassID::Light: return GameObject::kObserverLight;
#ifdef RADICAL_PHYSICS3D
        case ClassID::MeshCollider:
        case ClassID::BoxCollider:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
        case ClassID::CharacterController:
        case ClassID::CharacterJoint:
            return GameObject::kObserverPhysics3D;
        case ClassID::Rigidbody:
            return GameObject::kObserverPhysics3D | GameObject::kObserverRigidbody;
#endif
        default: return 0;
    }
}

bool is_activity_observed_component(const Component* c) {
    return activity_observer_bit(c) != 0;
}

void notify_activity_changed(GameObject* go) {
    const uint16_t obs = go->activity_observer_mask();
    const size_t n = g_activity_hook_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; i++) {
        if ((g_activity_hook_masks[i].load(std::memory_order_relaxed) & obs) == 0) continue;
        if (GameObjectActivityHook hook = g_activity_hooks[i].load(std::memory_order_relaxed)) hook(go);
    }
}

void notify_component_attach(Component* c) {
    const size_t n = g_component_attach_hook_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; i++) {
        if (ComponentAttachHook hook = g_component_attach_hooks[i].load(std::memory_order_relaxed)) hook(c);
    }
}

void notify_placeholder_retire(Placeholder* p) {
    const size_t n = g_placeholder_retire_hook_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; i++) {
        if (PlaceholderRetireHook hook = g_placeholder_retire_hooks[i].load(std::memory_order_relaxed)) hook(p);
    }
}

// Graveyard: logically destroyed Objects wait here until a safe point (frame boundary or top-level
// scene load/unload) so raw Object* pointers held across managed callbacks remain valid to check
// `is_destroyed()` without use-after-free.
platform::Mutex g_graveyard_mutex;
std::vector<Object*> g_graveyard;
std::atomic<size_t> g_graveyard_count{0};
std::atomic<uint64_t> g_graveyard_flush_epoch{1};
std::atomic<GraveyardFlushHook> g_graveyard_flush_hook{nullptr};

int32_t slot_id(uint32_t s) { return -int32_t(s) - 1; }

// class_generation(): one counter per class id below kGenerations, one shared by the rest (the tilemap ids).
constexpr int32_t kGenerations = 512;
std::atomic<uint64_t> g_class_generations[kGenerations + 1];
std::atomic<uint64_t>& generation_of(ClassID id) {
    int32_t i = int32_t(id);
    return g_class_generations[(i >= 0 && i < kGenerations) ? i : kGenerations];
}

// One bounded lifecycle queue per (class, reader). FindObjectsByType and physics
// read MonoBehaviour changes on different schedules. Protected by g_objects_mutex.
constexpr size_t kMaxClassDeltaEvents = 4096;
struct ClassDeltaState {
    int32_t class_id = 0;
    bool overflow = false;
    const void* reader_tag = nullptr;
    std::vector<std::pair<Object*, bool>> events;
};
std::vector<ClassDeltaState> g_class_deltas;

void record_class_delta_locked(ClassID id, Object* o, bool added) noexcept {
    if (g_class_deltas.empty()) return;
    const int32_t cid = int32_t(id);
    for (ClassDeltaState& d : g_class_deltas) {
        if (d.class_id != cid || d.overflow) continue;
        if (d.events.size() >= kMaxClassDeltaEvents) {
            d.overflow = true;
            d.events.clear();
            continue;
        }
        try {
            d.events.emplace_back(o, added);
        } catch (...) {
            d.overflow = true;
            d.events.clear();
        }
    }
}

void drain_anim_curve_graveyard();
void drain_native_handle_graveyards();

bool persistent_id_index(int32_t id, size_t& idx) {
    if (id <= 0 || (id & 1) != 0) return false;
    idx = size_t(id >> 1) - 1;
    return true;
}

bool recycled_id_index(int32_t id, size_t& idx) {
    if (id >= 0) return false;
    idx = size_t(-int64_t(id) - 1);
    return true;
}

bool can_hold_runtime_id(size_t idx) {
    const size_t issued = size_t(-int64_t(g_next_runtime_id));
    return idx <= issued || g_recycled_pages.can_hold(idx);
}

// Under g_objects_mutex.
Object* find_object_locked(int32_t instance_id) {
    if (instance_id < 0) {
        const size_t n = size_t(-int64_t(instance_id) - 1);
        if (n < g_slots.size() && g_slots[n] && g_slots[n]->instance_id == instance_id) return g_slots[n];
        if (Object* o = g_recycled_pages.find(n)) return o;
    } else {
        size_t pidx = 0;
        if (persistent_id_index(instance_id, pidx)) {
            if (Object* o = g_persistent_pages.find(pidx)) return o;
        }
    }
    if (!g_moved.empty()) {
        auto it = g_moved.find(instance_id);
        if (it != g_moved.end()) return it->second;
    }
    return nullptr;
}

void insert_moved_locked(int32_t id, Object* o) {
    size_t idx = 0;
    if (persistent_id_index(id, idx) && g_persistent_pages.can_hold(idx)) {
        g_persistent_pages.insert(idx, o);
        return;
    }
    if (recycled_id_index(id, idx) && can_hold_runtime_id(idx)) {
        g_recycled_pages.insert(idx, o);
        return;
    }
    g_moved[id] = o;
}

void erase_moved_locked(int32_t id, Object* o) {
    size_t idx = 0;
    if (persistent_id_index(id, idx) && g_persistent_pages.erase(idx, o)) return;
    if (recycled_id_index(id, idx) && g_recycled_pages.erase(idx, o)) return;
    if (!g_moved.empty()) {
        auto it = g_moved.find(id);
        if (it != g_moved.end() && it->second == o) g_moved.erase(it);
    }
}

}  // namespace

const char* class_id_name(ClassID id) {
    switch (id) {
        case ClassID::Object: return "Object";
        case ClassID::GameObject: return "GameObject";
        case ClassID::Component: return "Component";
        case ClassID::Transform: return "Transform";
        case ClassID::Behaviour: return "Behaviour";
        case ClassID::Camera: return "Camera";
        case ClassID::Avatar: return "Avatar";
        case ClassID::AvatarMask: return "AvatarMask";
        case ClassID::AnimationClip: return "AnimationClip";
        case ClassID::AudioListener: return "AudioListener";
        case ClassID::AudioSource: return "AudioSource";
        case ClassID::AudioHighPassFilter: return "AudioHighPassFilter";
        case ClassID::AudioLowPassFilter: return "AudioLowPassFilter";
        case ClassID::AudioReverbZone: return "AudioReverbZone";
        case ClassID::AudioDistortionFilter: return "AudioDistortionFilter";
        case ClassID::AudioClip: return "AudioClip";
        case ClassID::AnimatorController: return "AnimatorController";
        case ClassID::Animator: return "Animator";
        case ClassID::Animation: return "Animation";
        case ClassID::MonoBehaviour: return "MonoBehaviour";
        case ClassID::MonoScript: return "MonoScript";
        case ClassID::AnimatorOverrideController: return "AnimatorOverrideController";
        case ClassID::AudioMixer: return "AudioMixer";
        case ClassID::AudioMixerGroup: return "AudioMixerGroup";
        case ClassID::AudioMixerSnapshot: return "AudioMixerSnapshot";
        case ClassID::RectTransform: return "RectTransform";
        case ClassID::PlayableDirector: return "PlayableDirector";
        case ClassID::TextAsset: return "TextAsset";
        case ClassID::AssetBundle: return "AssetBundle";
        case ClassID::Font: return "Font";
        case ClassID::Material: return "Material";
        case ClassID::MeshRenderer: return "MeshRenderer";
        case ClassID::SkinnedMeshRenderer: return "SkinnedMeshRenderer";
        case ClassID::Renderer: return "Renderer";
        case ClassID::Texture: return "Texture";
        case ClassID::Texture2D: return "Texture2D";
        case ClassID::Cubemap: return "Cubemap";
        case ClassID::MeshFilter: return "MeshFilter";
        case ClassID::Mesh: return "Mesh";
        case ClassID::Shader: return "Shader";
        case ClassID::RenderTexture: return "RenderTexture";
        case ClassID::SortingGroup: return "SortingGroup";
        case ClassID::SpriteRenderer: return "SpriteRenderer";
        case ClassID::Sprite: return "Sprite";
        case ClassID::CanvasRenderer: return "CanvasRenderer";
        case ClassID::Canvas: return "Canvas";
        case ClassID::CanvasGroup: return "CanvasGroup";
        case ClassID::SpriteMask: return "SpriteMask";
        case ClassID::Grid: return "Grid";
        case ClassID::TilemapRenderer: return "TilemapRenderer";
        case ClassID::SpriteShapeRenderer: return "SpriteShapeRenderer";
        case ClassID::LineRenderer: return "LineRenderer";
        case ClassID::TrailRenderer: return "TrailRenderer";
        case ClassID::Tilemap: return "Tilemap";
        case ClassID::CharacterJoint: return "CharacterJoint";
        case ClassID::ConstantForce: return "ConstantForce";
        case ClassID::Rigidbody: return "Rigidbody";
        case ClassID::Rigidbody2D: return "Rigidbody2D";
        case ClassID::CircleCollider2D: return "CircleCollider2D";
        case ClassID::PolygonCollider2D: return "PolygonCollider2D";
        case ClassID::BoxCollider2D: return "BoxCollider2D";
        case ClassID::PhysicsMaterial2D: return "PhysicsMaterial2D";
        case ClassID::CompositeCollider2D: return "CompositeCollider2D";
        case ClassID::EdgeCollider2D: return "EdgeCollider2D";
        case ClassID::CapsuleCollider2D: return "CapsuleCollider2D";
        case ClassID::PlatformEffector2D: return "PlatformEffector2D";
        case ClassID::SpringJoint2D: return "SpringJoint2D";
        case ClassID::HingeJoint2D: return "HingeJoint2D";
        case ClassID::RelativeJoint2D: return "RelativeJoint2D";
        case ClassID::TargetJoint2D: return "TargetJoint2D";
        case ClassID::Light: return "Light";
        case ClassID::RenderSettings: return "RenderSettings";
        case ClassID::LightmapSettings: return "LightmapSettings";
        case ClassID::MeshCollider: return "MeshCollider";
        case ClassID::BoxCollider: return "BoxCollider";
        case ClassID::PhysicsMaterial: return "PhysicsMaterial";
        case ClassID::SphereCollider: return "SphereCollider";
        case ClassID::CapsuleCollider: return "CapsuleCollider";
        case ClassID::CharacterController: return "CharacterController";
        case ClassID::NavMeshAgent: return "NavMeshAgent";
        case ClassID::NavMeshObstacle: return "NavMeshObstacle";
        case ClassID::ParticleSystem: return "ParticleSystem";
        case ClassID::ParticleSystemRenderer: return "ParticleSystemRenderer";
        case ClassID::Placeholder: return "Placeholder";
    }
    return "?";
}

Object::Object(ClassID id, DeferRegister)
    : class_id(id),
      persistent_asset(false),
      from_scene_file(false),
      asset_finished(false),
      preload_pinned(false),
      has_asset_origin(false),
      anim_bound(false),
      anim_shared(false),
      ui_transform_watched(false),
      retired_(false),
      deferred_register_(true),
      cull_bound_(false) {}

Object::Object(ClassID id)
    : class_id(id),
      persistent_asset(false),
      from_scene_file(false),
      asset_finished(false),
      preload_pinned(false),
      has_asset_origin(false),
      anim_bound(false),
      anim_shared(false),
      ui_transform_watched(false),
      retired_(false),
      deferred_register_(false),
      cull_bound_(false) {
    register_object();
}

const CompactName& Object::effective_name() const {
    if (is_component()) {
        if (const GameObject* go = static_cast<const Component*>(this)->game_object) return go->name;
    }
    return name;
}

void Object::set_effective_name(std::string_view n) {
    if (is_component()) {
        if (GameObject* go = static_cast<Component*>(this)->game_object) {
            if (go->name != n) {
                go->name = n;
                if (Transform* t = go->transform(); t && t->parent) t->parent->bump_subtree_structure();
            }
            return;
        }
    }
    if (name != n) {
        name = n;
        if (class_id == ClassID::GameObject) {
            if (Transform* t = static_cast<GameObject*>(this)->transform(); t && t->parent)
                t->parent->bump_subtree_structure();
        }
    }
}

namespace {
struct TagTable {
    platform::Mutex mu;
    // deque keeps element references valid across push_back (GameObject::tag() returns const std::string&).
    std::deque<std::string> names{"Untagged"};
};
TagTable& tag_table() {
    static TagTable t;
    return t;
}
}  // namespace

uint16_t intern_tag(std::string_view tag) {
    if (tag.empty() || tag == "Untagged") return 0;
    TagTable& t = tag_table();
    std::lock_guard<platform::Mutex> lock(t.mu);
    for (size_t i = 0; i < t.names.size(); i++)
        if (t.names[i] == tag) return uint16_t(i);
    if (t.names.size() >= 65535) return 0;
    t.names.emplace_back(tag);
    return uint16_t(t.names.size() - 1);
}

int32_t find_tag_id(std::string_view tag) {
    if (tag.empty()) return -1;
    if (tag == "Untagged") return 0;
    TagTable& t = tag_table();
    std::lock_guard<platform::Mutex> lock(t.mu);
    for (size_t i = 1; i < t.names.size(); i++)
        if (t.names[i] == tag) return int32_t(i);
    return -1;
}

// Interned names are immutable, and appending to the deque preserves references. Cache only
// successful lookups on the main thread. A previously unknown id can become valid later.
static const std::string* lookup_tag(uint16_t id) {
    static const std::string* main_names[64]{};
    const bool cache = id < std::size(main_names) && profile::on_main();
    if (cache && main_names[id]) return main_names[id];
    TagTable& t = tag_table();
    std::lock_guard<platform::Mutex> lock(t.mu);
    if (id >= t.names.size()) return nullptr;
    const auto* name = &t.names[id];
    if (cache) main_names[id] = name;
    return name;
}

const std::string& tag_from_id(uint16_t id) {
    if (const auto* name = lookup_tag(id)) return *name;
    return *lookup_tag(0);
}

bool tag_matches(uint16_t id, std::string_view name) {
    const auto* tag = lookup_tag(id);
    return tag && *tag == name;
}

void Object::register_object() {
    if (registered_.load(std::memory_order_acquire)) return;
    // Unity hands out positive ids to objects loaded from files and negative ones to objects
    // made at run time. Ours are all made at run time.
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    if (registered_.load(std::memory_order_relaxed)) return;

    const uint32_t prev_creation = creation;
    const uint32_t prev_slot = slot;
    const int32_t prev_id = instance_id;
    const uint32_t prev_class_index = class_index;
    bool used_free = false;
    bool pushed_slot = false;
    bool inserted_moved = false;
    bool inserted_live = false;
    bool committed = false;

    struct Rollback {
        Object* self;
        uint32_t prev_creation, prev_slot, prev_class_index;
        int32_t prev_id;
        bool &used_free, &pushed_slot, &inserted_moved, &inserted_live, &committed;
        ~Rollback() {
            if (committed) return;
            if (inserted_live) g_live.erase(self);
            if (inserted_moved) erase_moved_locked(self->instance_id, self);
            if (used_free) {
                g_slots[self->slot] = nullptr;
                g_free_slots.push_back(self->slot);  // capacity already held this element
            } else if (pushed_slot) {
                g_slots.pop_back();
            }
            self->creation = prev_creation;
            self->slot = prev_slot;
            self->instance_id = prev_id;
            self->class_index = prev_class_index;
        }
    } rollback{this,      prev_creation,  prev_slot,     prev_class_index, prev_id,
               used_free, pushed_slot,    inserted_moved, inserted_live,   committed};

    int32_t new_id = 0;
    do {
        new_id = g_next_runtime_id--;
    } while (find_object_locked(new_id) != nullptr);

    uint32_t new_slot = 0;
    bool take_free = false;
    if (!g_free_slots.empty()) {
        new_slot = g_free_slots.back();
        take_free = true;
    } else {
        new_slot = uint32_t(g_slots.size());
    }
    const bool need_moved = (new_id != slot_id(new_slot));

    slot = new_slot;
    instance_id = new_id;
    if (take_free) {
        g_free_slots.pop_back();
        g_slots[slot] = this;
        used_free = true;
    } else {
        g_slots.push_back(this);
        pushed_slot = true;
    }
    if (need_moved) {
        insert_moved_locked(instance_id, this);
        inserted_moved = true;
    }
    g_live.insert(this);
    inserted_live = true;
    std::vector<Object*>& cv = g_classes[int32_t(class_id)];
    if (cv.size() == cv.capacity()) {
        const size_t cap = cv.capacity();
        const size_t next = cap ? (cap <= cv.max_size() / 2 ? cap * 2 : cap + 1) : 16;
        cv.reserve(next);  // last throwing operation
    }

    // Commit point (noexcept): publish count and registered_ only once all allocations succeeded.
    creation = g_next_creation.fetch_add(1, std::memory_order_acq_rel);
    const bool became_nonempty = cv.empty();
    class_index = uint32_t(cv.size());
    cv.push_back(this);
    if (became_nonempty) g_live_classes_generation.fetch_add(1, std::memory_order_release);
    record_class_delta_locked(class_id, this, true);
    generation_of(class_id).fetch_add(1, std::memory_order_release);
    g_live_count++;
    registered_.store(true, std::memory_order_release);
    committed = true;
    cache_live_object(this);
}

uint32_t next_object_creation() { return g_next_creation.load(std::memory_order_acquire); }

void set_object_destroy_hook(ObjectDestroyHook hook) { g_destroy_hook.store(hook, std::memory_order_release); }
void set_object_retire_hook(ObjectRetireHook hook) { g_retire_hook.store(hook, std::memory_order_release); }

void add_game_object_activity_hook(GameObjectActivityHook hook, uint16_t observer_mask) {
    if (!hook) return;
    std::lock_guard<platform::Mutex> lock(g_hooks_mutex);
    const size_t n = g_activity_hook_count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
        if (g_activity_hooks[i].load(std::memory_order_relaxed) == hook) {
            const uint16_t merged = g_activity_hook_masks[i].load(std::memory_order_relaxed) | observer_mask;
            g_activity_hook_masks[i].store(merged, std::memory_order_release);
            return;
        }
    }
    if (n < kMaxActivityHooks) {
        g_activity_hooks[n].store(hook, std::memory_order_relaxed);
        g_activity_hook_masks[n].store(observer_mask, std::memory_order_relaxed);
        g_activity_hook_count.store(n + 1, std::memory_order_release);
    } else {
        assert(false && "GameObject activity hook table full");
        RWARN_ONCE("object", "GameObject activity hook table full (limit %zu); ignoring extra registration",
                   kMaxActivityHooks);
    }
}

void add_component_attach_hook(ComponentAttachHook hook) {
    if (!hook) return;
    std::lock_guard<platform::Mutex> lock(g_hooks_mutex);
    const size_t n = g_component_attach_hook_count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
        if (g_component_attach_hooks[i].load(std::memory_order_relaxed) == hook) return;
    }
    if (n < kMaxActivityHooks) {
        g_component_attach_hooks[n].store(hook, std::memory_order_relaxed);
        g_component_attach_hook_count.store(n + 1, std::memory_order_release);
    } else {
        assert(false && "Component attach hook table full");
        RWARN_ONCE("object", "Component attach hook table full (limit %zu); ignoring extra registration",
                   kMaxActivityHooks);
    }
}

void add_placeholder_retire_hook(PlaceholderRetireHook hook) {
    if (!hook) return;
    std::lock_guard<platform::Mutex> lock(g_hooks_mutex);
    const size_t n = g_placeholder_retire_hook_count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
        if (g_placeholder_retire_hooks[i].load(std::memory_order_relaxed) == hook) return;
    }
    if (n < kMaxActivityHooks) {
        g_placeholder_retire_hooks[n].store(hook, std::memory_order_relaxed);
        g_placeholder_retire_hook_count.store(n + 1, std::memory_order_release);
    } else {
        assert(false && "Placeholder retire hook table full");
        RWARN_ONCE("object", "Placeholder retire hook table full (limit %zu); ignoring extra registration",
                   kMaxActivityHooks);
    }
}

void set_allow_destroy_under_snapshot_for_test(bool allow) {
    g_allow_destroy_under_snapshot_for_test.store(allow, std::memory_order_release);
}

void remove_from_tag_bucket_locked(GameObject* go) noexcept;

void Object::begin_destroy() {
    if (!registered_.exchange(false, std::memory_order_acq_rel)) return;
    const bool on_main = profile::on_main();
    if (__builtin_expect(!on_main && profile::main_thread_set(), 0)) {
        static std::atomic<bool> warned_off_main{false};
        if (!warned_off_main.exchange(true, std::memory_order_relaxed))
            RWARN("object", "Object::begin_destroy() called off the main thread (%s %d)", class_id_name(class_id),
                  instance_id);
    }
    const size_t my_snap_depth = current_snapshot_depth(on_main);
    if (my_snap_depth > 0) {
        // Contract: a thread holding an ObjectSnapshot must not destroy Objects (risk of AB-BA wait with
        // another thread doing the same). Debug builds assert; release builds warn once and avoid AB-BA hang.
        static std::atomic<bool> warned_snap{false};
        if (!warned_snap.exchange(true, std::memory_order_relaxed))
            RWARN("object", "Object::begin_destroy() called while holding an ObjectSnapshot (%s %d)",
                  class_id_name(class_id), instance_id);
        assert((g_allow_destroy_under_snapshot_for_test.load(std::memory_order_acquire) || my_snap_depth == 0) &&
               "must not destroy an Object while holding an ObjectSnapshot");
    }
    {
        std::unique_lock<platform::Mutex> lock(g_objects_mutex);
        if (slot < g_slots.size() && g_slots[slot] == this) {
            g_slots[slot] = nullptr;
            try {
                g_free_slots.push_back(slot);
            } catch (...) {
            }
        }
        g_live_count--;
        if (instance_id != slot_id(slot)) erase_moved_locked(instance_id, this);
        g_live.erase(this);
        g_object_retire_epoch.fetch_add(1, std::memory_order_release);
        if (anim_bound || class_id == ClassID::Sprite) g_anim_retire_epoch.fetch_add(1, std::memory_order_release);
        if (cull_bound_) g_cull_retire_epoch.fetch_add(1, std::memory_order_release);
        if (class_id == ClassID::AnimationClip || class_id == ClassID::AnimatorController ||
            class_id == ClassID::AnimatorOverrideController || class_id == ClassID::Avatar) {
            g_anim_asset_retire_epoch.fetch_add(1, std::memory_order_release);
        } else if (class_id == ClassID::Sprite) {
            g_sprite_retire_epoch.fetch_add(1, std::memory_order_release);
        } else if (class_id == ClassID::Texture2D || class_id == ClassID::Cubemap) {
            g_texture_asset_retire_epoch.fetch_add(1, std::memory_order_release);
        }
        if (is_physics3d_retire_class(class_id)) {
            g_physics3d_retire_epoch.fetch_add(1, std::memory_order_release);
        }
        if (on_main) {
            evict_main_live(this);
            evict_main_id(instance_id);
        } else {
            bump_epoch32_locked(g_main_destroy_epoch);
            bump_epoch32_locked(g_main_id_epoch);
        }
        std::vector<Object*>& c = g_classes[int32_t(class_id)];
        const uint32_t idx = class_index;
        if (idx < c.size() && c[idx] == this) {
            Object* last = c.back();
            c[idx] = last;
            last->class_index = idx;
            c.pop_back();
            if (c.empty()) g_live_classes_generation.fetch_add(1, std::memory_order_release);
        }
        if (class_id == ClassID::GameObject) {
            auto* go = static_cast<GameObject*>(this);
            if (go->tag_index_slot_ != ~uint32_t(0)) remove_from_tag_bucket_locked(go);
        }
        record_class_delta_locked(class_id, this, false);
        generation_of(class_id).fetch_add(1, std::memory_order_release);
        // Defer member teardown and wrapper release while any other thread holds an ObjectSnapshot.
        // Normal destroyers (t_snapshot_depth == 0) wait until every snapshot on every other thread finishes.
        // If a thread violates the contract and destroys while holding a snapshot (t_snapshot_depth > 0),
        // exclude snapshots held by blocked destroyers so two such threads cannot AB-BA deadlock while still
        // waiting for any unblocked snapshot reader.
        if (my_snap_depth == 0) {
            if (g_active_snapshots > 0) {
                g_destroy_waiters++;
                while (g_active_snapshots > 0) g_snapshot_cv.wait(lock);
                g_destroy_waiters--;
            }
        } else if (g_active_snapshots > my_snap_depth + g_blocked_snapshots) {
            g_blocked_snapshots += my_snap_depth;
            g_destroy_waiters++;
            g_snapshot_cv.notify_all();
            while (g_active_snapshots > g_blocked_snapshots) g_snapshot_cv.wait(lock);
            g_destroy_waiters--;
            g_blocked_snapshots -= my_snap_depth;
        }
    }
    // Run the destroy hook outside g_objects_mutex so it never nests with managed.cpp's bind lock.
    if (ObjectDestroyHook hook = g_destroy_hook.load(std::memory_order_acquire)) hook(this);
}

Object::~Object() {
    assert((!deferred_register_ || !registered_.load(std::memory_order_acquire)) &&
           "Derived Object destructor forgot to call begin_destroy()");
    begin_destroy();
}

bool Object::is_component() const {
    switch (class_id) {
        case ClassID::Component:
        case ClassID::Transform:
        case ClassID::Behaviour:
        case ClassID::Camera:
        case ClassID::MonoBehaviour:
        case ClassID::AudioListener:
        case ClassID::AudioSource:
        case ClassID::AudioHighPassFilter:
        case ClassID::AudioLowPassFilter:
        case ClassID::AudioReverbZone:
        case ClassID::AudioDistortionFilter:
        case ClassID::Animation:
        case ClassID::Animator:
        case ClassID::RectTransform:
        case ClassID::PlayableDirector:
        case ClassID::Renderer:
        case ClassID::MeshRenderer:
        case ClassID::SkinnedMeshRenderer:
        case ClassID::MeshFilter:
        case ClassID::SortingGroup:
        case ClassID::SpriteRenderer:
        case ClassID::CanvasRenderer:
        case ClassID::Canvas:
        case ClassID::CanvasGroup:
        case ClassID::SpriteMask:
        case ClassID::CharacterJoint:
        case ClassID::ConstantForce:
        case ClassID::Rigidbody:
        case ClassID::Rigidbody2D:
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::MeshCollider:
        case ClassID::BoxCollider:
        case ClassID::SphereCollider:
        case ClassID::CapsuleCollider:
        case ClassID::CharacterController:
        case ClassID::NavMeshAgent:
        case ClassID::NavMeshObstacle:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D:
        case ClassID::PlatformEffector2D:
        case ClassID::SpringJoint2D:
        case ClassID::HingeJoint2D:
        case ClassID::RelativeJoint2D:
        case ClassID::TargetJoint2D:
        case ClassID::Light:
        case ClassID::ParticleSystem:
        case ClassID::ParticleSystemRenderer:
        case ClassID::Grid:
        case ClassID::Tilemap:
        case ClassID::TilemapRenderer:
        case ClassID::SpriteShapeRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
            return true;
        case ClassID::Placeholder:
            return static_cast<const Placeholder*>(this)->component;
        case ClassID::Object:
        case ClassID::GameObject:
        case ClassID::Avatar:
        case ClassID::AvatarMask:
        case ClassID::AnimationClip:
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
        case ClassID::TextAsset:
        case ClassID::AssetBundle:
        case ClassID::Font:
        case ClassID::AudioClip:
        case ClassID::MonoScript:
        case ClassID::Material:
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::Cubemap:
        case ClassID::Mesh:
        case ClassID::Shader:
        case ClassID::RenderTexture:
        case ClassID::Sprite:
        case ClassID::PhysicsMaterial2D:
        case ClassID::PhysicsMaterial:
        case ClassID::RenderSettings:
        case ClassID::LightmapSettings:
        case ClassID::AudioMixer:
        case ClassID::AudioMixerGroup:
        case ClassID::AudioMixerSnapshot:
            return false;
    }
    return false;
}

void retire_object(Object* o) {
    if (!o || o->destroyed) return;
    o->destroying = true;
    o->destroyed = true;
    o->begin_destroy();
    o->on_retire();
    o->retired_ = true;
    {
        std::lock_guard<platform::Mutex> lock(g_graveyard_mutex);
        g_graveyard.push_back(o);
        g_graveyard_count.store(g_graveyard.size(), std::memory_order_release);
    }
    if (ObjectRetireHook hook = g_retire_hook.load(std::memory_order_acquire)) hook(o);
}

void set_graveyard_flush_hook(GraveyardFlushHook hook) {
    g_graveyard_flush_hook.store(hook, std::memory_order_release);
}

namespace {

constexpr size_t kMaxNativeGraveyardDrains = 16;
struct NativeGraveyardDrainList {
    platform::Mutex mu;
    struct Entry {
        std::atomic<NativeGraveyardDrainFn> fn{nullptr};
        std::atomic<void*> ctx{nullptr};
    };
    Entry entries[kMaxNativeGraveyardDrains];
    std::atomic<size_t> count{0};
};

NativeGraveyardDrainList& native_graveyard_drains() {
    static auto* list = new NativeGraveyardDrainList();
    return *list;
}

void drain_native_handle_graveyards() {
    NativeGraveyardDrainList& list = native_graveyard_drains();
    const size_t n = list.count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; i++) {
        if (NativeGraveyardDrainFn fn = list.entries[i].fn.load(std::memory_order_relaxed))
            fn(list.entries[i].ctx.load(std::memory_order_relaxed));
    }
}

}  // namespace

void add_native_graveyard_drain(NativeGraveyardDrainFn fn, void* ctx) {
    if (!fn) return;
    NativeGraveyardDrainList& list = native_graveyard_drains();
    std::lock_guard<platform::Mutex> lock(list.mu);
    const size_t n = list.count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
        if (list.entries[i].fn.load(std::memory_order_relaxed) == fn &&
            list.entries[i].ctx.load(std::memory_order_relaxed) == ctx)
            return;
    }
    if (n < kMaxNativeGraveyardDrains) {
        list.entries[n].ctx.store(ctx, std::memory_order_relaxed);
        list.entries[n].fn.store(fn, std::memory_order_relaxed);
        list.count.store(n + 1, std::memory_order_release);
    } else {
        assert(false && "Native graveyard drain table full");
        RWARN_ONCE("object", "Native graveyard drain table full (limit %zu); ignoring extra registration",
                   kMaxNativeGraveyardDrains);
    }
}

void flush_graveyard() {
    if (__builtin_expect(!profile::on_main() && profile::main_thread_set(), 0)) {
        static std::atomic<bool> warned_off_main{false};
        if (!warned_off_main.exchange(true, std::memory_order_relaxed))
            RWARN("object", "flush_graveyard() called off the main thread; deferring flush to main thread");
        return;
    }
    drain_anim_curve_graveyard();
    drain_native_handle_graveyards();
    if (g_graveyard_count.load(std::memory_order_acquire) == 0) return;
    if (GraveyardFlushHook hook = g_graveyard_flush_hook.load(std::memory_order_acquire)) hook();
    for (;;) {
        std::vector<Object*> dead;
        {
            std::lock_guard<platform::Mutex> lock(g_graveyard_mutex);
            if (g_graveyard.empty()) {
                g_graveyard_count.store(0, std::memory_order_release);
                break;
            }
            dead.swap(g_graveyard);
            g_graveyard_count.store(0, std::memory_order_release);
        }
        bool any_cull_class = false;
        bool any_cull_bound = false;
        for (Object* o : dead) {
            if (!o) continue;
            if (o->is_cull_bound()) any_cull_bound = true;
            if (!any_cull_class) {
                switch (o->class_id) {
                    case ClassID::Transform:
                    case ClassID::RectTransform:
                    case ClassID::GameObject:
                    case ClassID::Mesh:
                    case ClassID::MeshFilter:
                    case ClassID::Sprite:
                        any_cull_class = true;
                        break;
                    default:
                        break;
                }
            }
            if (any_cull_class && any_cull_bound) break;
        }
        g_graveyard_flush_epoch.fetch_add(1, std::memory_order_release);
        if (any_cull_class) g_cull_graveyard_epoch.fetch_add(1, std::memory_order_release);
        if (any_cull_bound) g_cull_retire_epoch.fetch_add(1, std::memory_order_release);
        for (Object* o : dead) delete o;
    }
    // Drain again in case an Object destructor (e.g. ParticleSystem -> Curve) retired native handles.
    drain_anim_curve_graveyard();
    drain_native_handle_graveyards();
}

size_t graveyard_size() { return g_graveyard_count.load(std::memory_order_acquire); }

uint64_t cull_graveyard_epoch() noexcept { return g_cull_graveyard_epoch.load(std::memory_order_acquire); }

uint64_t graveyard_flush_epoch() noexcept { return g_graveyard_flush_epoch.load(std::memory_order_acquire); }

namespace {

std::atomic<uint64_t> g_ui_structure_gen{1};

bool is_transform_component(const Component* c) {
    return c && (c->class_id == ClassID::Transform || c->class_id == ClassID::RectTransform);
}

void propagate_active_to_children(Transform* root, bool root_active, bool force) {
    if (!root || root->children.empty()) return;
    constexpr size_t kInlineCap = 32;
    std::pair<Transform*, bool> inline_buf[kInlineCap];
    size_t inline_n = 0;
    std::vector<std::pair<Transform*, bool>> overflow;
    auto push = [&](Transform* tr, bool active) {
        if (overflow.empty() && inline_n < kInlineCap) {
            inline_buf[inline_n++] = {tr, active};
        } else {
            overflow.emplace_back(tr, active);
        }
    };
    // Push children in reverse order so the LIFO stack visits the subtree in forward pre-order DFS,
    // matching Unity's recursive activation order for activity observers (e.g. sibling Cameras/Canvases).
    for (size_t i = root->children.size(); i-- > 0;)
        if (Transform* ch = root->children[i]) push(ch, root_active);
    while (!overflow.empty() || inline_n > 0) {
        std::pair<Transform*, bool> item;
        if (!overflow.empty()) {
            item = overflow.back();
            overflow.pop_back();
        } else {
            item = inline_buf[--inline_n];
        }
        Transform* node = item.first;
        const bool parent_active = item.second;
        GameObject* g = node->game_object;
        bool node_active = false;
        if (g) {
            node_active = parent_active && g->active_self();
            if (g->active_in_hierarchy() == node_active && !force) continue;
            g->apply_active_in_hierarchy(node_active);
        }
        for (size_t i = node->children.size(); i-- > 0;)
            if (Transform* ch = node->children[i]) push(ch, node_active);
    }
}

}  // namespace

void notify_persistent_asset_changed(Object* o) {
    if (!o) return;
    if (o->class_id == ClassID::GameObject) {
        auto* go = static_cast<GameObject*>(o);
        if (go->has_activity_observer()) notify_activity_changed(go);
    } else if (o->is_component()) {
        auto* c = static_cast<Component*>(o);
        if (is_activity_observed_component(c)) notify_component_attach(c);
    }
}

namespace {
std::atomic<UiStructureHook> g_ui_structure_hook{nullptr};
std::atomic<UiTransformHook> g_ui_transform_hook{nullptr};
std::atomic<uint64_t> g_ui_transform_gen{1};
}

void set_ui_structure_hook(UiStructureHook hook) { g_ui_structure_hook.store(hook, std::memory_order_release); }

void set_ui_transform_hook(UiTransformHook hook) { g_ui_transform_hook.store(hook, std::memory_order_release); }

uint64_t ui_transform_change_generation() noexcept { return g_ui_transform_gen.load(std::memory_order_acquire); }

void notify_ui_transform_changed(Transform* t) noexcept {
    if (t) {
        if (UiTransformHook hook = g_ui_transform_hook.load(std::memory_order_acquire)) {
            if (hook(t)) return;
        }
    }
    g_ui_transform_gen.fetch_add(1, std::memory_order_acq_rel);
}

uint64_t ui_structure_generation() { return g_ui_structure_gen.load(std::memory_order_acquire); }

void notify_ui_structure_changed() { g_ui_structure_gen.fetch_add(1, std::memory_order_release); }

void notify_ui_structure_changed_for(const GameObject* go) {
    if (go) {
        if (UiStructureHook hook = g_ui_structure_hook.load(std::memory_order_acquire)) {
            if (hook(go)) return;
        }
    }
    notify_ui_structure_changed();
}

namespace {
std::atomic<uint32_t> g_activation_seq{0};
std::atomic<uint64_t> g_camera_enable_seq{0};
// The number a refresh_active_in_hierarchy call gives every GameObject it activates (0: none taken yet).
thread_local uint32_t t_activation_batch = 0;
}  // namespace

uint32_t next_activation_seq() noexcept { return g_activation_seq.fetch_add(1, std::memory_order_relaxed) + 1; }

uint64_t next_camera_enable_seq() noexcept { return g_camera_enable_seq.fetch_add(1, std::memory_order_relaxed) + 1; }

namespace {
// The GameObjects one activation activated (marked with its batch number), numbered in hierarchy order. Only activated
// nodes are walked: under a node it didn't activate, nothing was activated.
void renumber_activated(Transform* t, uint32_t batch) {
    GameObject* g = t ? t->game_object : nullptr;
    if (!g || g->activation_seq != batch) return;
    g->activation_seq = next_activation_seq();
    for (Transform* ch : t->children) renumber_activated(ch, batch);
}
}  // namespace

void GameObject::apply_active_in_hierarchy(bool v) {
    const bool changed = (active_in_hierarchy_ != v);
    active_in_hierarchy_ = v;
    if (changed && v) activation_seq = t_activation_batch ? t_activation_batch : next_activation_seq();
    if (changed && activity_observer_mask_ != 0) {
        if (activity_observer_mask_ & kObserverUi) notify_ui_structure_changed_for(this);
        notify_activity_changed(this);
    }
}

void GameObject::refresh_active_in_hierarchy(bool force_children) {
    Transform* t = transform();
    bool v = active_;
    if (v) {
        for (Transform* cur = t; cur; cur = cur->parent) {
            GameObject* g = cur->game_object;
            if (!g || !g->active_) {
                v = false;
                break;
            }
        }
    }
    const bool changed = (active_in_hierarchy_ != v);
    active_in_hierarchy_ = v;
    if (changed && activity_observer_mask_ != 0) {
        if (activity_observer_mask_ & kObserverUi) notify_ui_structure_changed_for(this);
        notify_activity_changed(this);
        t = transform();
    }
    if (!changed && !force_children) return;
    // Leaf GameObject fast path: no children to propagate to or renumber, avoiding a redundant
    // next_activation_seq() atomic fetch_add and t_activation_batch TLS read/write.
    if (!t || t->children.empty()) {
        if (changed && v) activation_seq = t_activation_batch ? t_activation_batch : next_activation_seq();
        return;
    }
    // Everything this activates gets one batch number, then numbers of its own in hierarchy order (parents first,
    // siblings in order), as Unity's active-object list takes a subtree activated at once: later reordering of the
    // siblings doesn't change it (tests/conformance's find probe).
    const uint32_t outer_batch = t_activation_batch;
    if (v && !outer_batch) t_activation_batch = next_activation_seq();
    const uint32_t batch = t_activation_batch;
    if (changed && v) activation_seq = batch;
    propagate_active_to_children(t, v, force_children);
    t_activation_batch = outer_batch;
    if (v && !outer_batch) {
        if (activation_seq == batch) renumber_activated(t, batch);
        else
            for (Transform* ch : t->children) renumber_activated(ch, batch);
    }
}

void GameObject::set_active_self(bool active, bool from_animator) {
    if (active_ == active) return;
    active_ = active;
    note_anim_target_write(this, AnimWriteDomain::Active, from_animator);
    refresh_active_in_hierarchy(false);
}

void Component::unlink_component() {
    if (game_object) {
        GameObject* old_go = game_object;
        Transform* old_tr = old_go->transform();
        const bool was_primary_tr = (old_tr == this);
        if (old_tr) old_tr->bump_subtree_structure();
        if (is_physics2d_component(class_id)) {
            if (old_tr) old_tr->adjust_physics_subtree_count(-1);
            bump_physics_transform_change_generation();
        } else if (was_primary_tr) {
            int32_t own_phys = 0;
            for (const Component* comp : old_go->components)
                if (comp && comp != this && is_physics2d_component(comp->class_id)) own_phys++;
            if (own_phys > 0) {
                static_cast<Transform*>(this)->adjust_physics_subtree_count(-own_phys);
                bump_physics_transform_change_generation();
            }
        }
        auto& comps = old_go->components;
        comps.erase(std::remove(comps.begin(), comps.end(), this), comps.end());
        game_object = nullptr;
        if (class_id == ClassID::MonoBehaviour) old_go->invalidate_visibility_msg_cache(false);
        else if ((class_id == ClassID::MeshFilter || was_primary_tr) && !old_go->destroying && !old_go->destroyed) {
            for (const Component* comp : old_go->components) {
                if (comp && comp->class_id == ClassID::MeshRenderer) {
                    bump_mesh_cull_epoch();
                    break;
                }
            }
        }
        if (old_go->has_activity_observer(GameObject::kObserverUi)) {
            if (class_id == ClassID::Canvas) notify_ui_structure_changed();
            else notify_ui_structure_changed_for(old_go);
        }
        if (is_activity_observed_component(this)) notify_component_attach(this);
        // Transform::unlink_transform() already detached and propagated children before ~Transform() ran.
        if (is_transform_component(this)) old_go->refresh_active_in_hierarchy(false);
    }
}

void Component::on_retire() { unlink_component(); }

Component::~Component() {
    begin_destroy();
    if (!retired_) unlink_component();
}

Placeholder::~Placeholder() {
    if (!retired_) notify_placeholder_retire(this);
    begin_destroy();
}

void Placeholder::on_retire() {
    notify_placeholder_retire(this);
    Component::on_retire();
}

void Transform::unlink_transform() {
    Transform* old_parent = parent;
    const bool self_destroying = destroying || (game_object && game_object->destroying);
    if (!self_destroying) bump_subtree_structure();
    else if (old_parent && (!old_parent->game_object || !old_parent->game_object->destroying))
        old_parent->bump_subtree_structure();
    const bool ui_touched =
        (game_object && game_object->has_activity_observer(GameObject::kObserverUi)) ||
        (old_parent && old_parent->game_object && old_parent->game_object->has_activity_observer(GameObject::kObserverUi));
    if (ui_touched) {
        if (game_object && game_object->has_activity_observer(GameObject::kObserverCanvas)) {
            notify_ui_structure_changed();
        } else if (old_parent && old_parent->game_object) {
            notify_ui_structure_changed_for(old_parent->game_object);
        } else {
            notify_ui_structure_changed_for(game_object);
        }
    }
    if (parent) {
        if (physics_subtree_count > 0) parent->adjust_physics_subtree_count(-int32_t(physics_subtree_count));
        auto& kids = parent->children;
        kids.erase(std::remove(kids.begin(), kids.end(), this), kids.end());
        parent = nullptr;
        mark_world_pose_dirty();
        if (has_changed_flags_ & kSubtreeHasQuiet) clear_quiet_subtree_slow();
        if (has_changed_flags_ & kBoneWatched) bump_bone_transform_generation();
        if (has_changed_flags_ & kJoint2DWatched) bump_joint2d_transform_generation();
        if (!self_destroying) {
            mark_transform_changed();
            bump_transform_reparent_generation();
            if (physics_subtree_count > 0) bump_physics2d_reparent_generation();
#ifdef RADICAL_PHYSICS3D
            if (physics3d_watched || (game_object && game_object->has_activity_observer(GameObject::kObserverPhysics3D)))
                notify_physics3d_reparent(this);
#endif
        } else if (!old_parent->destroying && (!old_parent->game_object || !old_parent->game_object->destroying)) {
            bump_transform_reparent_generation();
            if (physics_subtree_count > 0) bump_physics2d_reparent_generation();
        }
    }
    std::vector<Transform*> detached;
    detached.swap(children);
    if (!detached.empty()) {
        bool any_live_child = false;
        bool any_live_phys2d_child = false;
        for (Transform* child : detached) {
            if (child && !child->destroying && (!child->game_object || !child->game_object->destroying)) {
                any_live_child = true;
                if (child->physics_subtree_count > 0) {
                    any_live_phys2d_child = true;
                    break;
                }
            }
        }
        if (any_live_child || !self_destroying) {
            bump_transform_reparent_generation();
            if (any_live_phys2d_child || (!self_destroying && physics_subtree_count > 0))
                bump_physics2d_reparent_generation();
#ifdef RADICAL_PHYSICS3D
            if (physics3d_watched) {
                for (Transform* child : detached) {
                    if (child && (!child->destroying && (!child->game_object || !child->game_object->destroying)))
                        notify_physics3d_reparent(child);
                }
            }
#endif
        }
    }
    for (Transform* child : detached) {
        if (child && child->parent == this) {
            if (child->physics_subtree_count > 0) adjust_physics_subtree_count(-int32_t(child->physics_subtree_count));
            child->parent = nullptr;
            child->mark_world_pose_dirty();
            if (child->has_changed_flags_ & kSubtreeHasQuiet) child->clear_quiet_subtree_slow();
            if (child->has_changed_flags_ & kBoneWatched) bump_bone_transform_generation();
            if (child->has_changed_flags_ & kJoint2DWatched) bump_joint2d_transform_generation();
            if (!child->destroying && (!child->game_object || !child->game_object->destroying))
                child->mark_transform_changed();
        }
    }
    if (game_object && !self_destroying) game_object->refresh_active_in_hierarchy(false);
    for (Transform* child : detached) {
        if (!child || child->destroying) continue;
        if (child->game_object) {
            if (!child->game_object->destroying) child->game_object->refresh_active_in_hierarchy(false);
        } else {
            propagate_active_to_children(child, false, false);
        }
    }
    clear_physics_dirty();
#ifdef RADICAL_PHYSICS3D
    clear_physics3d_dirty();
#endif
}

void Transform::on_retire() {
    render_world_slot = ~uint32_t(0);
    render_world_epoch = 0;
    world_cache_flags_ &= ~kTcacheWorldValid;
    if (has_changed_flags_ & kSubtreeHasQuiet) clear_quiet_subtree_slow();
    if (has_changed_flags_ & kBoneWatched) bump_bone_transform_generation();
    if (has_changed_flags_ & kJoint2DWatched) bump_joint2d_transform_generation();
    unlink_transform();
    Component::on_retire();
}

Transform::~Transform() {
    begin_destroy();
    if (!retired_) unlink_transform();
    clear_physics_dirty();
#ifdef RADICAL_PHYSICS3D
    clear_physics3d_dirty();
#endif
}

void remove_from_tag_bucket_locked(GameObject* go) noexcept {
    const uint32_t idx = go->tag_index_slot_;
    const uint16_t tid = go->tag_id_;
    go->tag_index_slot_ = ~uint32_t(0);
    if (idx == ~uint32_t(0) || tid == 0 || tid >= g_tag_buckets.size()) return;
    std::vector<Object*>& b = g_tag_buckets[tid];
    if (idx >= b.size() || b[idx] != go) return;
    Object* last = b.back();
    if (last != go) {
        b[idx] = last;
        static_cast<GameObject*>(last)->tag_index_slot_ = idx;
    }
    b.pop_back();
}

void GameObject::set_tag_id(uint16_t id) {
    if (id == tag_id_) return;
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    if (id == tag_id_) return;
    const bool can_index = id != 0 && g_live.contains(this) && !destroyed;
    if (can_index) {
        if (g_tag_buckets.size() <= id) g_tag_buckets.resize(size_t(id) + 1);
        std::vector<Object*>& dst = g_tag_buckets[id];
        if (dst.size() == dst.capacity()) {
            const size_t cap = dst.capacity();
            const size_t next = cap ? (cap <= dst.max_size() / 2 ? cap * 2 : cap + 1) : 16;
            dst.reserve(next);  // last throwing operation before mutating state
        }
        if (tag_index_slot_ != ~uint32_t(0)) remove_from_tag_bucket_locked(this);
        tag_id_ = id;
        tag_index_slot_ = uint32_t(dst.size());
        dst.push_back(this);
    } else {
        if (tag_index_slot_ != ~uint32_t(0)) remove_from_tag_bucket_locked(this);
        tag_id_ = id;
    }
}

void GameObject::unlink_game_object() {
    // Unlink without deleting components: components may be owned independently (e.g. AssetDatabase cache).
    Transform* tr = transform();
    if (tr) tr->bump_subtree_structure();
    const uint16_t prev_mask = activity_observer_mask_;
    const bool notify_obs = prev_mask != 0;
    if (prev_mask & kObserverUi) {
        if (prev_mask & kObserverCanvas) notify_ui_structure_changed();
        else notify_ui_structure_changed_for(this);
    }
    activity_observer_mask_ = 0;
    int32_t own_phys = 0;
    std::vector<Component*> old_comps;
    old_comps.swap(components);
    for (Component* c : old_comps) {
        if (c && c->game_object == this) {
            if (is_physics2d_component(c->class_id)) own_phys++;
            c->game_object = nullptr;
            if (notify_obs && is_activity_observed_component(c)) notify_component_attach(c);
        }
    }
    if (tr && own_phys > 0) {
        tr->adjust_physics_subtree_count(-own_phys);
        bump_physics_transform_change_generation();
    }
    if (tr) propagate_active_to_children(tr, false, false);
}

void GameObject::on_retire() { unlink_game_object(); }

GameObject::~GameObject() {
    begin_destroy();
    if (!retired_) unlink_game_object();
}

Object* PlayableDirector::playable_asset() const {
    return playable_asset_id ? find_object(playable_asset_id) : nullptr;
}

void PlayableDirector::set_playable_asset(Object* o) {
    playable_asset_id = (o && !o->destroyed) ? o->instance_id : 0;
}

Object* Animator::avatar() const { return avatar_id ? find_object(avatar_id) : nullptr; }

void Animator::clear_behaviour_instances() {
    for (const auto& entry : behaviour_instances) retire_object(find_object(entry.second));
    behaviour_instances.clear();
}

void Animator::on_retire() {
    clear_behaviour_instances();
    bind_cache.reset();
    const bool had_go = game_object != nullptr;
    Component::on_retire();
    if (!had_go) notify_component_attach(this);
}

Animator::~Animator() {
    clear_behaviour_instances();
    bind_cache.reset();
    destroying = true;
    destroyed = true;
    begin_destroy();
    if (!retired_) {
        const bool had_go = game_object != nullptr;
        unlink_component();
        if (!had_go) notify_component_attach(this);
    }
}

namespace {

int g_anim_forget_batch = 0;
std::vector<const AnimationClip*> g_clips_to_forget;
std::vector<const RuntimeAnimatorController*> g_controllers_to_forget;

void detach_animation_clip(AnimationClip* clip) {
    if (!clip) return;
    if (g_anim_forget_batch > 0) {
        g_clips_to_forget.push_back(clip);
        return;
    }
    for (ClassID cid : {ClassID::AnimatorController, ClassID::AnimatorOverrideController}) {
        for (Object* o : objects_of_class_raw(cid)) {
            auto* ctrl = static_cast<RuntimeAnimatorController*>(o);
            for (AnimationClip*& c : ctrl->clips)
                if (c == clip) c = nullptr;
            ctrl->overrides.erase_if([clip](const auto& p) { return p.first == clip || p.second == clip; });
        }
    }
}

void detach_animator_controller(RuntimeAnimatorController* ctrl) {
    if (!ctrl) return;
    if (g_anim_forget_batch > 0) {
        g_controllers_to_forget.push_back(ctrl);
        return;
    }
    for (Object* o : objects_of_class_raw(ClassID::Animator)) {
        auto* a = static_cast<Animator*>(o);
        if (a->controller == ctrl) {
            a->controller = nullptr;
            a->runtime.reset();
            a->bind_cache.reset();
        }
    }
    for (Object* o : objects_of_class_raw(ClassID::AnimatorOverrideController)) {
        auto* ov = static_cast<RuntimeAnimatorController*>(o);
        if (ov->base_controller == ctrl) ov->base_controller = nullptr;
    }
}

}  // namespace

void begin_animation_forget_batch() { g_anim_forget_batch++; }

void end_animation_forget_batch() {
    if (g_anim_forget_batch <= 0 || --g_anim_forget_batch > 0) return;
    std::vector<const AnimationClip*> clips;
    std::vector<const RuntimeAnimatorController*> ctrls;
    clips.swap(g_clips_to_forget);
    ctrls.swap(g_controllers_to_forget);
    if (!clips.empty()) {
        std::sort(clips.begin(), clips.end(), std::less<const AnimationClip*>{});
        clips.erase(std::unique(clips.begin(), clips.end()), clips.end());
        const AnimationClip* lo = clips.front();
        const AnimationClip* hi = clips.back();
        const std::less<const AnimationClip*> lt;
        auto gone = [&](const AnimationClip* c) {
            return c && !lt(c, lo) && !lt(hi, c) && std::binary_search(clips.begin(), clips.end(), c, lt);
        };
        for (ClassID cid : {ClassID::AnimatorController, ClassID::AnimatorOverrideController}) {
            for (Object* o : objects_of_class_raw(cid)) {
                auto* ctrl = static_cast<RuntimeAnimatorController*>(o);
                for (AnimationClip*& c : ctrl->clips)
                    if (gone(c)) c = nullptr;
                if (!ctrl->overrides.empty()) {
                    ctrl->overrides.erase_if([&](const auto& p) { return gone(p.first) || gone(p.second); });
                }
            }
        }
    }
    if (!ctrls.empty()) {
        std::sort(ctrls.begin(), ctrls.end(), std::less<const RuntimeAnimatorController*>{});
        ctrls.erase(std::unique(ctrls.begin(), ctrls.end()), ctrls.end());
        const RuntimeAnimatorController* lo = ctrls.front();
        const RuntimeAnimatorController* hi = ctrls.back();
        const std::less<const RuntimeAnimatorController*> lt;
        auto gone = [&](const RuntimeAnimatorController* c) {
            return c && !lt(c, lo) && !lt(hi, c) && std::binary_search(ctrls.begin(), ctrls.end(), c, lt);
        };
        for (Object* o : objects_of_class_raw(ClassID::Animator)) {
            auto* a = static_cast<Animator*>(o);
            if (gone(a->controller)) {
                a->controller = nullptr;
                a->runtime.reset();
                a->bind_cache.reset();
            }
        }
        for (Object* o : objects_of_class_raw(ClassID::AnimatorOverrideController)) {
            auto* ov = static_cast<RuntimeAnimatorController*>(o);
            if (gone(ov->base_controller)) ov->base_controller = nullptr;
        }
    }
}

void AnimationClip::on_retire() {
    detach_animation_clip(this);
    source = {};
    source_info = {};
    data.reset();
    param_curve_hashes.clear();
    param_curve_hashes_loaded = false;
}

AnimationClip::~AnimationClip() {
    begin_destroy();
    if (!retired_) detach_animation_clip(this);
}

void RuntimeAnimatorController::on_retire() {
    detach_animator_controller(this);
    binding_plan.reset();
    param_curve_plan.reset();
}

RuntimeAnimatorController::~RuntimeAnimatorController() {
    begin_destroy();
    if (!retired_) detach_animator_controller(this);
}

void GameObject::add_component(Component* c, bool refresh_active) {
    if (!c || c->game_object == this) return;
    GameObject* old_go = c->game_object;
    Transform* old_go_tr = old_go ? old_go->transform() : nullptr;
    const bool was_old_primary_tr = (old_go_tr == c);
    if (old_go) {
        if (is_physics2d_component(c->class_id)) {
            if (old_go_tr) old_go_tr->adjust_physics_subtree_count(-1);
        } else if (was_old_primary_tr) {
            int32_t old_phys = 0;
            for (const Component* comp : old_go->components)
                if (comp && comp != c && is_physics2d_component(comp->class_id)) old_phys++;
            if (old_phys > 0) static_cast<Transform*>(c)->adjust_physics_subtree_count(-old_phys);
        }
        auto& old = old_go->components;
        old.erase(std::remove(old.begin(), old.end(), c), old.end());
    }
    c->game_object = this;
    components.push_back(c);
    if (c->class_id == ClassID::MonoBehaviour) {
        invalidate_visibility_msg_cache(true);
        if (old_go) old_go->invalidate_visibility_msg_cache(false);
    } else if (old_go && c->class_id == ClassID::MeshRenderer) {
        // A renderer or its primary Transform can move without a graveyard flush.
        bump_mesh_cull_epoch();
    } else if (c->class_id == ClassID::MeshFilter || was_old_primary_tr) {
        bool has_mr = false;
        for (const Component* comp : components) {
            if (comp && comp->class_id == ClassID::MeshRenderer) {
                has_mr = true;
                break;
            }
        }
        if (!has_mr && old_go && !old_go->destroying && !old_go->destroyed) {
            for (const Component* comp : old_go->components) {
                if (comp && comp->class_id == ClassID::MeshRenderer) {
                    has_mr = true;
                    break;
                }
            }
        }
        if (has_mr) bump_mesh_cull_epoch();
    }
    if (is_physics2d_component(c->class_id)) {
        if (Transform* tr = transform()) {
            tr->adjust_physics_subtree_count(1);
            tr->mark_physics_dirty();
        } else {
            bump_physics_transform_change_generation();
        }
        if (old_go) {
            bump_transform_reparent_generation();
            bump_physics2d_reparent_generation();
            bump_physics_component_move_generation();
        }
    } else if (is_transform_component(c) && transform() == c) {
        int32_t own_phys = 0;
        for (const Component* comp : components)
            if (comp && comp != c && is_physics2d_component(comp->class_id)) own_phys++;
        auto* tr = static_cast<Transform*>(c);
        if (own_phys > 0) tr->adjust_physics_subtree_count(own_phys);
        if (tr->physics_subtree_count > 0) tr->mark_physics_dirty();
        else if (was_old_primary_tr) bump_physics_transform_change_generation();
    }
    if (old_go) {
        if (Transform* tr = old_go->transform()) tr->bump_subtree_structure();
    }
    if (Transform* tr = transform()) tr->bump_subtree_structure();
    if (c->class_id == ClassID::Canvas || c->class_id == ClassID::Camera || c->class_id == ClassID::RectTransform) {
        bump_canvas_drive_generation();
    }
    if (c->class_id == ClassID::Canvas) {
        if ((activity_observer_mask_ & kObserverUi) || (old_go && old_go->has_activity_observer(kObserverUi)))
            notify_ui_structure_changed();
    } else {
        if (activity_observer_mask_ & kObserverUi) notify_ui_structure_changed_for(this);
        if (old_go && old_go->has_activity_observer(kObserverUi)) notify_ui_structure_changed_for(old_go);
    }
    if (uint16_t obs = activity_observer_bit(c)) {
        activity_observer_mask_ |= obs;
        notify_component_attach(c);
    }
    if (refresh_active && is_transform_component(c)) {
        if (old_go) old_go->refresh_active_in_hierarchy(false);
        refresh_active_in_hierarchy(true);
    }
}

static uint8_t scale_sign_bits(const Vector3& s) noexcept {
    if (s.x >= 0.0f && s.y >= 0.0f && s.z >= 0.0f) return 0u;
    uint8_t bits = 0u;
    if (s.x < 0.0f) bits |= Transform::kWorldNegScaleX;
    if (s.y < 0.0f) bits |= Transform::kWorldNegScaleY;
    if (s.z < 0.0f) bits |= Transform::kWorldNegScaleZ;
    return bits;
}

static Quaternion conjugate_by_sign_bits(uint8_t neg_bits, const Quaternion& q) noexcept {
    if (neg_bits == 0u) return q;
    const float sx = (neg_bits & Transform::kWorldNegScaleX) ? -1.0f : 1.0f;
    const float sy = (neg_bits & Transform::kWorldNegScaleY) ? -1.0f : 1.0f;
    const float sz = (neg_bits & Transform::kWorldNegScaleZ) ? -1.0f : 1.0f;
    return {sy * sz * q.x, sx * sz * q.y, sx * sy * q.z, q.w};
}

// Unity's Transform::GetRotation() / SetRotation() conjugates child rotations by
// each ancestor's scale signs S = diag(sx, sy, sz) (sx = s.x < 0 ? -1 : +1, etc.):
//   S * R(qx, qy, qz, qw) * S^-1 = (sy*sz*qx, sx*sz*qy, sx*sy*qz, qw)
// This is an involutive automorphism of SU(2), matching M_parent * M_local for
// reflected ancestors (e.g. localScale.x = -1 flips Z/Y rotation handedness).
static Quaternion conjugate_by_scale_signs(const Vector3& s, const Quaternion& q) {
    if (s.x >= 0.0f && s.y >= 0.0f && s.z >= 0.0f) return q;
    const float sx = s.x < 0.0f ? -1.0f : 1.0f;
    const float sy = s.y < 0.0f ? -1.0f : 1.0f;
    const float sz = s.z < 0.0f ? -1.0f : 1.0f;
    return {sy * sz * q.x, sx * sz * q.y, sx * sy * q.z, q.w};
}

static Vector3 apply_scale_signs(const Vector3& s, const Vector3& v) {
    if (s.x >= 0.0f && s.y >= 0.0f && s.z >= 0.0f) return v;
    return {s.x < 0.0f ? -v.x : v.x, s.y < 0.0f ? -v.y : v.y, s.z < 0.0f ? -v.z : v.z};
}

// Transform hierarchy composition rounds in a different order from the managed
// Quaternion product. Preserve the order observed in Unity's native transforms.
static Quaternion compose_rotation(const Quaternion& p, const Quaternion& q) {
    return {-(p.z * q.y - p.y * q.z - p.w * q.x - p.x * q.w) + 0.0f,
            -(p.x * q.z - p.z * q.x - p.w * q.y - p.y * q.w) + 0.0f,
            -(p.y * q.x - p.w * q.z - p.z * q.w - p.x * q.y) + 0.0f,
            (p.w * q.w - p.x * q.x - p.z * q.z - p.y * q.y) + 0.0f};
}

void Transform::mark_has_changed_slow() noexcept {
    has_changed_flags_ = uint8_t((has_changed_flags_ & ~kSubtreeHasCleanChanged) | kHasChanged);
    if (children.empty()) return;
    Transform* small[64];
    std::vector<Transform*> big;
    bool using_big = false;
    size_t sp = 0;
    auto push = [&](Transform* node) noexcept {
        if (!using_big && sp < 64) {
            small[sp++] = node;
            return;
        }
        try {
            if (!using_big) {
                big.assign(small, small + sp);
                using_big = true;
            }
            big.push_back(node);
        } catch (...) {
            for (Transform* ch : node->children)
                if (ch && (ch->has_changed_flags_ & kSubtreeHasCleanChanged)) ch->mark_has_changed_slow();
        }
    };
    for (Transform* ch : children) {
        if (ch && (ch->has_changed_flags_ & kSubtreeHasCleanChanged)) {
            ch->has_changed_flags_ = uint8_t((ch->has_changed_flags_ & ~kSubtreeHasCleanChanged) | kHasChanged);
            if (!ch->children.empty()) push(ch);
        }
    }
    while (using_big ? !big.empty() : (sp > 0)) {
        Transform* cur;
        if (using_big) {
            cur = big.back();
            big.pop_back();
        } else {
            cur = small[--sp];
        }
        for (Transform* ch : cur->children) {
            if (ch && (ch->has_changed_flags_ & kSubtreeHasCleanChanged)) {
                ch->has_changed_flags_ = uint8_t((ch->has_changed_flags_ & ~kSubtreeHasCleanChanged) | kHasChanged);
                if (!ch->children.empty()) push(ch);
            }
        }
    }
}

uint32_t quiet_transform_generation() noexcept {
    return g_quiet_transform_gen.load(std::memory_order_relaxed);
}

void bump_quiet_transform_generation() noexcept {
    uint32_t cur = g_quiet_transform_gen.load(std::memory_order_relaxed);
    uint32_t next;
    do {
        next = cur + 1u;
        if (next == 0u) next = 1u;
    } while (!g_quiet_transform_gen.compare_exchange_weak(cur, next, std::memory_order_relaxed));
}

uint64_t bone_transform_generation() noexcept {
    return g_bone_transform_gen.load(std::memory_order_relaxed);
}

void bump_bone_transform_generation() noexcept {
    g_bone_transform_gen.fetch_add(1, std::memory_order_relaxed);
}

uint64_t joint2d_transform_generation() noexcept {
    return g_joint2d_transform_gen.load(std::memory_order_relaxed);
}

void bump_joint2d_transform_generation() noexcept {
    g_joint2d_transform_gen.fetch_add(1, std::memory_order_relaxed);
}

void Transform::clear_quiet_subtree_slow() noexcept {
    constexpr uint8_t kClearMask = uint8_t(~(kQuietTransform | kSubtreeHasQuiet));
    has_changed_flags_ = uint8_t((has_changed_flags_ & kClearMask) | kQuietBanned);
    bump_quiet_transform_generation();
    if (children.empty()) return;
    Transform* small[64];
    std::vector<Transform*> big;
    bool using_big = false;
    size_t sp = 0;
    auto push = [&](Transform* node) noexcept {
        if (!using_big && sp < 64) {
            small[sp++] = node;
            return;
        }
        try {
            if (!using_big) {
                big.assign(small, small + sp);
                using_big = true;
            }
            big.push_back(node);
        } catch (...) {
            for (Transform* ch : node->children)
                if (ch && (ch->has_changed_flags_ & kSubtreeHasQuiet)) ch->clear_quiet_subtree_slow();
        }
    };
    for (Transform* ch : children) {
        if (ch && (ch->has_changed_flags_ & kSubtreeHasQuiet)) {
            ch->has_changed_flags_ &= kClearMask;
            if (!ch->children.empty()) push(ch);
        }
    }
    while (using_big ? !big.empty() : (sp > 0)) {
        Transform* cur;
        if (using_big) {
            cur = big.back();
            big.pop_back();
        } else {
            cur = small[--sp];
        }
        for (Transform* ch : cur->children) {
            if (ch && (ch->has_changed_flags_ & kSubtreeHasQuiet)) {
                ch->has_changed_flags_ &= kClearMask;
                if (!ch->children.empty()) push(ch);
            }
        }
    }
}

void Transform::mark_world_pose_dirty_slow() noexcept {
    world_cache_flags_ = 0;
    if (children.empty()) return;
    Transform* small[64];
    std::vector<Transform*> big;
    bool using_big = false;
    size_t sp = 0;
    auto push = [&](Transform* node) noexcept {
        if (!using_big && sp < 64) {
            small[sp++] = node;
            return;
        }
        try {
            if (!using_big) {
                big.assign(small, small + sp);
                using_big = true;
            }
            big.push_back(node);
        } catch (...) {
            // Best-effort fallback: clear remaining subtree recursively if heap allocation fails.
            for (Transform* ch : node->children)
                if (ch && (ch->world_cache_flags_ & kSubtreeHasCache)) ch->mark_world_pose_dirty_slow();
        }
    };
    for (Transform* ch : children) {
        if (ch && (ch->world_cache_flags_ & kSubtreeHasCache)) {
            ch->world_cache_flags_ = 0;
            if (!ch->children.empty()) push(ch);
        }
    }
    while (using_big ? !big.empty() : (sp > 0)) {
        Transform* cur;
        if (using_big) {
            cur = big.back();
            big.pop_back();
        } else {
            cur = small[--sp];
        }
        for (Transform* ch : cur->children) {
            if (ch && (ch->world_cache_flags_ & kSubtreeHasCache)) {
                ch->world_cache_flags_ = 0;
                if (!ch->children.empty()) push(ch);
            }
        }
    }
}

// Transform hierarchy positions add the input vector after the rotation
// correction. Folding that addition into the matrix diagonal rounds the
// local coordinates differently for distant points under a rotated parent.
static Vector3 rotate_hierarchy_point(const Quaternion& q, const Vector3& v) {
    const float x = q.x * 2, y = q.y * 2, z = q.z * 2;
    const float xx = q.x * x, yy = q.y * y, zz = q.z * z, xy = q.x * y, xz = q.x * z, yz = q.y * z;
    const float wx = q.w * x, wy = q.w * y, wz = q.w * z;
    return {v.x + ((xy - wz) * v.y + (xz + wy) * v.z - (yy + zz) * v.x),
            v.y + ((xy + wz) * v.x + (yz - wx) * v.z - (xx + zz) * v.y),
            v.z + ((xz - wy) * v.x + (yz + wx) * v.y - (xx + yy) * v.z)};
}

void Transform::ensure_world_pose_slow() const noexcept {
    Vector3 p = (class_id == ClassID::Transform) ? local_position : effective_local_position();
    Quaternion q = local_rotation;
    uint8_t neg = scale_sign_bits(local_scale);
    for (const Transform* t = parent; t; t = t->parent) {
        t->world_cache_flags_ |= kSubtreeHasCache;
        const Vector3& ps = t->local_scale;
        const Quaternion& pq = t->local_rotation;
        const bool unit_scale = (ps.x == 1.0f && ps.y == 1.0f && ps.z == 1.0f);
        if (!unit_scale) {
            p.x *= ps.x;
            p.y *= ps.y;
            p.z *= ps.z;
        }
        const bool has_rot = (pq.x != 0.0f || pq.y != 0.0f || pq.z != 0.0f);
        if (has_rot) p = rotate_hierarchy_point(pq, p);
        const Vector3 lp = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
        p.x += lp.x;
        p.y += lp.y;
        p.z += lp.z;
        if (!unit_scale) {
            const uint8_t pneg = scale_sign_bits(ps);
            if (__builtin_expect(pneg != 0u, 0)) {
                q = conjugate_by_sign_bits(pneg, q);
                neg ^= pneg;
            }
        }
        if (has_rot || pq.w != 1.0f) {
            q = compose_rotation(pq, q);
        } else {
            q = {q.x + 0.0f, q.y + 0.0f, q.z + 0.0f, q.w + 0.0f};
        }
    }
    cached_world_pos_ = p;
    cached_world_rot_ = q;
    world_cache_flags_ = uint8_t((world_cache_flags_ & ~kWorldNegScaleMask) | neg | kWorldPoseValid | kSubtreeHasCache);
}

void Transform::ensure_world_basis_slow() const noexcept {
    Vector3 p = (class_id == ClassID::Transform) ? local_position : effective_local_position();
    Quaternion q = local_rotation;
    uint8_t neg = scale_sign_bits(local_scale);
    Vector3 wx = rotate(q, {local_scale.x, 0.0f, 0.0f});
    Vector3 wy = rotate(q, {0.0f, local_scale.y, 0.0f});
    Vector3 wz = rotate(q, {0.0f, 0.0f, local_scale.z});
    for (const Transform* t = parent; t; t = t->parent) {
        t->world_cache_flags_ |= kSubtreeHasCache;
        const Vector3& ps = t->local_scale;
        const Quaternion& pq = t->local_rotation;
        p.x *= ps.x;
        p.y *= ps.y;
        p.z *= ps.z;
        if (pq.x != 0.0f || pq.y != 0.0f || pq.z != 0.0f) p = rotate_hierarchy_point(pq, p);
        const Vector3 lp = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
        p.x += lp.x;
        p.y += lp.y;
        p.z += lp.z;
        wx = rotate(pq, {wx.x * ps.x, wx.y * ps.y, wx.z * ps.z});
        wy = rotate(pq, {wy.x * ps.x, wy.y * ps.y, wy.z * ps.z});
        wz = rotate(pq, {wz.x * ps.x, wz.y * ps.y, wz.z * ps.z});
        q = compose_rotation(pq, conjugate_by_scale_signs(ps, q));
        neg ^= scale_sign_bits(ps);
    }
    cached_world_pos_ = p;
    cached_world_rot_ = q;
    cached_world_x_ = wx;
    cached_world_y_ = wy;
    cached_world_z_ = wz;
    world_cache_flags_ =
        uint8_t((world_cache_flags_ & ~kWorldNegScaleMask) | neg | kWorldPoseValid | kWorldBasisValid | kSubtreeHasCache);
}

static Vector3 transform_point_single(const Transform* t, Vector3 p) {
    p.x *= t->local_scale.x;
    p.y *= t->local_scale.y;
    p.z *= t->local_scale.z;
    const Quaternion& q = t->local_rotation;
    if (q.x != 0.0f || q.y != 0.0f || q.z != 0.0f) p = rotate(q, p);
    const Vector3 lp = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
    p.x += lp.x;
    p.y += lp.y;
    p.z += lp.z;
    return p;
}

static Quaternion quat_normalize(const Quaternion& q) {
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (len2 == 1.0f) return q;
    if (len2 <= 0.0f) return {0.0f, 0.0f, 0.0f, 1.0f};
    const float inv = 1.0f / std::sqrt(len2);
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

static Quaternion quat_inverse(const Quaternion& q) {
    const Quaternion n = quat_normalize(q);
    return {-n.x, -n.y, -n.z, n.w};
}

// Applies the inverse of `a`'s local scale (zero axes map to zero, as Unity's inverse does).
static Vector3 divide_scale(const Vector3& v, const Vector3& s) {
    return {s.x != 0.0f ? v.x / s.x : 0.0f, s.y != 0.0f ? v.y / s.y : 0.0f, s.z != 0.0f ? v.z / s.z : 0.0f};
}

// Apply each inverse separately to preserve rounding and zero-scale axes. Roots and direct
// children of roots need no ancestor stack. Both paths use the same per-level operations.
template <bool Point>
static Vector3 inverse_local(const Transform* t, Vector3 v) {
    if constexpr (Point) {
        const Vector3 lp = t->class_id == ClassID::Transform ? t->local_position : t->effective_local_position();
        v = {v.x - lp.x, v.y - lp.y, v.z - lp.z};
    }
    const Quaternion& q = t->local_rotation;
    if (q.x != 0.0f || q.y != 0.0f || q.z != 0.0f) {
        const Quaternion inv = quat_inverse(q);
        v = Point ? rotate_hierarchy_point(inv, v) : rotate(inv, v);
    }
    const Vector3& s = t->local_scale;
    if (s.x != 1.0f || s.y != 1.0f || s.z != 1.0f) v = divide_scale(v, s);
    return v;
}

template <bool Point>
static Vector3 inverse_chain(const Transform* t, Vector3 v) {
    walk_ancestors_root_first(t, [&](const Transform* cur) { v = inverse_local<Point>(cur, v); });
    return v;
}

Vector3 Transform::transform_point(const Vector3& local_p) const {
    if (!parent) return transform_point_single(this, local_p);
    ensure_world_basis();
    return {
        cached_world_x_.x * local_p.x + cached_world_y_.x * local_p.y + cached_world_z_.x * local_p.z +
            cached_world_pos_.x,
        cached_world_x_.y * local_p.x + cached_world_y_.y * local_p.y + cached_world_z_.y * local_p.z +
            cached_world_pos_.y,
        cached_world_x_.z * local_p.x + cached_world_y_.z * local_p.y + cached_world_z_.z * local_p.z +
            cached_world_pos_.z,
    };
}

Vector3 Transform::inverse_transform_point(const Vector3& world_p) const {
    if (parent && parent->parent) return inverse_chain<true>(this, world_p);
    return inverse_local<true>(this, parent ? inverse_local<true>(parent, world_p) : world_p);
}

Vector3 Transform::transform_vector(const Vector3& local_v) const {
    if (!parent) {
        return rotate(local_rotation,
                      {local_v.x * local_scale.x, local_v.y * local_scale.y, local_v.z * local_scale.z});
    }
    ensure_world_basis();
    return {
        cached_world_x_.x * local_v.x + cached_world_y_.x * local_v.y + cached_world_z_.x * local_v.z,
        cached_world_x_.y * local_v.x + cached_world_y_.y * local_v.y + cached_world_z_.y * local_v.z,
        cached_world_x_.z * local_v.x + cached_world_y_.z * local_v.y + cached_world_z_.z * local_v.z,
    };
}

Vector3 Transform::inverse_transform_vector(const Vector3& world_v) const {
    if (parent && parent->parent) return inverse_chain<false>(this, world_v);
    return inverse_local<false>(this, parent ? inverse_local<false>(parent, world_v) : world_v);
}

Vector3 Transform::transform_direction(const Vector3& local_d) const {
    Vector3 v = (local_rotation.x != 0.0f || local_rotation.y != 0.0f || local_rotation.z != 0.0f)
                    ? rotate(local_rotation, local_d)
                    : local_d;
    for (const Transform* t = parent; t; t = t->parent) {
        v = apply_scale_signs(t->local_scale, v);
        const Quaternion& q = t->local_rotation;
        if (q.x != 0.0f || q.y != 0.0f || q.z != 0.0f) v = rotate(q, v);
    }
    return v;
}

Vector3 Transform::inverse_transform_direction(const Vector3& world_d) const {
    Vector3 v = world_d;
    if (parent) {
        walk_ancestors_root_first(parent, [&](const Transform* t) {
            const Quaternion& q = t->local_rotation;
            if (q.x != 0.0f || q.y != 0.0f || q.z != 0.0f) v = rotate(quat_inverse(q), v);
            v = apply_scale_signs(t->local_scale, v);
        });
    }
    if (local_rotation.x != 0.0f || local_rotation.y != 0.0f || local_rotation.z != 0.0f)
        v = rotate(quat_inverse(local_rotation), v);
    return v;
}

void Transform::set_position(const Vector3& world_pos) {
    set_local_position(parent ? parent->inverse_transform_point(world_pos) : world_pos);
}

Quaternion Transform::local_rotation_from_world(const Quaternion& world_rot) const {
    if (!parent) return world_rot;
    if (!parent->parent) {
        const Quaternion& p = parent->local_rotation;
        return conjugate_by_scale_signs(parent->local_scale, compose_rotation({-p.x, -p.y, -p.z, p.w}, world_rot));
    }
    // O(1) cached-parent fast path: parent->cached_world_rot_ holds the composed ancestor rotation
    // and kWorldNegScaleMask holds the cumulative product of ancestor scale signs. Since diagonal
    // reflection conjugation is an involutive SU(2) automorphism that commutes across ancestors:
    //   world_rot = parent_world_rot * C_total(local_rot)
    //   => local_rot = C_total(conj(parent_world_rot) * world_rot).
    const uint8_t pflags = parent->world_cache_flags_;
    if (pflags & kWorldPoseValid) {
        const Quaternion& pr = parent->cached_world_rot_;
        const Quaternion rel = compose_rotation({-pr.x, -pr.y, -pr.z, pr.w}, world_rot);
        return conjugate_by_sign_bits(pflags & kWorldNegScaleMask, rel);
    }
    Quaternion local = world_rot;
    // Apply each inverse separately, starting at the root.
    walk_ancestors_root_first(parent, [&](const Transform* t) {
        const Quaternion& p = t->local_rotation;
        local = conjugate_by_scale_signs(t->local_scale, compose_rotation({-p.x, -p.y, -p.z, p.w}, local));
    });
    return local;
}

void Transform::set_rotation(const Quaternion& world_rot) {
    set_local_rotation(local_rotation_from_world(world_rot));
}

void Transform::set_local_rotation(const Quaternion& v) {
    // Unity normalizes the local result once. Its SIMD reduction pairs the
    // squared components differently in alternating lanes.
    const float xx = v.x * v.x, yy = v.y * v.y, zz = v.z * v.z, ww = v.w * v.w;
    const float xz = std::sqrt((xx + yy) + (zz + ww));
    const float yw = std::sqrt((yy + zz) + (ww + xx));
    const Quaternion q = xz > 1e-15f && yw > 1e-15f
                             ? Quaternion{v.x / xz + 0.0f, v.y / yw + 0.0f, v.z / xz + 0.0f, v.w / yw + 0.0f}
                             : Quaternion{0, 0, 0, 1};
    if (local_rotation.x == q.x && local_rotation.y == q.y && local_rotation.z == q.z && local_rotation.w == q.w) return;
    local_rotation = q;
    mark_transform_changed();
}

bool Transform::set_local_pose(bool set_pos, const Vector3& lp, bool set_rot, const Quaternion& raw_lr,
                               bool suppress_physics2d_dirty) {
    bool changed = false;
    if (set_pos) {
        if (class_id == ClassID::Transform) {
            if (local_position.x != lp.x || local_position.y != lp.y || local_position.z != lp.z) {
                local_position = lp;
                changed = true;
            }
        } else {
            auto* rt = static_cast<RectTransform*>(this);
            const Vector2 ap = rt->anchor_pivot_in_parent();
            const Vector2 new_ap{lp.x - ap.x, lp.y - ap.y};
            if (local_position.x != lp.x || local_position.y != lp.y || local_position.z != lp.z ||
                rt->anchored_position.x != new_ap.x || rt->anchored_position.y != new_ap.y) {
                local_position = lp;
                rt->anchored_position = new_ap;
                changed = true;
            }
        }
    }
    if (set_rot) {
        Quaternion q;
        if (raw_lr.x == 0.0f && raw_lr.y == 0.0f) {
            const float len = std::sqrt(raw_lr.z * raw_lr.z + raw_lr.w * raw_lr.w);
            q = len > 1e-15f ? Quaternion{0.0f, 0.0f, raw_lr.z / len + 0.0f, raw_lr.w / len + 0.0f}
                             : Quaternion{0, 0, 0, 1};
        } else {
            const float xx = raw_lr.x * raw_lr.x, yy = raw_lr.y * raw_lr.y, zz = raw_lr.z * raw_lr.z,
                        ww = raw_lr.w * raw_lr.w;
            const float xz = std::sqrt((xx + yy) + (zz + ww));
            const float yw = std::sqrt((yy + zz) + (ww + xx));
            q = xz > 1e-15f && yw > 1e-15f
                    ? Quaternion{raw_lr.x / xz + 0.0f, raw_lr.y / yw + 0.0f, raw_lr.z / xz + 0.0f, raw_lr.w / yw + 0.0f}
                    : Quaternion{0, 0, 0, 1};
        }
        if (local_rotation.x != q.x || local_rotation.y != q.y || local_rotation.z != q.z || local_rotation.w != q.w) {
            local_rotation = q;
            changed = true;
        }
    }
    if (changed) {
        const bool notify_physics2d = !suppress_physics2d_dirty || (profile::main_thread_set() && !profile::on_main());
        mark_transform_changed_impl(anim_bound, bump_transform_change_generation(), notify_physics2d);
    }
    return changed;
}

Vector3 Transform::lossy_scale_from_cache() const noexcept {
    const Vector3& bx = cached_world_x_;
    const Vector3& by = cached_world_y_;
    const Vector3& bz = cached_world_z_;
    if (cached_world_rot_.x == 0.0f && cached_world_rot_.y == 0.0f && cached_world_rot_.z == 0.0f) {
        return {bx.x, by.y, bz.z};
    }
    const Quaternion inv_rot = quat_inverse(cached_world_rot_);
    const float x2 = inv_rot.x * 2.0f, y2 = inv_rot.y * 2.0f, z2 = inv_rot.z * 2.0f;
    const float xx = inv_rot.x * x2, yy = inv_rot.y * y2, zz = inv_rot.z * z2;
    const float xy = inv_rot.x * y2, xz = inv_rot.x * z2, yz = inv_rot.y * z2;
    const float wx = inv_rot.w * x2, wy = inv_rot.w * y2, wz = inv_rot.w * z2;
    return {
        (1.0f - (yy + zz)) * bx.x + (xy - wz) * bx.y + (xz + wy) * bx.z,
        (xy + wz) * by.x + (1.0f - (xx + zz)) * by.y + (yz - wx) * by.z,
        (xz - wy) * bz.x + (yz + wx) * bz.y + (1.0f - (xx + yy)) * bz.z,
    };
}

Vector3 Transform::lossy_scale() const {
    // A rotated root still projects its basis into the rotation frame.
    // The single-precision result can differ from localScale and sets the
    // dimensions PhysX uses for an attached collider.
    if (!parent && local_rotation.x == 0 && local_rotation.y == 0 && local_rotation.z == 0) return local_scale;
    ensure_world_basis();
    return lossy_scale_from_cache();
}

void Transform::world_pose_and_basis(Vector3& out_pos, Quaternion& out_rot,
                                     Vector3& out_wx, Vector3& out_wy, Vector3& out_wz) const {
    ensure_world_basis();
    out_pos = cached_world_pos_;
    out_rot = cached_world_rot_;
    out_wx = cached_world_x_;
    out_wy = cached_world_y_;
    out_wz = cached_world_z_;
}

void Transform::world_point_rot_lossy_scale(const Vector3& local_p,
                                            Vector3& out_wpoint, Quaternion& out_wrot, Vector3& out_lossy) const {
    if (!parent) {
        out_wpoint = transform_point_single(this, local_p);
        out_wrot = local_rotation;
        out_lossy = lossy_scale();
        return;
    }
    ensure_world_basis();
    out_wpoint = {
        cached_world_x_.x * local_p.x + cached_world_y_.x * local_p.y + cached_world_z_.x * local_p.z +
            cached_world_pos_.x,
        cached_world_x_.y * local_p.x + cached_world_y_.y * local_p.y + cached_world_z_.y * local_p.z +
            cached_world_pos_.y,
        cached_world_x_.z * local_p.x + cached_world_y_.z * local_p.y + cached_world_z_.z * local_p.z +
            cached_world_pos_.z,
    };
    out_wrot = cached_world_rot_;
    out_lossy = lossy_scale_from_cache();
}

void Transform::set_parent(Transform* new_parent, bool world_position_stays) {
    if (new_parent == this || parent == new_parent) return;
    if (new_parent && new_parent->is_child_of(this)) return;  // prevent cycle
    Vector3 world_pos{};
    Quaternion world_rot{0.0f, 0.0f, 0.0f, 1.0f};
    Vector3 old_lossy_scale{1.0f, 1.0f, 1.0f};
    if (world_position_stays) {
        world_pos = position();
        world_rot = rotation();
        old_lossy_scale = lossy_scale();
    }
    Transform* old_parent = parent;
    const bool ui_touched =
        (game_object && game_object->has_activity_observer(GameObject::kObserverUi)) ||
        (old_parent && old_parent->game_object && old_parent->game_object->has_activity_observer(GameObject::kObserverUi)) ||
        (new_parent && new_parent->game_object &&
         new_parent->game_object->has_activity_observer(GameObject::kObserverUi));
    const uint32_t sub_phys = physics_subtree_count;
    if (parent) {
        if (sub_phys > 0) parent->adjust_physics_subtree_count(-int32_t(sub_phys));
        auto& kids = parent->children;
        kids.erase(std::remove(kids.begin(), kids.end(), this), kids.end());
    }
    if (old_parent) old_parent->bump_subtree_structure();
#ifdef RADICAL_PHYSICS3D
    const bool notify_p3d =
        physics3d_watched || (game_object && game_object->has_activity_observer(GameObject::kObserverPhysics3D));
#endif
    parent = new_parent;
    mark_world_pose_dirty();
    if (has_changed_flags_ & kSubtreeHasQuiet) clear_quiet_subtree_slow();
    if (has_changed_flags_ & kBoneWatched) bump_bone_transform_generation();
    if (has_changed_flags_ & kJoint2DWatched) bump_joint2d_transform_generation();
    bump_transform_reparent_generation();
    if (sub_phys > 0) bump_physics2d_reparent_generation();
#ifdef RADICAL_PHYSICS3D
    if (notify_p3d) notify_physics3d_reparent(this, old_parent);
#endif
    if (parent) {
        if (sub_phys > 0) parent->adjust_physics_subtree_count(int32_t(sub_phys));
#ifdef RADICAL_PHYSICS3D
        if (physics3d_watched) parent->watch_physics3d();
#endif
        if (has_changed_flags_ & kBoneWatched) parent->watch_skin_bone();
        if (has_changed_flags_ & kJoint2DWatched) parent->watch_joint2d();
        parent->children.push_back(this);
        parent->bump_subtree_structure();
        propagate_clean_hint_up();
        if (parent->game_object && parent->game_object->scene_handle != 0) {
            const int32_t target_scene = parent->game_object->scene_handle;
            auto propagate = [&](auto&& self, Transform* t) -> void {
                if (!t) return;
                if (t->game_object) t->game_object->scene_handle = target_scene;
                for (Transform* ch : t->children) self(self, ch);
            };
            propagate(propagate, this);
        }
    }
    if (ui_touched) {
        if (game_object && game_object->has_activity_observer(GameObject::kObserverCanvas)) {
            notify_ui_structure_changed();
        } else {
            if (old_parent && old_parent->game_object) notify_ui_structure_changed_for(old_parent->game_object);
            if (new_parent && new_parent->game_object) notify_ui_structure_changed_for(new_parent->game_object);
            if ((!old_parent || !old_parent->game_object) && (!new_parent || !new_parent->game_object))
                notify_ui_structure_changed();
        }
    }
    if (world_position_stays) {
        set_position(world_pos);
        set_rotation(world_rot);
        if (parent) {
            // Preserve Unity's world lossyScale: divide old lossyScale by the unit-local-scale lossyScale
            // under the new parent (diag(R_world^-1 * M_parent * R_local)), matching Unity's SetParent.
            local_scale = {1.0f, 1.0f, 1.0f};
            mark_world_pose_dirty();
            const Vector3 unit_lossy = lossy_scale();
            local_scale = divide_scale(old_lossy_scale, unit_lossy);
        } else {
            local_scale = old_lossy_scale;
        }
    }
    mark_transform_changed();
    if (game_object) game_object->refresh_active_in_hierarchy(false);
}

bool Transform::is_child_of(const Transform* ancestor) const {
    if (!ancestor) return false;
    for (const Transform* t = this; t; t = t->parent)
        if (t == ancestor) return true;
    return false;
}

Rect RectTransform::rect() const {
    float width = size_delta.x;
    float height = size_delta.y;
    if (parent && parent->class_id == ClassID::RectTransform) {
        Rect pr = static_cast<const RectTransform*>(parent)->rect();
        width += (anchor_max.x - anchor_min.x) * pr.width;
        height += (anchor_max.y - anchor_min.y) * pr.height;
    }
    return {-pivot.x * width, -pivot.y * height, width, height};
}

Vector2 RectTransform::anchor_pivot_in_parent() const {
    if (parent && parent->class_id == ClassID::RectTransform) {
        Rect pr = static_cast<const RectTransform*>(parent)->rect();
        return {pr.x + (anchor_min.x * (1.0f - pivot.x) + anchor_max.x * pivot.x) * pr.width,
                pr.y + (anchor_min.y * (1.0f - pivot.y) + anchor_max.y * pivot.y) * pr.height};
    }
    return {0.0f, 0.0f};
}

Vector3 RectTransform::effective_local_position() const {
    Vector2 ap = anchor_pivot_in_parent();
    return {ap.x + anchored_position.x, ap.y + anchored_position.y, local_position.z};
}

void RectTransform::set_local_position(const Vector3& lp) {
    Vector2 ap = anchor_pivot_in_parent();
    const Vector2 new_ap{lp.x - ap.x, lp.y - ap.y};
    if (local_position.x == lp.x && local_position.y == lp.y && local_position.z == lp.z &&
        anchored_position.x == new_ap.x && anchored_position.y == new_ap.y)
        return;
    local_position = lp;
    anchored_position = new_ap;
    mark_transform_changed();
}

// Transform/physics/reparent/anim-write generations are read on the main thread; relaxed atomics keep
// any concurrent off-main writes race-free and tear-free on ARMv7 without emitting dmb ish barriers.
static std::atomic<uint64_t> g_transform_change_gen{1};
static std::atomic<uint64_t> g_physics_transform_change_gen{1};
static std::atomic<uint64_t> g_transform_reparent_gen{1};
static std::atomic<uint64_t> g_physics2d_reparent_gen{1};
static std::atomic<uint64_t> g_canvas_drive_gen{1};
static std::atomic<uint64_t> g_anim_write_epochs[kAnimWriteDomainCount] = {1, 1, 1, 1, 1, 1, 1, 1, 1};
// Main-thread dirty list of Transforms with physics_subtree_count > 0 (O(1) swap-and-pop via physics_dirty_slot).
static std::vector<Transform*> g_physics_dirty_transforms;
static std::atomic<bool> g_physics_dirty_overflow{false};
#ifdef RADICAL_PHYSICS3D
// Main-thread dirty list of physics3d-watched Transforms (O(1) swap-and-pop via physics3d_dirty_slot).
static std::vector<Transform*> g_physics3d_dirty_transforms;
static std::atomic<bool> g_physics3d_dirty_overflow{false};
#endif

uint64_t anim_write_epoch(AnimWriteDomain d) noexcept {
    const uint8_t idx = uint8_t(d);
    return idx < kAnimWriteDomainCount ? g_anim_write_epochs[idx].load(std::memory_order_relaxed) : 0;
}

void bump_anim_write_epoch(AnimWriteDomain d) noexcept {
    const uint8_t idx = uint8_t(d);
    if (idx < kAnimWriteDomainCount) g_anim_write_epochs[idx].fetch_add(1, std::memory_order_relaxed);
}

uint64_t anim_retire_epoch() noexcept { return g_anim_retire_epoch.load(std::memory_order_acquire); }
uint64_t cull_retire_epoch() noexcept { return g_cull_retire_epoch.load(std::memory_order_acquire); }

uint64_t anim_asset_retire_epoch() noexcept { return g_anim_asset_retire_epoch.load(std::memory_order_acquire); }

uint64_t sprite_retire_epoch() noexcept { return g_sprite_retire_epoch.load(std::memory_order_acquire); }

uint64_t texture_asset_retire_epoch() noexcept {
    return g_texture_asset_retire_epoch.load(std::memory_order_acquire);
}

uint64_t physics3d_retire_epoch() noexcept { return g_physics3d_retire_epoch.load(std::memory_order_acquire); }

uint64_t transform_change_generation() noexcept { return g_transform_change_gen.load(std::memory_order_relaxed); }

uint64_t bump_transform_change_generation() noexcept {
    return g_transform_change_gen.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint64_t reserve_transform_versions(size_t count) noexcept {
    return g_transform_change_gen.fetch_add(count, std::memory_order_relaxed) + 1;
}

uint64_t physics_transform_change_generation() noexcept {
    return g_physics_transform_change_gen.load(std::memory_order_relaxed);
}

uint64_t bump_physics_transform_change_generation() noexcept {
    return g_physics_transform_change_gen.fetch_add(1, std::memory_order_relaxed) + 1;
}

bool has_physics_dirty_transforms() noexcept {
    return !g_physics_dirty_transforms.empty() || g_physics_dirty_overflow.load(std::memory_order_acquire);
}

bool take_physics_dirty_transforms(std::vector<Transform*>& out) noexcept {
    out.clear();
    out.swap(g_physics_dirty_transforms);
    return g_physics_dirty_overflow.exchange(false, std::memory_order_acq_rel);
}

void clear_physics_dirty_flags(std::vector<Transform*>& list) noexcept {
    for (Transform* t : list)
        if (t) t->physics_dirty_slot = ~uint32_t(0);
    list.clear();
}

void clear_physics_dirty_transforms() noexcept {
    g_physics_dirty_overflow.store(false, std::memory_order_release);
    for (Transform* t : g_physics_dirty_transforms)
        if (t) t->physics_dirty_slot = ~uint32_t(0);
    g_physics_dirty_transforms.clear();
}

void Transform::mark_physics_dirty() noexcept {
    if (!destroyed && !destroying) {
        if (profile::main_thread_set() && !profile::on_main()) {
            g_physics_dirty_overflow.store(true, std::memory_order_release);
        } else if (physics_dirty_slot == ~uint32_t(0)) {
            try {
                physics_dirty_slot = uint32_t(g_physics_dirty_transforms.size());
                g_physics_dirty_transforms.push_back(this);
            } catch (...) {
                physics_dirty_slot = ~uint32_t(0);
                g_physics_dirty_overflow.store(true, std::memory_order_release);
            }
        }
    }
    bump_physics_transform_change_generation();
}

void Transform::clear_physics_dirty() noexcept {
    if (profile::main_thread_set() && !profile::on_main()) {
        g_physics_dirty_overflow.store(true, std::memory_order_release);
        return;
    }
    const uint32_t idx = physics_dirty_slot;
    if (idx == ~uint32_t(0)) return;
    physics_dirty_slot = ~uint32_t(0);
    if (idx < g_physics_dirty_transforms.size() && g_physics_dirty_transforms[idx] == this) {
        Transform* last = g_physics_dirty_transforms.back();
        if (last != this) {
            g_physics_dirty_transforms[idx] = last;
            last->physics_dirty_slot = idx;
        }
        g_physics_dirty_transforms.pop_back();
    }
}

void Transform::adjust_physics_subtree_count(int32_t delta) noexcept {
    if (delta == 0) return;
    for (Transform* cur = this; cur; cur = cur->parent) {
        if (delta > 0) {
            cur->physics_subtree_count += uint32_t(delta);
        } else {
            const uint32_t sub = uint32_t(-delta);
            cur->physics_subtree_count = cur->physics_subtree_count >= sub ? (cur->physics_subtree_count - sub) : 0;
        }
    }
}

void Transform::attach_parent_direct(Transform* new_parent) noexcept {
    parent = new_parent;
    mark_world_pose_dirty();
    if (has_changed_flags_ & kSubtreeHasQuiet) clear_quiet_subtree_slow();
    if (has_changed_flags_ & kBoneWatched) {
        bump_bone_transform_generation();
        if (new_parent) new_parent->watch_skin_bone();
    }
    if (has_changed_flags_ & kJoint2DWatched) {
        bump_joint2d_transform_generation();
        if (new_parent) new_parent->watch_joint2d();
    }
    if (new_parent) {
        if (physics_subtree_count > 0) new_parent->adjust_physics_subtree_count(int32_t(physics_subtree_count));
        propagate_clean_hint_up();
    }
#ifdef RADICAL_PHYSICS3D
    if (new_parent && physics3d_watched) new_parent->watch_physics3d();
#endif
}

#ifdef RADICAL_PHYSICS3D
bool take_physics3d_dirty_transforms(std::vector<Transform*>& out) noexcept {
    out.clear();
    out.swap(g_physics3d_dirty_transforms);
    return g_physics3d_dirty_overflow.exchange(false, std::memory_order_acq_rel);
}

void clear_physics3d_dirty_flags(std::vector<Transform*>& list) noexcept {
    for (Transform* t : list)
        if (t) t->physics3d_dirty_slot = ~uint32_t(0);
    list.clear();
}

void clear_physics3d_dirty_transforms() noexcept {
    g_physics3d_dirty_overflow.store(false, std::memory_order_release);
    for (Transform* t : g_physics3d_dirty_transforms)
        if (t) t->physics3d_dirty_slot = ~uint32_t(0);
    g_physics3d_dirty_transforms.clear();
}

static uint32_t g_physics3d_dirty_suppress_depth = 0;

Physics3DDirtySuppressGuard::Physics3DDirtySuppressGuard() noexcept { ++g_physics3d_dirty_suppress_depth; }
Physics3DDirtySuppressGuard::~Physics3DDirtySuppressGuard() noexcept { --g_physics3d_dirty_suppress_depth; }

void Transform::mark_physics3d_dirty() noexcept {
    if (g_physics3d_dirty_suppress_depth != 0 && (!profile::main_thread_set() || profile::on_main())) return;
    if (!destroyed && !destroying) {
        if (profile::main_thread_set() && !profile::on_main()) {
            g_physics3d_dirty_overflow.store(true, std::memory_order_release);
        } else if (physics3d_dirty_slot == ~uint32_t(0)) {
            try {
                physics3d_dirty_slot = uint32_t(g_physics3d_dirty_transforms.size());
                g_physics3d_dirty_transforms.push_back(this);
            } catch (...) {
                physics3d_dirty_slot = ~uint32_t(0);
                g_physics3d_dirty_overflow.store(true, std::memory_order_release);
            }
        }
    }
    physics3d_change_generation.fetch_add(1, std::memory_order_relaxed);
}

void Transform::clear_physics3d_dirty() noexcept {
    if (profile::main_thread_set() && !profile::on_main()) {
        g_physics3d_dirty_overflow.store(true, std::memory_order_release);
        return;
    }
    const uint32_t idx = physics3d_dirty_slot;
    if (idx == ~uint32_t(0)) return;
    physics3d_dirty_slot = ~uint32_t(0);
    if (idx < g_physics3d_dirty_transforms.size() && g_physics3d_dirty_transforms[idx] == this) {
        Transform* last = g_physics3d_dirty_transforms.back();
        if (last != this) {
            g_physics3d_dirty_transforms[idx] = last;
            last->physics3d_dirty_slot = idx;
        }
        g_physics3d_dirty_transforms.pop_back();
    }
}
static std::atomic<uint64_t> g_physics3d_reparent_gen{1};
static std::atomic<Physics3DReparentHook> g_physics3d_reparent_hook{nullptr};

uint64_t physics3d_reparent_generation() noexcept {
    return g_physics3d_reparent_gen.load(std::memory_order_relaxed);
}

uint64_t bump_physics3d_reparent_generation() noexcept {
    return g_physics3d_reparent_gen.fetch_add(1, std::memory_order_relaxed) + 1;
}

void set_physics3d_reparent_hook(Physics3DReparentHook hook) {
    g_physics3d_reparent_hook.store(hook, std::memory_order_release);
}

void notify_physics3d_reparent(Transform* t, Transform* old_parent) noexcept {
    if (t) {
        if (Physics3DReparentHook hook = g_physics3d_reparent_hook.load(std::memory_order_acquire)) {
            hook(t, old_parent);
            return;
        }
    }
    bump_physics3d_reparent_generation();
}
#endif

uint64_t transform_reparent_generation() noexcept {
    return g_transform_reparent_gen.load(std::memory_order_relaxed);
}

uint64_t bump_transform_reparent_generation() noexcept {
    return g_transform_reparent_gen.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint64_t physics2d_reparent_generation() noexcept {
    return g_physics2d_reparent_gen.load(std::memory_order_relaxed);
}

uint64_t bump_physics2d_reparent_generation() noexcept {
    return g_physics2d_reparent_gen.fetch_add(1, std::memory_order_relaxed) + 1;
}

uint64_t canvas_drive_generation() noexcept { return g_canvas_drive_gen.load(std::memory_order_acquire); }

uint64_t bump_canvas_drive_generation() noexcept {
    return g_canvas_drive_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
}

static std::atomic<uint64_t> g_physics_component_move_gen{1};

uint64_t physics_component_move_generation() noexcept {
    return g_physics_component_move_gen.load(std::memory_order_acquire);
}

uint64_t bump_physics_component_move_generation() noexcept {
    return g_physics_component_move_gen.fetch_add(1, std::memory_order_acq_rel) + 1;
}

static std::atomic<uint64_t> g_layer_generation{0};
static std::atomic<uint64_t> g_physics2d_layer_generation{0};
static std::atomic<Physics2DLayerHook> g_physics2d_layer_hook{nullptr};
static std::atomic<uint64_t> g_physics3d_layer_generation{0};
static std::atomic<Physics3DLayerHook> g_physics3d_layer_hook{nullptr};

uint64_t layer_generation() { return g_layer_generation.load(std::memory_order_acquire); }

void bump_layer_generation() {
    g_layer_generation.fetch_add(1, std::memory_order_release);
    g_physics2d_layer_generation.fetch_add(1, std::memory_order_release);
    g_physics3d_layer_generation.fetch_add(1, std::memory_order_release);
}

uint64_t physics2d_layer_generation() noexcept {
    return g_physics2d_layer_generation.load(std::memory_order_acquire);
}

void bump_physics2d_layer_generation() noexcept {
    g_physics2d_layer_generation.fetch_add(1, std::memory_order_release);
}

void set_physics2d_layer_hook(Physics2DLayerHook hook) {
    g_physics2d_layer_hook.store(hook, std::memory_order_release);
}

uint64_t physics3d_layer_generation() noexcept {
    return g_physics3d_layer_generation.load(std::memory_order_acquire);
}

void set_physics3d_layer_hook(Physics3DLayerHook hook) {
    g_physics3d_layer_hook.store(hook, std::memory_order_release);
}

void bump_layer_generation_for(GameObject* go) {
    g_layer_generation.fetch_add(1, std::memory_order_release);
    if (go) {
        if (Physics2DLayerHook hook2d = g_physics2d_layer_hook.load(std::memory_order_acquire)) {
            hook2d(go);
        } else {
            g_physics2d_layer_generation.fetch_add(1, std::memory_order_release);
        }
        if (Physics3DLayerHook hook3d = g_physics3d_layer_hook.load(std::memory_order_acquire)) {
            hook3d(go);
            return;
        }
        g_physics3d_layer_generation.fetch_add(1, std::memory_order_release);
        return;
    }
    g_physics2d_layer_generation.fetch_add(1, std::memory_order_release);
    g_physics3d_layer_generation.fetch_add(1, std::memory_order_release);
}

int32_t instance_id_offset() {
    // Object is not standard-layout (it has a vtable), but GCC and Clang define offsetof for
    // it the obvious way, and every native object starts with the Object base.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    return static_cast<int32_t>(offsetof(Object, instance_id));
#pragma GCC diagnostic pop
}

ObjectSnapshot::ObjectSnapshot(std::vector<Object*>&& objects, bool active, bool on_main) noexcept
    : objects_(std::move(objects)),
#ifndef NDEBUG
      owner_(std::this_thread::get_id()),
#endif
      active_(active),
      on_main_(on_main) {}

ObjectSnapshot::~ObjectSnapshot() {
    if (!active_) return;
    assert(owner_ == std::this_thread::get_id() && "ObjectSnapshot must be destroyed on the thread that created it");
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    current_snapshot_depth(on_main_)--;
    g_active_snapshots--;
    if (g_destroy_waiters > 0) g_snapshot_cv.notify_all();
}

ObjectSnapshot all_objects() {
    std::vector<Object*> out;
    const bool on_main = profile::on_main();
    {
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        out.reserve(g_live_count);
        for (Object* o : g_slots)
            if (o) out.push_back(o);
        // Increment only after allocations succeed so bad_alloc cannot leak g_active_snapshots.
        g_active_snapshots++;
        current_snapshot_depth(on_main)++;
    }
    return ObjectSnapshot(std::move(out), true, on_main);
}

ObjectSnapshot snapshot_guard() {
    const bool on_main = profile::on_main();
    {
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        g_active_snapshots++;
        current_snapshot_depth(on_main)++;
    }
    return ObjectSnapshot({}, true, on_main);
}

void bump_managed_class_epoch() noexcept { g_managed_class_epoch.fetch_add(1, std::memory_order_release); }

uint64_t managed_class_epoch() noexcept { return g_managed_class_epoch.load(std::memory_order_acquire); }

uint64_t live_classes_generation() noexcept { return g_live_classes_generation.load(std::memory_order_acquire); }

size_t live_object_count() {
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    return g_live_count;
}

ObjectSnapshot objects_of_class_raw(ClassID id) {
    std::vector<Object*> out;
    const bool on_main = profile::on_main();
    {
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        auto it = g_classes.find(int32_t(id));
        if (it != g_classes.end()) out = it->second;
        // Increment only after allocations succeed so bad_alloc cannot leak g_active_snapshots.
        g_active_snapshots++;
        current_snapshot_depth(on_main)++;
    }
    return ObjectSnapshot(std::move(out), true, on_main);
}

ObjectSnapshot objects_with_tag_id(uint16_t tag_id) {
    if (tag_id == 0) return objects_of_class_raw(ClassID::GameObject);
    std::vector<Object*> out;
    const bool on_main = profile::on_main();
    {
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        if (tag_id >= g_tag_buckets.size() || g_tag_buckets[tag_id].empty())
            return ObjectSnapshot({}, false, on_main);
        out = g_tag_buckets[tag_id];
        // Increment only after allocations succeed so bad_alloc cannot leak g_active_snapshots.
        g_active_snapshots++;
        current_snapshot_depth(on_main)++;
    }
    return ObjectSnapshot(std::move(out), true, on_main);
}

std::vector<ClassID> live_class_ids() {
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    std::vector<ClassID> ids;
    for (auto& [id, objects] : g_classes)
        if (!objects.empty()) ids.push_back(ClassID(id));
    return ids;
}

ObjectSnapshot objects_of_classes(const std::vector<ClassID>& ids) {
    std::vector<Object*> out;
    const bool on_main = profile::on_main();
    {
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        size_t n = 0;
        for (ClassID id : ids)
            if (auto it = g_classes.find(int32_t(id)); it != g_classes.end()) n += it->second.size();
        out.reserve(n);
        for (ClassID id : ids)
            if (auto it = g_classes.find(int32_t(id)); it != g_classes.end())
                out.insert(out.end(), it->second.begin(), it->second.end());
        // Increment only after allocations succeed so bad_alloc cannot leak g_active_snapshots.
        g_active_snapshots++;
        current_snapshot_depth(on_main)++;
    }
    return ObjectSnapshot(std::move(out), true, on_main);
}

ObjectTableMemory object_table_memory() {
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    ObjectTableMemory m;
    m.slots.add(g_slots.capacity() * sizeof(Object*));
    m.slots.add(g_free_slots.capacity() * sizeof(uint32_t));
    m.live.add(g_live.slots.capacity() * sizeof(Object*));
    for (auto& c : g_classes) m.classes.add(c.second.capacity() * sizeof(Object*));
    m.classes.add(g_tag_buckets.capacity() * sizeof(std::vector<Object*>));
    for (const auto& b : g_tag_buckets) m.classes.add(b.capacity() * sizeof(Object*));
    m.moved_count = g_persistent_pages.live_count + g_recycled_pages.live_count + g_moved.size();
    g_persistent_pages.add_memory(m.moved);
    g_recycled_pages.add_memory(m.moved);
    if (!g_moved.empty() || g_moved.bucket_count() > 0) {
        m.moved.add_repeated(g_moved.size(), sizeof(void*) + sizeof(std::pair<const int32_t, Object*>));
        m.moved.add(g_moved.bucket_count() * sizeof(void*));
    }
    {
        NameInternPool& pool = name_pool();
        std::lock_guard<platform::Mutex> plock(pool.mtx);
        if (!pool.by_text.empty() || pool.by_text.bucket_count() > 0) {
            m.slots.add_repeated(pool.by_text.size(),
                                 sizeof(void*) + sizeof(std::pair<const std::string_view, CompactName::Entry*>));
            m.slots.add(pool.by_text.bucket_count() * sizeof(void*));
        }
    }
    return m;
}

HeapBytes object_table_bytes() { return object_table_memory().total(); }

uint64_t class_generation(ClassID id) { return generation_of(id).load(std::memory_order_acquire); }

static ClassDeltaState& class_delta_locked(ClassID id, const void* reader_tag) {
    assert(reader_tag);
    const int32_t cid = int32_t(id);
    for (auto& d : g_class_deltas)
        if (d.class_id == cid && d.reader_tag == reader_tag) return d;
    // An uninitialized reader needs the same snapshot as an overflowed one.
    g_class_deltas.push_back(ClassDeltaState{cid, true, reader_tag, {}});
    return g_class_deltas.back();
}

uint64_t reset_class_delta(ClassID id, const void* reader_tag) {
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    auto& d = class_delta_locked(id, reader_tag);
    d.overflow = false;
    d.events.clear();
    return generation_of(id).load(std::memory_order_acquire);
}

ClassDeltaBatch drain_class_delta(ClassID id, const void* reader_tag) {
    bool full_reset = false;
    uint64_t generation = 0;
    std::vector<std::pair<Object*, bool>> events;
    const bool on_main = profile::on_main();
    {
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        auto& d = class_delta_locked(id, reader_tag);
        if (d.overflow) {
            full_reset = true;
            if (auto it = g_classes.find(int32_t(id)); it != g_classes.end()) {
                events.reserve(it->second.size());
                for (Object* o : it->second) events.emplace_back(o, true);
            }
            d.overflow = false;
            d.events.clear();
        } else {
            events.swap(d.events);
        }
        generation = generation_of(id).load(std::memory_order_acquire);
        g_active_snapshots++;
        current_snapshot_depth(on_main)++;
    }
    std::vector<Object*> snap_empty;
    return ClassDeltaBatch{full_reset, generation, std::move(events),
                           ObjectSnapshot(std::move(snap_empty), true, on_main)};
}

void note_object_reclassified(Object* o) noexcept {
    if (!o) return;
    const ClassID cid = o->class_id;
    if (cid != ClassID::MonoBehaviour && cid != ClassID::Placeholder) return;
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    if (!o->registered_.load(std::memory_order_acquire) || o->is_destroyed()) return;
    record_class_delta_locked(cid, o, false);
    record_class_delta_locked(cid, o, true);
    generation_of(cid).fetch_add(1, std::memory_order_release);
}

uint64_t object_retire_epoch() noexcept { return g_object_retire_epoch.load(std::memory_order_acquire); }
uint64_t instance_id_change_epoch() noexcept { return g_instance_id_change_epoch.load(std::memory_order_acquire); }
uint64_t compact_name_rename_epoch() noexcept { return g_compact_name_rename_epoch.load(std::memory_order_acquire); }
uint64_t compact_name_any_write_epoch() noexcept { return g_compact_name_any_write_epoch.load(std::memory_order_acquire); }
uint64_t mesh_cull_epoch() noexcept { return g_mesh_cull_epoch.load(std::memory_order_acquire); }
void bump_mesh_cull_epoch() noexcept { g_mesh_cull_epoch.fetch_add(1, std::memory_order_release); }
void note_compact_name_write(bool was_nonempty) noexcept {
    g_compact_name_any_write_epoch.fetch_add(1, std::memory_order_release);
    if (was_nonempty) g_compact_name_rename_epoch.fetch_add(1, std::memory_order_release);
}

Object* find_object(int32_t instance_id) {
    if (instance_id == 0) return nullptr;
    if (profile::on_main()) {
        uint32_t entry_ep = 0;
        if (Object* hit = g_main_cache.lookup_id_entry(instance_id, entry_ep);
            hit && entry_ep == g_main_id_epoch.load(std::memory_order_relaxed))
            return hit;
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        Object* o = find_object_locked(instance_id);
        if (o) g_main_cache.insert_id(instance_id, o, g_main_id_epoch.load(std::memory_order_relaxed));
        return o;
    }
    // Worker threads validate directly under g_objects_mutex (no TLS epoch cache) so a paused worker
    // can never return a stale entry after a main-thread destroy or re-ID.
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    return find_object_locked(instance_id);
}

bool set_instance_id(Object* o, int32_t instance_id) {
    if (!o || instance_id == 0) return false;
    const bool on_main = profile::on_main();
    if (__builtin_expect(!on_main && profile::main_thread_set(), 0)) {
        static std::atomic<bool> warned_off_main{false};
        if (!warned_off_main.exchange(true, std::memory_order_relaxed))
            RWARN("object", "set_instance_id(%d) called off the main thread (%s %d)", instance_id,
                  class_id_name(o->class_id), o->instance_id);
    }
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    if (!g_live.contains(o) || o->is_destroyed()) return false;
    if (o->instance_id == instance_id) return true;
    if (Object* existing = find_object_locked(instance_id); existing && existing != o) {
        RWARN("object", "set_instance_id(%d): id already in use by %s", instance_id,
              class_id_name(existing->class_id));
        return false;
    }
    const int32_t old_id = o->instance_id;
    // Insert the new mapping before mutating o->instance_id or removing old_id so a std::bad_alloc
    // inside insert_moved_locked leaves the registry, o->instance_id, and g_main_cache unchanged.
    if (instance_id != slot_id(o->slot)) insert_moved_locked(instance_id, o);
    // Commit point (noexcept).
    o->instance_id = instance_id;
    g_object_retire_epoch.fetch_add(1, std::memory_order_release);
    g_anim_retire_epoch.fetch_add(1, std::memory_order_release);
    if (o->is_cull_bound()) g_cull_retire_epoch.fetch_add(1, std::memory_order_release);
    if (o->class_id == ClassID::AnimationClip || o->class_id == ClassID::AnimatorController ||
        o->class_id == ClassID::AnimatorOverrideController || o->class_id == ClassID::Avatar) {
        g_anim_asset_retire_epoch.fetch_add(1, std::memory_order_release);
    } else if (o->class_id == ClassID::Sprite) {
        g_sprite_retire_epoch.fetch_add(1, std::memory_order_release);
    } else if (o->class_id == ClassID::Texture2D || o->class_id == ClassID::Cubemap) {
        g_texture_asset_retire_epoch.fetch_add(1, std::memory_order_release);
    }
    if (is_physics3d_retire_class(o->class_id)) {
        g_physics3d_retire_epoch.fetch_add(1, std::memory_order_release);
    }
    g_instance_id_change_epoch.fetch_add(1, std::memory_order_release);
    if (old_id != slot_id(o->slot)) erase_moved_locked(old_id, o);
    if (on_main) {
        evict_main_id(old_id);
        g_main_cache.insert_id(instance_id, o, g_main_id_epoch.load(std::memory_order_relaxed));
    } else {
        bump_epoch32_locked(g_main_id_epoch);
    }
    return true;
}

Object* object_from_ptr(intptr_t ptr) {
    if (!ptr) return nullptr;
    Object* o = reinterpret_cast<Object*>(ptr);
    if (profile::on_main()) {
        uint32_t entry_ep = 0;
        if (g_main_cache.find_live_entry(o, entry_ep) &&
            entry_ep == g_main_destroy_epoch.load(std::memory_order_relaxed))
            return o;
        std::lock_guard<platform::Mutex> lock(g_objects_mutex);
        if (!g_live.contains(o)) return nullptr;
        g_main_cache.insert_live(o, g_main_destroy_epoch.load(std::memory_order_relaxed));
        return o;
    }
    // Worker threads validate directly under g_objects_mutex (no TLS epoch cache).
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    return g_live.contains(o) ? o : nullptr;
}

void resolve_live_object_ptrs(const intptr_t* ptrs, size_t count, std::vector<Object*>& out) {
    if (!ptrs || count == 0) return;
    std::lock_guard<platform::Mutex> lock(g_objects_mutex);
    for (size_t i = 0; i < count; i++) {
        const intptr_t p = ptrs[i];
        if (!p) continue;
        Object* o = reinterpret_cast<Object*>(p);
        if (g_live.contains(o) && !o->is_destroyed()) out.push_back(o);
    }
}

const anim::ControllerData* RuntimeAnimatorController::effective_data() const {
    // An override controller's chain is short; a cycle (never made by Unity) stops at the depth limit.
    const RuntimeAnimatorController* c = this;
    for (int depth = 0; c && depth < 8; depth++) {
        if (c->data) return c->data.get();
        c = c->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(c->base_controller)) ? c->base_controller
                                                                                                    : nullptr;
    }
    return nullptr;
}

namespace {

AnimationClip* resolve_clip_at(const RuntimeAnimatorController* c, uint32_t clip_index, int depth) {
    if (!c || depth > 8) return nullptr;
    AnimationClip* clip = nullptr;
    if (c->data) {
        if (clip_index < c->clips.size()) clip = c->clips[clip_index];
    } else if (c->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(c->base_controller))) {
        clip = resolve_clip_at(c->base_controller, clip_index, depth + 1);
    }
    if (clip) {
        for (const auto& ov : c->overrides) {
            if (ov.first == clip && ov.second) {
                clip = ov.second;
                break;
            }
        }
    }
    return clip;
}

}  // namespace

AnimationClip* RuntimeAnimatorController::resolve_clip(uint32_t clip_index) const {
    AnimationClip* clip = resolve_clip_at(this, clip_index, 0);
    return (clip && object_from_ptr(reinterpret_cast<intptr_t>(clip))) ? clip : nullptr;
}

std::vector<AnimationClip*> RuntimeAnimatorController::all_clips() const {
    const RuntimeAnimatorController* owner = this;
    for (int depth = 0; owner && !owner->data && depth < 8; depth++)
        owner = owner->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(owner->base_controller))
                    ? owner->base_controller
                    : nullptr;
    std::vector<AnimationClip*> out;
    if (!owner) return out;
    for (uint32_t i = 0; i < owner->clips.size(); i++)
        if (AnimationClip* c = resolve_clip(i)) out.push_back(c);
    return out;
}

namespace {

struct AnimCurveCacheEntry {
    intptr_t handle = 0;
    NativeAnimationCurve* curve = nullptr;
    uint32_t gen = 0;
};
constexpr size_t kAnimCurveCacheSize = 128;
constexpr size_t kAnimCurveCacheMask = kAnimCurveCacheSize - 1;

struct AnimCurveSlot {
    std::shared_ptr<NativeAnimationCurve> curve;
    uintptr_t gen = 1;
};

// Immortal singleton so process-exit destructors never touch destroyed statics. Uses generational
// handles (detail::pack_handle) so stale IntPtrs never alias newly created curves after reclamation.
struct AnimCurveRegistry {
    platform::Mutex mutex;
    std::vector<AnimCurveSlot> slots;
    std::vector<size_t> free_slots;
    size_t live_count = 0;
    // Bumped whenever a curve is destroyed so the main-thread direct-mapped cache never returns a stale entry.
    // 32-bit (skipping 0 on wrap, like g_main_destroy_epoch) so ARMv7 avoids 64-bit ldrexd/clrex on Evaluate().
    std::atomic<uint32_t> destroy_gen{1};
    // destroy_animation_curve() defers freeing the shared_ptr here until the main thread runs flush_graveyard(),
    // guaranteeing that main-thread cached pointers remain valid memory for the duration of evaluate_animation_curve().
    std::vector<std::shared_ptr<NativeAnimationCurve>> graveyard;
    std::atomic<size_t> graveyard_count{0};
    AnimCurveCacheEntry main_cache[kAnimCurveCacheSize]{};
};

AnimCurveRegistry& anim_curve_registry() {
    static auto* reg = new AnimCurveRegistry();
    return *reg;
}

void drain_anim_curve_graveyard() {
    AnimCurveRegistry& reg = anim_curve_registry();
    if (reg.graveyard_count.load(std::memory_order_acquire) == 0) return;
    if (profile::on_main()) std::fill(std::begin(reg.main_cache), std::end(reg.main_cache), AnimCurveCacheEntry{});
    std::vector<std::shared_ptr<NativeAnimationCurve>> doomed;
    {
        std::lock_guard<platform::Mutex> lock(reg.mutex);
        doomed.swap(reg.graveyard);
        reg.graveyard_count.store(0, std::memory_order_release);
    }
    // Release shared_ptrs outside reg.mutex.
}

struct SpinRwWaitBucket {
    platform::Mutex mu;
    platform::CondVar cv;
};
constexpr size_t kSpinRwBuckets = 16;
struct SpinRwWaitTable {
    SpinRwWaitBucket buckets[kSpinRwBuckets];
};
SpinRwWaitBucket& spin_rw_bucket(const void* addr) noexcept {
    static auto* table = new SpinRwWaitTable();
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    return table->buckets[((p >> 4) ^ (p >> 10)) & (kSpinRwBuckets - 1)];
}
constexpr int kSpinRwSpinLimit = 64;

}  // namespace

void SpinRwMutex::wake_waiters() noexcept {
    SpinRwWaitBucket& b = spin_rw_bucket(this);
    std::lock_guard<platform::Mutex> lk(b.mu);
    state.fetch_and(~kWaiters, std::memory_order_acq_rel);
    b.cv.notify_all();
}

void SpinRwMutex::lock_slow() noexcept {
    for (int i = 0; i < kSpinRwSpinLimit; ++i) {
        uint32_t cur = state.load(std::memory_order_relaxed);
        if ((cur & ~kWaiters) == 0u) {
            if (state.compare_exchange_weak(cur, cur | kWriter, std::memory_order_acquire, std::memory_order_relaxed))
                return;
        }
    }
    SpinRwWaitBucket& b = spin_rw_bucket(this);
    std::unique_lock<platform::Mutex> lk(b.mu);
    for (;;) {
        uint32_t cur = state.load(std::memory_order_acquire);
        if ((cur & ~kWaiters) == 0u) {
            if (state.compare_exchange_weak(cur, cur | kWriter, std::memory_order_acquire, std::memory_order_relaxed))
                return;
            continue;
        }
        if ((cur & kWaiters) == 0u) {
            cur = state.fetch_or(kWaiters, std::memory_order_acq_rel) | kWaiters;
            if ((cur & ~kWaiters) == 0u) continue;
        }
        b.cv.wait(lk);
    }
}

void SpinRwMutex::lock_shared_slow() noexcept {
    const uint32_t undo_prev = state.fetch_sub(kReaderUnit, std::memory_order_release);
    if ((undo_prev & ~kWriter) == (kReaderUnit | kWaiters)) wake_waiters();

    for (int i = 0; i < kSpinRwSpinLimit; ++i) {
        uint32_t cur = state.load(std::memory_order_relaxed);
        if ((cur & kWriter) == 0u) {
            if (state.compare_exchange_weak(cur, cur + kReaderUnit, std::memory_order_acquire,
                                            std::memory_order_relaxed))
                return;
        }
    }
    SpinRwWaitBucket& b = spin_rw_bucket(this);
    std::unique_lock<platform::Mutex> lk(b.mu);
    for (;;) {
        uint32_t cur = state.load(std::memory_order_acquire);
        if ((cur & kWriter) == 0u) {
            if (state.compare_exchange_weak(cur, cur + kReaderUnit, std::memory_order_acquire,
                                            std::memory_order_relaxed))
                return;
            continue;
        }
        if ((cur & kWaiters) == 0u) {
            cur = state.fetch_or(kWaiters, std::memory_order_acq_rel) | kWaiters;
            if ((cur & kWriter) == 0u) continue;
        }
        b.cv.wait(lk);
    }
}

intptr_t create_rect_offset(int32_t left, int32_t right, int32_t top, int32_t bottom) {
    return NativeHandleTable<NativeRectOffset>::global().create(left, right, top, bottom);
}

NativeRectOffset* rect_offset_from_ptr(intptr_t handle) {
    return NativeHandleTable<NativeRectOffset>::global().lookup(handle);
}

void destroy_rect_offset(intptr_t handle) {
    NativeHandleTable<NativeRectOffset>::global().destroy(handle);
}

size_t rect_offset_live_count_for_test() {
    return NativeHandleTable<NativeRectOffset>::global().live_count();
}

size_t rect_offset_graveyard_size_for_test() {
    return NativeHandleTable<NativeRectOffset>::global().graveyard_size();
}

namespace {

float quantize_gradient_time(float t) {
    const float c = t > 0.0f ? (t < 1.0f ? t : 1.0f) : 0.0f;
    const uint16_t u = uint16_t(c * 65535.0f + 0.5f);
    return float(u) / 65535.0f;
}

float srgb_to_linear_exact(float c) {
    if (c <= 0.04045f) return c / 12.92f;
    return detmath::pow((c + 0.055f) / 1.055f, 2.4f);
}

float linear_to_srgb_exact(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    if (c <= 0.0031308f) return 12.92f * c;
    return 1.055f * detmath::pow(c, 1.0f / 2.4f) - 0.055f;
}

float signed_cbrt(float x) {
    if (x == 0.0f) return 0.0f;
    const float a = detmath::pow(std::fabs(x), 1.0f / 3.0f);
    return x < 0.0f ? -a : a;
}

void linear_rgb_to_oklab(float r, float g, float b, float& L, float& A, float& B) {
    const float l = 0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b;
    const float m = 0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b;
    const float s = 0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b;
    const float l_ = signed_cbrt(l);
    const float m_ = signed_cbrt(m);
    const float s_ = signed_cbrt(s);
    L = 0.2104542553f * l_ + 0.7936177850f * m_ - 0.0040720468f * s_;
    A = 1.9779984951f * l_ - 2.4285922050f * m_ + 0.4505937099f * s_;
    B = 0.0259040371f * l_ + 0.7827717662f * m_ - 0.8086757660f * s_;
}

void oklab_to_linear_rgb(float L, float A, float B, float& r, float& g, float& b) {
    const float l_ = L + 0.3963377774f * A + 0.2158037573f * B;
    const float m_ = L - 0.1055613458f * A - 0.0638541728f * B;
    const float s_ = L - 0.0894841775f * A - 1.2914855480f * B;
    const float l = l_ * l_ * l_;
    const float m = m_ * m_ * m_;
    const float s = s_ * s_ * s_;
    r = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    b = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
}

void gradient_bracket(const float* times, int n, bool fixed, float t, int& lo, int& hi, float& f) {
    f = 0.0f;
    if (n <= 1 || t <= times[0]) {
        lo = hi = 0;
        return;
    }
    if (t >= times[n - 1]) {
        lo = hi = n - 1;
        return;
    }
    int i = 0;
    while (i + 1 < n && times[i + 1] < t) i++;
    if (fixed) {
        lo = hi = i + 1;  // Fixed: each key's value holds over the interval ending at its time
        return;
    }
    lo = i;
    hi = i + 1;
    const float span = times[hi] - times[lo];
    f = span > 0.0f ? (t - times[lo]) / span : 0.0f;
}

}  // namespace

NativeGradient::NativeGradient() {
    colors[0] = colors[1] = {1.0f, 1.0f, 1.0f, 1.0f};
    color_times[0] = 0.0f;
    color_times[1] = 1.0f;
    alphas[0] = alphas[1] = 1.0f;
    alpha_times[0] = 0.0f;
    alpha_times[1] = 1.0f;
    color_count = 2;
    alpha_count = 2;
    mode = 0;
    color_space = -1;
}

Color NativeGradient::evaluate(float t) const {
    const float ct = std::clamp(t, 0.0f, 1.0f);
    const bool fixed = (mode == 1);
    const bool perceptual = (mode == 2);
    int lo = 0, hi = 0;
    float f = 0.0f;
    const int nc = std::clamp<int>(color_count, 1, 8);
    const int na = std::clamp<int>(alpha_count, 1, 8);
    gradient_bracket(color_times, nc, fixed, ct, lo, hi, f);
    Color c;
    if (perceptual && lo != hi && f > 0.0f && f < 1.0f) {
        const bool is_linear = (color_space == 1);
        const float r0 = is_linear ? colors[lo].r : srgb_to_linear_exact(colors[lo].r);
        const float g0 = is_linear ? colors[lo].g : srgb_to_linear_exact(colors[lo].g);
        const float b0 = is_linear ? colors[lo].b : srgb_to_linear_exact(colors[lo].b);
        const float r1 = is_linear ? colors[hi].r : srgb_to_linear_exact(colors[hi].r);
        const float g1 = is_linear ? colors[hi].g : srgb_to_linear_exact(colors[hi].g);
        const float b1 = is_linear ? colors[hi].b : srgb_to_linear_exact(colors[hi].b);
        float L0, A0, B0, L1, A1, B1;
        linear_rgb_to_oklab(r0, g0, b0, L0, A0, B0);
        linear_rgb_to_oklab(r1, g1, b1, L1, A1, B1);
        float r, g, b;
        oklab_to_linear_rgb(L0 + (L1 - L0) * f, A0 + (A1 - A0) * f, B0 + (B1 - B0) * f, r, g, b);
        if (is_linear) {
            c.r = std::clamp(r, 0.0f, 1.0f);
            c.g = std::clamp(g, 0.0f, 1.0f);
            c.b = std::clamp(b, 0.0f, 1.0f);
        } else {
            // Unity evaluates perceptual sRGB gradients through 8-bit sRGB channels.
            c.r = std::floor(linear_to_srgb_exact(r) * 255.0f + 0.5f) / 255.0f;
            c.g = std::floor(linear_to_srgb_exact(g) * 255.0f + 0.5f) / 255.0f;
            c.b = std::floor(linear_to_srgb_exact(b) * 255.0f + 0.5f) / 255.0f;
        }
    } else {
        c.r = colors[lo].r + (colors[hi].r - colors[lo].r) * f;
        c.g = colors[lo].g + (colors[hi].g - colors[lo].g) * f;
        c.b = colors[lo].b + (colors[hi].b - colors[lo].b) * f;
    }
    gradient_bracket(alpha_times, na, fixed, ct, lo, hi, f);
    c.a = alphas[lo] + (alphas[hi] - alphas[lo]) * f;
    return c;
}

void NativeGradient::set_color_keys(const GradientColorKey* keys, size_t count) {
    if (!keys || count == 0) {
        colors[0] = colors[1] = {1.0f, 1.0f, 1.0f, 1.0f};
        color_times[0] = 0.0f;
        color_times[1] = 1.0f;
        color_count = 2;
        return;
    }
    const size_t n = std::min<size_t>(count, 8);
    GradientColorKey sorted[8];
    for (size_t i = 0; i < n; i++) {
        sorted[i] = keys[i];
        sorted[i].time = quantize_gradient_time(sorted[i].time);
    }
    std::stable_sort(sorted, sorted + n,
                     [](const GradientColorKey& a, const GradientColorKey& b) { return a.time < b.time; });
    if (n == 1) {
        // Unity gradients always keep at least 2 keys.
        colors[0] = colors[1] = {sorted[0].color.r, sorted[0].color.g, sorted[0].color.b, 1.0f};
        color_times[0] = sorted[0].time;
        color_times[1] = sorted[0].time;
        color_count = 2;
        return;
    }
    color_count = uint8_t(n);
    for (size_t i = 0; i < n; i++) {
        colors[i] = {sorted[i].color.r, sorted[i].color.g, sorted[i].color.b, 1.0f};
        color_times[i] = sorted[i].time;
    }
}

void NativeGradient::set_alpha_keys(const GradientAlphaKey* keys, size_t count) {
    if (!keys || count == 0) {
        alphas[0] = alphas[1] = 1.0f;
        alpha_times[0] = 0.0f;
        alpha_times[1] = 1.0f;
        alpha_count = 2;
        return;
    }
    const size_t n = std::min<size_t>(count, 8);
    GradientAlphaKey sorted[8];
    for (size_t i = 0; i < n; i++) {
        sorted[i] = keys[i];
        sorted[i].time = quantize_gradient_time(sorted[i].time);
    }
    std::stable_sort(sorted, sorted + n,
                     [](const GradientAlphaKey& a, const GradientAlphaKey& b) { return a.time < b.time; });
    if (n == 1) {
        // Unity gradients always keep at least 2 keys.
        alphas[0] = alphas[1] = sorted[0].alpha;
        alpha_times[0] = sorted[0].time;
        alpha_times[1] = sorted[0].time;
        alpha_count = 2;
        return;
    }
    alpha_count = uint8_t(n);
    for (size_t i = 0; i < n; i++) {
        alphas[i] = sorted[i].alpha;
        alpha_times[i] = sorted[i].time;
    }
}

void NativeGradient::get_color_keys(std::vector<GradientColorKey>& out) const {
    const int nc = std::clamp<int>(color_count, 1, 8);
    out.resize(size_t(nc));
    for (int i = 0; i < nc; i++) {
        out[size_t(i)] = {{colors[i].r, colors[i].g, colors[i].b, 1.0f}, color_times[i]};
    }
}

void NativeGradient::get_alpha_keys(std::vector<GradientAlphaKey>& out) const {
    const int na = std::clamp<int>(alpha_count, 1, 8);
    out.resize(size_t(na));
    for (int i = 0; i < na; i++) {
        out[size_t(i)] = {alphas[i], alpha_times[i]};
    }
}

bool NativeGradient::equals(const NativeGradient& o) const {
    if (mode != o.mode || color_space != o.color_space || color_count != o.color_count || alpha_count != o.alpha_count)
        return false;
    const int nc = std::clamp<int>(color_count, 1, 8);
    const int na = std::clamp<int>(alpha_count, 1, 8);
    for (int i = 0; i < nc; i++) {
        if (colors[i].r != o.colors[i].r || colors[i].g != o.colors[i].g || colors[i].b != o.colors[i].b ||
            color_times[i] != o.color_times[i])
            return false;
    }
    for (int i = 0; i < na; i++) {
        if (alphas[i] != o.alphas[i] || alpha_times[i] != o.alpha_times[i]) return false;
    }
    return true;
}

intptr_t create_gradient() { return NativeHandleTable<NativeGradient>::global().create(); }

intptr_t create_gradient(const NativeGradient& copy) {
    return NativeHandleTable<NativeGradient>::global().create(copy);
}

Color evaluate_gradient(intptr_t handle, float t) {
    if (profile::on_main()) {
        if (NativeGradient* g = NativeHandleTable<NativeGradient>::global().lookup(handle)) return g->evaluate(t);
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }
    Color out{0.0f, 0.0f, 0.0f, 0.0f};
    NativeHandleTable<NativeGradient>::global().with_handle(handle, [&](const NativeGradient& g) { out = g.evaluate(t); });
    return out;
}

bool copy_gradient(intptr_t handle, NativeGradient& out) {
    return NativeHandleTable<NativeGradient>::global().with_handle(handle, [&](const NativeGradient& g) { out = g; });
}

bool update_gradient(intptr_t handle, const NativeGradient& value) {
    return NativeHandleTable<NativeGradient>::global().with_handle(handle, [&](NativeGradient& g) { g = value; });
}

bool gradients_equal(intptr_t a, intptr_t b) {
    if (a == b) return a != 0;
    NativeGradient ga, gb;
    if (!copy_gradient(a, ga) || !copy_gradient(b, gb)) return false;
    return ga.equals(gb);
}

void destroy_gradient(intptr_t handle) { NativeHandleTable<NativeGradient>::global().destroy(handle); }

size_t gradient_live_count_for_test() { return NativeHandleTable<NativeGradient>::global().live_count(); }

float NativeAnimationCurve::evaluate(float time) const {
    mutex.lock_shared();
    const float result = evaluate_unlocked(time);
    mutex.unlock_shared();
    return result;
}

float NativeAnimationCurve::evaluate_unlocked(float time) const {
    if (keys.empty()) return 0.0f;
    if (keys.size() == 1) return keys[0].value;
    const float t0 = keys.front().time;
    const float t1 = keys.back().time;
    const float span = t1 - t0;
    if (span <= 0.0f) return keys.front().value;

    auto wrap_time = [&](float t, int32_t mode) -> float {
        if (mode == 0 || mode == 2) {  // WrapMode.Default (0) behaves as WrapMode.Loop (2)
            float r = std::fmod(t - t0, span);
            if (r < 0.0f) r += span;
            return t0 + r;
        }
        if (mode == 4) {  // WrapMode.PingPong
            float r = std::fmod(t - t0, 2.0f * span);
            if (r < 0.0f) r += 2.0f * span;
            return t0 + (r <= span ? r : 2.0f * span - r);
        }
        return t < t0 ? t0 : t1;
    };

    if (time < t0) {
        if (pre_wrap_mode != 0 && pre_wrap_mode != 2 && pre_wrap_mode != 4) return keys.front().value;
        time = wrap_time(time, pre_wrap_mode);
    } else if (time >= t1) {
        if (post_wrap_mode == 0 || post_wrap_mode == 2) {
            time = wrap_time(time, post_wrap_mode);
        } else if (post_wrap_mode == 4 && time > t1) {
            time = wrap_time(time, post_wrap_mode);
        } else {
            return keys.back().value;
        }
    }

    if (time <= t0) return keys.front().value;
    if (time >= t1) return keys.back().value;

    // Select [k0, k1] with k0.time <= time < k1.time so stepped segments switch at the exact next key time.
    size_t idx = 0;
    const size_t n = keys.size();
    if (n <= 8) {
        while (idx + 1 < n && keys[idx + 1].time <= time) idx++;
    } else {
        // Branchless binary search over [0, n - 1): keys[0].time < time < keys[n - 1].time holds here,
        // so the invariant keys[lo].time <= time < keys[lo + len].time is preserved at every step.
        size_t lo = 0;
        size_t len = n - 1;
        while (len > 1) {
            const size_t half = len >> 1;
            const size_t mid = lo + half;
            lo = (keys[mid].time <= time) ? mid : lo;
            len -= half;
        }
        idx = lo;
    }
    if (idx + 1 >= n) return keys.back().value;

    const NativeKeyframe& k0 = keys[idx];
    const NativeKeyframe& k1 = keys[idx + 1];
    if (time == k0.time) return k0.value;
    const float dt = k1.time - k0.time;
    if (dt <= 0.0f) return k0.value;
    if (std::isinf(k0.out_tangent) || std::isinf(k1.in_tangent)) return k0.value;

    // WeightedMode: 0 None, 1 In, 2 Out, 3 Both.
    const bool k0_weighted = (k0.weighted_mode == 2 || k0.weighted_mode == 3);
    const bool k1_weighted = (k1.weighted_mode == 1 || k1.weighted_mode == 3);
    if (k0_weighted || k1_weighted) {
        constexpr double kDefaultWeight = 1.0 / 3.0;
        const double w0 = k0_weighted ? std::clamp(double(k0.out_weight), 0.0, 1.0) : kDefaultWeight;
        const double w1 = k1_weighted ? std::clamp(double(k1.in_weight), 0.0, 1.0) : kDefaultWeight;
        const double x = std::clamp(double(time - k0.time) / double(dt), 0.0, 1.0);
        // X(s) = 3*w0*(1-s)^2*s + 3*(1-w1)*(1-s)*s^2 + s^3 = a*s^3 + b*s^2 + c*s, monotonic on [0,1].
        const double a = 3.0 * w0 + 3.0 * w1 - 2.0;
        const double b = 3.0 * (1.0 - 2.0 * w0 - w1);
        const double c = 3.0 * w0;
        double lo = 0.0, hi = 1.0, s = x;
        for (int iter = 0; iter < 32; iter++) {
            const double f = ((a * s + b) * s + c) * s - x;
            if (std::fabs(f) < 1e-9) break;
            if (f < 0.0) lo = s;
            else hi = s;
            const double df = (3.0 * a * s + 2.0 * b) * s + c;
            double next = (df > 1e-9) ? (s - f / df) : 0.5 * (lo + hi);
            if (next <= lo || next >= hi) next = 0.5 * (lo + hi);
            if (std::fabs(next - s) < 1e-9) {
                s = next;
                break;
            }
            s = next;
        }
        const double y0 = k0.value;
        const double y1 = k1.value;
        const double p1y = y0 + w0 * double(dt) * double(k0.out_tangent);
        const double p2y = y1 - w1 * double(dt) * double(k1.in_tangent);
        const double omt = 1.0 - s;
        const double y = omt * omt * omt * y0 + 3.0 * omt * omt * s * p1y + 3.0 * omt * s * s * p2y + s * s * s * y1;
        return float(y);
    }

    const float u = (time - k0.time) / dt;
    const float u2 = u * u;
    const float u3 = u2 * u;
    const float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
    const float h10 = u3 - 2.0f * u2 + u;
    const float h01 = -2.0f * u3 + 3.0f * u2;
    const float h11 = u3 - u2;
    return h00 * k0.value + h10 * dt * k0.out_tangent + h01 * k1.value + h11 * dt * k1.in_tangent;
}

int32_t NativeAnimationCurve::add_key_locked(const NativeKeyframe& key) {
    for (const auto& k : keys)
        if (k.time == key.time) return -1;
    auto it = std::upper_bound(keys.begin(), keys.end(), key.time,
                               [](float t, const NativeKeyframe& k) { return t < k.time; });
    int32_t idx = int32_t(it - keys.begin());
    keys.insert(it, key);
    return idx;
}

int32_t NativeAnimationCurve::add_key(const NativeKeyframe& key) {
    std::lock_guard<Mutex> lock(mutex);
    return add_key_locked(key);
}

intptr_t create_animation_curve(const NativeKeyframe* keys, size_t count, int32_t pre_wrap,
                                int32_t post_wrap, int32_t rot_order) {
    auto curve = std::make_shared<NativeAnimationCurve>();
    if (keys && count > 0) {
        curve->keys.assign(keys, keys + count);
        std::stable_sort(curve->keys.begin(), curve->keys.end(),
                         [](const NativeKeyframe& a, const NativeKeyframe& b) { return a.time < b.time; });
    }
    curve->pre_wrap_mode = pre_wrap;
    curve->post_wrap_mode = post_wrap;
    curve->rotation_order = rot_order;
    AnimCurveRegistry& reg = anim_curve_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    size_t idx = 0;
    if (!reg.free_slots.empty()) {
        idx = reg.free_slots.back();
        reg.free_slots.pop_back();
        reg.slots[idx].curve = std::move(curve);
    } else {
        if (reg.slots.size() >= detail::kMaxHandleSlots) return 0;
        detail::reserve_geometric_one(reg.slots);
        idx = reg.slots.size();
        reg.slots.push_back(AnimCurveSlot{std::move(curve), 1});
    }
    reg.live_count++;
    return detail::pack_handle(idx, reg.slots[idx].gen);
}

std::shared_ptr<NativeAnimationCurve> acquire_animation_curve(intptr_t handle) {
    size_t idx = 0;
    uintptr_t slot_gen = 0;
    if (!detail::unpack_handle(handle, idx, slot_gen)) return nullptr;
    AnimCurveRegistry& reg = anim_curve_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    if (idx >= reg.slots.size() || reg.slots[idx].gen != slot_gen) return nullptr;
    return reg.slots[idx].curve;
}

float evaluate_animation_curve(intptr_t handle, float time) {
    size_t idx = 0;
    uintptr_t slot_gen = 0;
    if (!detail::unpack_handle(handle, idx, slot_gen)) return 0.0f;
    if (profile::on_main()) {
        AnimCurveRegistry& reg = anim_curve_registry();
        const uint32_t gen = reg.destroy_gen.load(std::memory_order_relaxed);
        AnimCurveCacheEntry& e = reg.main_cache[idx & kAnimCurveCacheMask];
        if (e.handle == handle && e.gen == gen) {
            NativeAnimationCurve* c = e.curve;
            // Memory stays alive until main-thread drain_anim_curve_graveyard(); c->evaluate() takes
            // mutex.lock_shared() (acquire), so relaxed checks avoid 3 ARMv7 barriers on the hot path.
            if (!c->alive.load(std::memory_order_relaxed)) return 0.0f;
            return c->evaluate(time);
        }
        std::shared_ptr<NativeAnimationCurve> held = acquire_animation_curve(handle);
        if (!held) return 0.0f;
        const uint32_t post_gen = reg.destroy_gen.load(std::memory_order_relaxed);
        if (post_gen == gen && held->alive.load(std::memory_order_relaxed)) {
            e.handle = handle;
            e.curve = held.get();
            e.gen = post_gen;
        }
        return held->evaluate(time);
    }
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(handle);
    return c ? c->evaluate(time) : 0.0f;
}

NativeAnimationCurve* animation_curve_from_ptr(intptr_t handle) {
    size_t idx = 0;
    uintptr_t slot_gen = 0;
    if (!detail::unpack_handle(handle, idx, slot_gen)) return nullptr;
    if (__builtin_expect(!profile::on_main() && profile::main_thread_set(), 0)) {
        static std::atomic<bool> warned_off_main{false};
        if (!warned_off_main.exchange(true, std::memory_order_relaxed))
            RWARN("object", "animation_curve_from_ptr() called off the main thread; use acquire_animation_curve()");
        return nullptr;
    }
    AnimCurveRegistry& reg = anim_curve_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    if (idx >= reg.slots.size() || reg.slots[idx].gen != slot_gen) return nullptr;
    return reg.slots[idx].curve.get();
}

void destroy_animation_curve(intptr_t handle) {
    size_t idx = 0;
    uintptr_t slot_gen = 0;
    if (!detail::unpack_handle(handle, idx, slot_gen)) return;
    AnimCurveRegistry& reg = anim_curve_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    if (idx >= reg.slots.size() || reg.slots[idx].gen != slot_gen || !reg.slots[idx].curve) return;
    const uintptr_t next_gen = detail::next_handle_gen(reg.slots[idx].gen);
    detail::reserve_geometric_one(reg.graveyard);
    if (next_gen != 0) detail::reserve_geometric_one(reg.free_slots);
    reg.graveyard.push_back(std::move(reg.slots[idx].curve));
    // 0 marks a permanently retired slot (unpack_handle rejects gen == 0; never recycled).
    reg.slots[idx].gen = next_gen;
    if (next_gen != 0) reg.free_slots.push_back(idx);
    reg.live_count--;
    reg.graveyard.back()->alive.store(false, std::memory_order_release);
    bump_epoch32_locked(reg.destroy_gen);
    reg.graveyard_count.store(reg.graveyard.size(), std::memory_order_release);
}

size_t animation_curve_live_count_for_test() {
    AnimCurveRegistry& reg = anim_curve_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    return reg.live_count;
}

size_t animation_curve_graveyard_size_for_test() {
    return anim_curve_registry().graveyard_count.load(std::memory_order_acquire);
}

intptr_t exhaust_animation_curve_slot_gen_for_test(intptr_t handle) {
    size_t idx = 0;
    uintptr_t slot_gen = 0;
    if (!detail::unpack_handle(handle, idx, slot_gen)) return 0;
    AnimCurveRegistry& reg = anim_curve_registry();
    std::lock_guard<platform::Mutex> lock(reg.mutex);
    if (idx >= reg.slots.size() || reg.slots[idx].gen != slot_gen || !reg.slots[idx].curve) return 0;
    reg.slots[idx].gen = detail::kHandleGenMask;
    bump_epoch32_locked(reg.destroy_gen);
    return detail::pack_handle(idx, detail::kHandleGenMask);
}

}  // namespace radical

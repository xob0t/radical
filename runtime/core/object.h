// The native object model: what a managed UnityEngine.Object's m_CachedPtr points at.
//
// Managed code reads exactly one thing from this memory itself: the instance id, at the
// offset our GetOffsetOfInstanceIDInCPlusPlusObject icall reports (instance_id_offset()).
// Everything else goes through icalls, so the layout is otherwise ours.
//
// A header that only names objects (pointers, class ids, find_object) includes core/object_fwd.h instead.
// Subsystem objects live beside their subsystem: Camera in render/camera.h, PlayableDirector in player/director.h,
// AnimationClip/RuntimeAnimatorController/Animator in animation/objects.h, ClassCache in core/class_cache.h, and the
// managed AnimationCurve's and RectOffset's native sides in core/animation_curve.h and core/rect_offset.h.
#pragma once

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "core/heap_bytes.h"
#include "core/math.h"
#include "core/object_fwd.h"

struct Il2CppClass;
struct Il2CppObject;

namespace radical {

// Called by ~Object first, while the object is still whole as an Object (scripting/managed.cpp sets it, to release
// the object's managed wrapper).
using ObjectDestroyHook = void (*)(Object*);
void set_object_destroy_hook(ObjectDestroyHook hook);
// Called by retire_object() right after o->on_retire() and graveyard enqueue (used by assets/asset_bundle.cpp
// to reclaim retired Unload(false) bundles once no live objects reference them).
using ObjectRetireHook = void (*)(Object*);
void set_object_retire_hook(ObjectRetireHook hook);

// Monotonic epochs for AnimatorBindCache and PPtr/target invalidation (defined in object.cpp).
uint64_t object_retire_epoch() noexcept;
uint64_t instance_id_change_epoch() noexcept;
uint64_t compact_name_rename_epoch() noexcept;
uint64_t compact_name_any_write_epoch() noexcept;
void note_compact_name_write(bool was_nonempty) noexcept;
// Monotonic epoch bumped whenever any Mesh is created/modified/destroyed or any MeshFilter
// attaches, detaches, or changes its mesh pointer. Lets MeshRenderer::CullCache validate static
// mesh AABBs without chasing MeshFilter or Mesh pointers on every camera cull.
uint64_t mesh_cull_epoch() noexcept;
void bump_mesh_cull_epoch() noexcept;
// Monotonic epoch bumped by flush_graveyard() only when an object class referenced by renderer
// CullCaches (Transform, RectTransform, GameObject, Mesh, MeshFilter, Sprite) is freed, so
// unrelated per-frame frees (e.g. temporary RenderTextures, Materials) keep CullCaches warm.
uint64_t cull_graveyard_epoch() noexcept;

// Compact interned nullable string for Object::name: 1 pointer (8 B x64 / 4 B ARMv7), zero
// heap allocations when empty (attached Components share their GameObject's name), and ref-counted
// deduplication across objects so repeated scene/prefab names share one allocation.
class CompactName {
public:
    struct Entry {
        std::atomic<uint32_t> refs;
        uint32_t len;
        char data[1];
    };

    CompactName() = default;
    ~CompactName() { intern_release(entry_); }
    CompactName(const CompactName& o) : entry_(intern_retain(o.entry_)) {}
    CompactName& operator=(const CompactName& o) {
        if (this != &o) {
            const bool had = entry_ != nullptr;
            Entry* next = intern_retain(o.entry_);
            intern_release(entry_);
            entry_ = next;
            if (had || entry_ != nullptr) note_compact_name_write(had);
        }
        return *this;
    }
    CompactName(CompactName&& o) noexcept : entry_(o.entry_) { o.entry_ = nullptr; }
    CompactName& operator=(CompactName&& o) noexcept {
        if (this != &o) {
            const bool had = entry_ != nullptr;
            intern_release(entry_);
            entry_ = o.entry_;
            o.entry_ = nullptr;
            if (had || entry_ != nullptr) note_compact_name_write(had);
        }
        return *this;
    }
    explicit CompactName(std::string_view sv) : entry_(intern_acquire(sv.data(), sv.size())) {}
    explicit CompactName(const std::string& s) : entry_(intern_acquire(s.data(), s.size())) {}
    explicit CompactName(const char* s) : entry_(intern_acquire(s, s ? std::strlen(s) : 0)) {}

    CompactName& operator=(std::string_view sv) {
        assign(sv.data(), sv.size());
        return *this;
    }
    CompactName& operator=(const std::string& s) {
        assign(s.data(), s.size());
        return *this;
    }
    CompactName& operator=(const char* s) {
        assign(s, s ? std::strlen(s) : 0);
        return *this;
    }

    bool empty() const { return entry_ == nullptr; }
    size_t size() const { return entry_ ? size_t(entry_->len) : 0; }
    const char* c_str() const { return entry_ ? entry_->data : ""; }
    const char* data() const { return c_str(); }
    std::string_view view() const { return entry_ ? std::string_view(entry_->data, entry_->len) : std::string_view{}; }
    std::string str() const { return std::string(data(), size()); }
    operator std::string() const { return str(); }

    size_t find(std::string_view s, size_t pos = 0) const { return view().find(s, pos); }
    size_t find(char c, size_t pos = 0) const { return view().find(c, pos); }
    size_t rfind(std::string_view s, size_t pos = std::string_view::npos) const { return view().rfind(s, pos); }
    size_t rfind(char c, size_t pos = std::string_view::npos) const { return view().rfind(c, pos); }
    std::string substr(size_t pos = 0, size_t count = std::string_view::npos) const {
        return std::string(view().substr(pos, count));
    }
    int compare(std::string_view s) const { return view().compare(s); }

    void clear() {
        if (entry_) {
            intern_release(entry_);
            entry_ = nullptr;
            note_compact_name_write(true);
        }
    }
    const void* pool_key() const { return entry_; }
    size_t heap_bytes() const { return entry_ ? (offsetof(Entry, data) + size_t(entry_->len) + 1) : 0; }

    bool operator==(const CompactName& o) const { return entry_ == o.entry_; }
    bool operator!=(const CompactName& o) const { return entry_ != o.entry_; }
    bool operator==(const std::string& o) const { return view() == o; }
    bool operator!=(const std::string& o) const { return view() != o; }
    bool operator==(std::string_view o) const { return view() == o; }
    bool operator!=(std::string_view o) const { return view() != o; }
    bool operator==(const char* o) const { return o ? view() == o : empty(); }
    bool operator!=(const char* o) const { return !(*this == o); }
    bool operator<(const CompactName& o) const { return view() < o.view(); }

private:
    static Entry* intern_acquire(const char* s, size_t n);
    static Entry* intern_retain(Entry* e);
    static void intern_release(Entry* e);
    void assign(const char* s, size_t n) {
        Entry* next = intern_acquire(s, n);
        if (next == entry_) {
            intern_release(next);
            return;
        }
        const bool had = entry_ != nullptr;
        intern_release(entry_);
        entry_ = next;
        note_compact_name_write(had);
    }
    Entry* entry_ = nullptr;
};
static_assert(sizeof(CompactName) == sizeof(void*), "CompactName must be a single pointer");

inline std::string operator+(const CompactName& a, const char* b) { return a.str() + b; }
inline std::string operator+(const char* a, const CompactName& b) { return std::string(a) + b.str(); }
inline std::string operator+(const CompactName& a, const std::string& b) { return a.str() + b; }
inline std::string operator+(const std::string& a, const CompactName& b) { return a + b.str(); }
inline bool operator==(const std::string& a, const CompactName& b) { return std::string_view(a) == b.view(); }
inline bool operator!=(const std::string& a, const CompactName& b) { return std::string_view(a) != b.view(); }
inline bool operator==(const char* a, const CompactName& b) { return b == a; }
inline bool operator!=(const char* a, const CompactName& b) { return b != a; }

void bump_managed_class_epoch() noexcept;
uint64_t managed_class_epoch() noexcept;

// Atomic Il2CppClass* slot that bumps managed_class_epoch() whenever its stored class pointer changes,
// so FindObjectsByType caches can skip scanning untyped objects when no managed_class has changed.
struct ManagedClassSlot {
    std::atomic<Il2CppClass*> value{nullptr};

    constexpr ManagedClassSlot() noexcept = default;
    constexpr explicit ManagedClassSlot(Il2CppClass* p) noexcept : value(p) {}
    ManagedClassSlot(const ManagedClassSlot&) = delete;
    ManagedClassSlot& operator=(const ManagedClassSlot&) = delete;

    Il2CppClass* load(std::memory_order order = std::memory_order_seq_cst) const noexcept {
        return value.load(order);
    }
    void store(Il2CppClass* desired, std::memory_order order = std::memory_order_seq_cst) noexcept {
        const std::memory_order ex_order =
            (order == std::memory_order_relaxed) ? std::memory_order_release : order;
        Il2CppClass* prev = value.exchange(desired, ex_order);
        if (prev != desired) bump_managed_class_epoch();
    }
    Il2CppClass* exchange(Il2CppClass* desired, std::memory_order order = std::memory_order_seq_cst) noexcept {
        Il2CppClass* prev = value.exchange(desired, order);
        if (prev != desired) bump_managed_class_epoch();
        return prev;
    }
    bool compare_exchange_strong(Il2CppClass*& expected, Il2CppClass* desired,
                                 std::memory_order order = std::memory_order_seq_cst) noexcept {
        const bool ok = value.compare_exchange_strong(expected, desired, order);
        if (ok && expected != desired) bump_managed_class_epoch();
        return ok;
    }
    bool compare_exchange_strong(Il2CppClass*& expected, Il2CppClass* desired, std::memory_order success,
                                 std::memory_order failure) noexcept {
        const bool ok = value.compare_exchange_strong(expected, desired, success, failure);
        if (ok && expected != desired) bump_managed_class_epoch();
        return ok;
    }
    Il2CppClass* operator=(Il2CppClass* desired) noexcept {
        store(desired, std::memory_order_release);
        return desired;
    }
    operator Il2CppClass*() const noexcept { return value.load(std::memory_order_acquire); }
    explicit operator bool() const noexcept { return value.load(std::memory_order_acquire) != nullptr; }
};

class Object {
public:
    // Publishes a direct Object immediately (used when instantiating Object itself). Derived classes
    // construct their base with DeferRegister{} and call register_object() at the end of their most-derived
    // constructor so half-constructed objects are never visible in the registry, and call begin_destroy() at
    // the start of their most-derived destructor so active snapshots finish before derived members tear down.
    explicit Object(ClassID class_id);
    virtual ~Object();
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    // Must stay the first data member: managed code reads it at a fixed offset.
    int32_t instance_id = 0;
    ClassID class_id;
    CompactName name;
    // The managed class of the wrapper (UnityEngine.Camera, a script class, ...).
    // Atomic: written under managed.cpp's bind lock and read lock-free.
    ManagedClassSlot managed_class{nullptr};
    // The GC handle icalls return the wrapper as (managed::return_object), or null until one is asked for. It is
    // strong; it also keeps the wrapper alive if the table is full. Changed only under managed.cpp's lock.
    std::atomic<void*> wrapper_handle{nullptr};
    // The managed wrapper's place in the table that keeps wrappers alive (scripting/managed.cpp, "Wrappers"), from 1;
    // 0 until one is bound. Changed only under managed.cpp's lock; read without it.
    std::atomic<uint32_t> wrapper_slot{0};
    // Creation number (monotonic) and internal table indices (core/object.cpp).
    uint32_t creation = 0;
    uint32_t slot = 0;
    uint32_t class_index = 0;
    uint16_t hide_flags = 0;
    // Set before OnDisable/OnDestroy callbacks in destroy_immediate to prevent re-entrant destruction.
    // Separate bytes (not bitfields) so off-main-thread begin_destroy() cannot race with main-thread flag writes.
    bool destroying = false;
    // Set when logically destroyed and moved to the graveyard (waiting for a safe point to free native memory).
    // Managed wrappers immediately see `== null`, registry lookups fail, and holders must treat it as absent.
    // O(1) read; safe on any raw Object* held across a managed callback within the same frame.
    bool destroyed = false;
    // Main-thread lifecycle/origin flags packed into one byte.
    // True for assets loaded from non-scene serialized files (prefabs, ScriptableObjects, textures, ...).
    // False for scene objects, runtime-created objects, and Instantiate clones.
    bool persistent_asset : 1;
    // True for objects loaded from a scene file (levelN).
    bool from_scene_file : 1;
    // Set once assets::finish() has registered this object's persistent id and metadata.
    bool asset_finished : 1;
    // Loaded ahead of its first use by the scene load's first-use list (player/first_use.h) and not used yet: kept
    // loaded through UnloadUnusedAssets until then.
    bool preload_pinned : 1;
    // True while this object has an entry in assets' global origin table (assets::handle_of).
    bool has_asset_origin : 1;
    // True once an Animator has bound a skippable write-domain slot to this object (sticky for the
    // object's lifetime; checked by property mutators so writes to un-animated objects skip epoch bumps).
    bool anim_bound : 1;
    // True when more than one Animator (or a Timeline) has bound a skippable slot to this object,
    // so even an Animator's own write bumps the domain epoch to prevent cross-Animator stale skips.
    bool anim_shared : 1;
    // True while this Transform is watched by a CanvasDrawCache::transforms array; checked by
    // mark_transform_changed*() so unrelated world Transform writes skip UI transform notifications.
    // Cleared lazily when notified while no live ancestor CanvasDrawCache watches this Transform
    // (detached, inactive, pruned, hidden under a disabled/overrideSorting nested Canvas, or cache cleared).
    bool ui_transform_watched : 1;

    bool is_destroyed() const { return destroyed; }
    bool is_component() const;
    // Unity's Object.name semantics: attached Components share their GameObject's name instead of duplicating it.
    const CompactName& effective_name() const;
    void set_effective_name(std::string_view n);
    // Called once by retire_object() after begin_destroy() to unlink scene/component/engine references while
    // keeping the C++ object alive in the graveyard until flush_graveyard().
    virtual void on_retire() {}

protected:
    struct DeferRegister {};
    Object(ClassID class_id, DeferRegister);
    void register_object();
    void begin_destroy();
    // Main-thread-only lifecycle/cache-ref flags packed into one byte so sizeof(Object) stays 64 bytes.
    bool retired_ : 1;
    bool deferred_register_ : 1;
    // True once cached as a raw Object* by Animator, Skinning, MeshRenderer, or Canvas caches;
    // retiring, re-IDing, or flushing such an object advances cull_retire_epoch() so unrelated flushes never wipe caches.
    bool cull_bound_ : 1;

public:
    void mark_cull_bound() noexcept { cull_bound_ = true; }
    bool is_cull_bound() const noexcept { return cull_bound_; }

private:
    friend void retire_object(Object* o);
    friend void note_object_reclassified(Object* o) noexcept;
    std::atomic<bool> registered_{false};
};
// On x64 Object is currently exactly 64 bytes (0 bytes of headroom with class_index); adding a
// field requires packing or moving cold data out of Object.
static_assert(sizeof(Object) <= 64, "Object must stay compact");

class Component : public Object {
public:
    explicit Component(ClassID id) : Object(id, DeferRegister{}) { register_object(); }
    ~Component() override;
    void on_retire() override;
    GameObject* game_object = nullptr;

protected:
    Component(ClassID id, DeferRegister) : Object(id, DeferRegister{}) {}
    void unlink_component();
};

// Property write domains tracked by Animator unchanged-write skipping. Each domain's monotonic epoch
// increments whenever an anim_bound object's property in that domain changes externally (or when an
// anim_shared object changes from an Animator write).
enum class AnimWriteDomain : uint8_t {
    Active = 0,            // GameObject::active_self
    Transform = 1,         // Transform local_position / local_rotation / local_scale (excluding RectTransform Position)
    BehaviourEnabled = 2,  // Behaviour::enabled
    RendererEnabled = 3,   // render::Renderer::enabled
    FloatField = 4,        // Kind::FloatField built-in float members (SpriteRenderer color/size, CanvasGroup alpha, ...)
    Sprite = 5,            // SpriteRenderer::sprite
    Collider2D = 6,        // Collider2D properties (physics2d/animated.cpp)
    RenderProp = 7,        // Renderer/SpriteRenderer/CanvasGroup/TrailRenderer registered bool/int props
    Material = 8,          // Renderer MaterialPropertyBlock / Material::props animated properties
    Count = 9,
};
inline constexpr uint8_t kAnimWriteDomainCount = uint8_t(AnimWriteDomain::Count);
inline constexpr uint8_t kAnimWriteDomainNone = 0xffu;

uint64_t anim_write_epoch(AnimWriteDomain d) noexcept;
void bump_anim_write_epoch(AnimWriteDomain d) noexcept;
// Monotonic counter bumped only when an anim_bound object or a Sprite asset is retired/destroyed
// (unrelated GameObject/bullet/VFX destroys do not invalidate Animator unchanged-write caches).
uint64_t anim_retire_epoch() noexcept;
uint64_t cull_retire_epoch() noexcept;
// Monotonic counter bumped only when an AnimationClip, AnimatorController, AnimatorOverrideController, or Avatar
// is retired/destroyed or changes instance_id (unrelated scene destroys never invalidate controller/clip/avatar caches).
uint64_t anim_asset_retire_epoch() noexcept;
// Monotonic counter bumped only when a Sprite asset is retired/destroyed or changes instance_id.
uint64_t sprite_retire_epoch() noexcept;
// Monotonic counter bumped only when a Texture2D or Cubemap is retired/destroyed or changes instance_id
// (temporary RenderTexture destroys never invalidate Texture2D/Cubemap caches).
uint64_t texture_asset_retire_epoch() noexcept;
// Monotonic counter bumped only when a Physics3D-relevant object (Transform, GameObject, Rigidbody, Collider,
// CharacterController, CharacterJoint, ConstantForce, PhysicsMaterial, Mesh, or MonoBehaviour) is retired/destroyed
// or changes instance_id (unrelated RenderTexture/Material/Audio destroys never invalidate physics3d caches).
uint64_t physics3d_retire_epoch() noexcept;
inline void note_anim_target_write(const Object* o, AnimWriteDomain d, bool from_animator = false) noexcept {
    if (!o) return;
    if (from_animator ? o->anim_shared : o->anim_bound) bump_anim_write_epoch(d);
}

// Incremented whenever a Transform or RectTransform changes pose, scale, rect layout, or parent.
uint64_t transform_change_generation() noexcept;
uint64_t bump_transform_change_generation() noexcept;
// Incremented only when a Transform previously marked quiet (stationary across render culls) or one
// of its ancestors moves, reparents, or retires (skips 0 so zero-initialized caches never match).
uint32_t quiet_transform_generation() noexcept;
void bump_quiet_transform_generation() noexcept;
// Incremented only when a bone/root Transform watched by a SkinnedMeshRenderer (or any ancestor)
// moves, reparents, or retires.
uint64_t bone_transform_generation() noexcept;
void bump_bone_transform_generation() noexcept;
// Incremented when a Transform watched by a live Physics2D Joint2D (or any ancestor) changes externally,
// reparents, or retires (suppressed own write_pose writes skip bumping this).
uint64_t joint2d_transform_generation() noexcept;
void bump_joint2d_transform_generation() noexcept;
// First of a contiguous range for a callback-free run of Animator TRS writes.
uint64_t reserve_transform_versions(size_t count) noexcept;
// Incremented whenever a Transform bearing (or ancestor of) a Physics2D component changes, or when a Physics2D
// component attaches to or detaches from a Transform. Allows Physics2D pose/joint sync to skip walks when only
// non-physics Transforms (UI, sprites, cameras) moved.
uint64_t physics_transform_change_generation() noexcept;
uint64_t bump_physics_transform_change_generation() noexcept;
// Main-thread dirty list of Transforms with physics_subtree_count > 0 modified since the last Physics2D pose sync.
// Retired/destroyed Transforms unlink themselves in O(1), so entries are always live until drained.
bool has_physics_dirty_transforms() noexcept;
// Swaps all pending dirty Transforms into `out` (caller's vector should be empty) and returns true if any off-main
// write or allocation failure overflowed (caller must fall back to a full scan). Leaves each returned Transform's
// physics_dirty() flag set so the caller can deduplicate overlapping ancestor/descendant subtrees in O(depth),
// then release the flags via clear_physics_dirty_flags(out).
bool take_physics_dirty_transforms(std::vector<Transform*>& out) noexcept;
void clear_physics_dirty_flags(std::vector<Transform*>& list) noexcept;
// Clears all pending dirty flags and empties the dirty list (used by full-scan pose sync and world reset).
void clear_physics_dirty_transforms() noexcept;
#ifdef RADICAL_PHYSICS3D
// Main-thread dirty list of physics3d-watched Transforms modified since the last Physics3D sync.
bool take_physics3d_dirty_transforms(std::vector<Transform*>& out) noexcept;
void clear_physics3d_dirty_flags(std::vector<Transform*>& list) noexcept;
void clear_physics3d_dirty_transforms() noexcept;
// Suppresses marking Transforms physics3d-dirty while Physics3D applies presentation/restore
// interpolation poses whose simulation pose PhysX already owns.
struct Physics3DDirtySuppressGuard {
    Physics3DDirtySuppressGuard() noexcept;
    ~Physics3DDirtySuppressGuard() noexcept;
    Physics3DDirtySuppressGuard(const Physics3DDirtySuppressGuard&) = delete;
    Physics3DDirtySuppressGuard& operator=(const Physics3DDirtySuppressGuard&) = delete;
};
// Incremented when a Transform that is physics3d-watched (or owns a Physics3D component) changes parent.
uint64_t physics3d_reparent_generation() noexcept;
uint64_t bump_physics3d_reparent_generation() noexcept;
// Scoped reparent notification: tells Physics3D which Transform subtree changed parent (and its
// previous parent, if any) so untouched static collider classes can stay clean; falls back to
// bump_physics3d_reparent_generation() when unset.
using Physics3DReparentHook = void (*)(Transform* t, Transform* old_parent);
void set_physics3d_reparent_hook(Physics3DReparentHook hook);
void notify_physics3d_reparent(Transform* t, Transform* old_parent = nullptr) noexcept;
#endif
// Incremented whenever any Transform's parent pointer changes (set_parent, unlink, scene/clone/upgrade wiring).
uint64_t transform_reparent_generation() noexcept;
uint64_t bump_transform_reparent_generation() noexcept;
// Incremented only when a Transform carrying (or ancestor of) a Physics2D component changes parent,
// so non-physics VFX/UI reparents and child destroys do not trigger Physics2D full-scene pose_sync() walks.
uint64_t physics2d_reparent_generation() noexcept;
uint64_t bump_physics2d_reparent_generation() noexcept;
// Incremented when an existing Physics2D component is moved from one GameObject to another via add_component().
uint64_t physics_component_move_generation() noexcept;
uint64_t bump_physics_component_move_generation() noexcept;
// Incremented whenever an input that drives root Canvas RectTransforms changes:
// Canvas/Camera driving properties, screen dimensions, or any Transform marked canvas_drive_watched.
uint64_t canvas_drive_generation() noexcept;
uint64_t bump_canvas_drive_generation() noexcept;
// Scoped transform invalidation for uGUI CanvasDrawCache::transforms: notifies the owning Canvas(es)
// when a watched UI Transform changes, or bumps a global UI transform generation as a conservative
// fallback when the owning Canvas cannot be determined. Unrelated world Transform writes bypass this.
using UiTransformHook = bool (*)(Transform* t);
void set_ui_transform_hook(UiTransformHook hook);
uint64_t ui_transform_change_generation() noexcept;
void notify_ui_transform_changed(Transform* t) noexcept;

inline bool is_physics2d_component(ClassID id) noexcept {
    switch (id) {
        case ClassID::Rigidbody2D:
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D:
        case ClassID::SpringJoint2D:
        case ClassID::HingeJoint2D:
        case ClassID::RelativeJoint2D:
        case ClassID::TargetJoint2D:
            return true;
        default:
            return false;
    }
}

class Transform : public Component {
public:
    Transform() : Component(ClassID::Transform, DeferRegister{}) { register_object(); }
    ~Transform() override;
    void on_retire() override;
    Vector3 local_position{0, 0, 0};
    Quaternion local_rotation{0, 0, 0, 1};
    Vector3 local_scale{1, 1, 1};
    Transform* parent = nullptr;
    // Direct slot index in the scene pass's shared TransformWorldCache (scene_collect.cpp; ~0u when unassigned).
    mutable uint32_t render_world_slot = ~uint32_t(0);
    mutable uint32_t render_world_epoch = 0;
    // Number of Physics2D components (Rigidbody2D, Collider2D, Joint2D) on this Transform or its descendants.
    uint32_t physics_subtree_count = 0;
    std::vector<Transform*> children;
    // Monotonic version bumped whenever this Transform (or RectTransform) changes locally or reparents.
    uint64_t transform_version = bump_transform_change_generation();
    mutable uint64_t cached_world_version = 0;
    mutable uint64_t cached_world_epoch = 0;

#ifdef RADICAL_PHYSICS3D
    // Physics3D samples this generation and dirty list on demand. Keep them independent of
    // Physics2D's dirty list, which the 2D simulation drains separately.
    static inline std::atomic<uint64_t> physics3d_change_generation{1};
    void watch_physics3d() noexcept {
        // Invariant: if a Transform is watched, every ancestor up to the root is watched too
        // (maintained on set_parent / attach_parent_direct), so we can stop at the first watched node.
        for (auto* t = this; t && !t->physics3d_watched; t = t->parent) t->physics3d_watched = true;
    }
    void mark_physics3d_dirty() noexcept;
    void clear_physics3d_dirty() noexcept;
    bool physics3d_dirty() const noexcept { return physics3d_dirty_slot != ~uint32_t(0); }
#endif

    void mark_transform_changed() noexcept { mark_transform_changed_impl(anim_bound); }
    void mark_transform_changed_from_animator() noexcept { mark_transform_changed_impl(anim_shared); }
    void mark_transform_changed_impl(bool notify_animator, uint64_t version = bump_transform_change_generation(),
                                     bool notify_physics2d = true) noexcept {
        transform_version = version;
        mark_world_pose_dirty();
        has_changed_flags_ |= kHasChanged;
        if (__builtin_expect((has_changed_flags_ & kTransformChangeSlowMask) != 0, 0)) {
            if (has_changed_flags_ & kSubtreeHasCleanChanged) mark_has_changed_slow();
            if (has_changed_flags_ & kSubtreeHasQuiet) clear_quiet_subtree_slow();
            if (has_changed_flags_ & kBoneWatched) bump_bone_transform_generation();
            if (notify_physics2d && (has_changed_flags_ & kJoint2DWatched)) bump_joint2d_transform_generation();
        }
#ifdef RADICAL_PHYSICS3D
        if (physics3d_watched && physics3d_dirty_slot == ~uint32_t(0)) mark_physics3d_dirty();
#endif
        if (notify_animator) bump_anim_write_epoch(AnimWriteDomain::Transform);
        if (notify_physics2d && physics_subtree_count != 0) mark_physics_dirty();
        if (__builtin_expect(ui_transform_watched, 0)) notify_ui_transform_changed(this);
        if (__builtin_expect(canvas_drive_watched, 0)) bump_canvas_drive_generation();
    }
    bool has_changed() const noexcept { return (has_changed_flags_ & kHasChanged) != 0; }
    void propagate_clean_hint_up() noexcept {
        if ((has_changed_flags_ & kSubtreeHasCleanChanged) == 0) return;
        for (Transform* cur = parent; cur && (cur->has_changed_flags_ & kSubtreeHasCleanChanged) == 0;
             cur = cur->parent) {
            cur->has_changed_flags_ |= kSubtreeHasCleanChanged;
        }
    }
    void set_has_changed(bool v) noexcept {
        if (v) {
            has_changed_flags_ |= kHasChanged;
        } else {
            has_changed_flags_ &= uint8_t(~kHasChanged);
            has_changed_flags_ |= kSubtreeHasCleanChanged;
            propagate_clean_hint_up();
        }
    }
    bool world_pose_dirty() const noexcept { return (world_cache_flags_ & kWorldPoseValid) == 0; }
    bool world_basis_dirty() const noexcept { return (world_cache_flags_ & kWorldBasisValid) == 0; }
    bool subtree_has_cached_world_pose() const noexcept { return (world_cache_flags_ & kSubtreeHasCache) != 0; }
    void mark_world_pose_dirty() noexcept {
        if (world_cache_flags_ & kSubtreeHasCache) mark_world_pose_dirty_slow();
    }
    void ensure_world_pose() const noexcept {
        if (!(world_cache_flags_ & kWorldPoseValid)) ensure_world_pose_slow();
    }
    void ensure_world_basis() const noexcept {
        if (!(world_cache_flags_ & kWorldBasisValid)) ensure_world_basis_slow();
    }
    void mark_physics_dirty() noexcept;
    void clear_physics_dirty() noexcept;
    bool physics_dirty() const noexcept { return physics_dirty_slot != ~uint32_t(0); }
    void adjust_physics_subtree_count(int32_t delta) noexcept;
    void attach_parent_direct(Transform* new_parent) noexcept;

    inline Vector3 position() const {  // world position (translation and parent scale/rotation)
        if (!parent) return (class_id == ClassID::Transform) ? local_position : effective_local_position();
        ensure_world_pose();
        return cached_world_pos_;
    }
    void set_position(const Vector3& world_pos);
    virtual Vector3 effective_local_position() const { return local_position; }
    virtual void set_local_position(const Vector3& lp) {
        if (local_position.x == lp.x && local_position.y == lp.y && local_position.z == lp.z) return;
        local_position = lp;
        mark_transform_changed();
    }
    inline Quaternion rotation() const {
        if (!parent) return local_rotation;
        ensure_world_pose();
        return cached_world_rot_;
    }
    inline void world_pose(Vector3& out_pos, Quaternion& out_rot) const {
        if (!parent) {
            out_pos = (class_id == ClassID::Transform) ? local_position : effective_local_position();
            out_rot = local_rotation;
            return;
        }
        ensure_world_pose();
        out_pos = cached_world_pos_;
        out_rot = cached_world_rot_;
    }
    Quaternion local_rotation_from_world(const Quaternion& world_rot) const;
    void set_rotation(const Quaternion& world_rot);
    void set_local_rotation(const Quaternion& local_rot);
    // Updates local_position (when set_pos) and/or local_rotation (when set_rot, normalized identically to
    // set_local_rotation) in a single Transform mutation. When suppress_physics2d_dirty is true on the main
    // thread, skips mark_physics_dirty() / physics_transform_change_generation() while preserving all other
    // Transform notifications (version, world cache, hasChanged, quiet/bone, animator, UI, canvas, Physics3D).
    // Returns true if local_position or local_rotation actually changed.
    bool set_local_pose(bool set_pos, const Vector3& lp, bool set_rot, const Quaternion& raw_lr,
                        bool suppress_physics2d_dirty = false);
    Vector3 lossy_scale() const;
    Vector3 transform_point(const Vector3& local_p) const;
    Vector3 inverse_transform_point(const Vector3& world_p) const;
    Vector3 transform_vector(const Vector3& local_v) const;  // linear (rotation + scale) into world space
    Vector3 inverse_transform_vector(const Vector3& world_v) const;
    Vector3 transform_direction(const Vector3& local_d) const;
    Vector3 inverse_transform_direction(const Vector3& world_d) const;
    // Fused single-walk world transform queries (bit-for-bit identical to separate calls).
    void world_pose_and_basis(Vector3& out_pos, Quaternion& out_rot,
                              Vector3& out_wx, Vector3& out_wy, Vector3& out_wz) const;
    void world_point_rot_lossy_scale(const Vector3& local_p,
                                     Vector3& out_wpoint, Quaternion& out_wrot, Vector3& out_lossy) const;
    void set_parent(Transform* new_parent, bool world_position_stays = true);
    bool is_child_of(const Transform* ancestor) const;

    // Monotonic per-subtree structural version bumped when children, components, sibling order,
    // or descendant names/destroying flags change under this Transform.
    uint32_t subtree_structure_version = 1;
    // Direct slot index in the main-thread Physics2D dirty-transform list (~0u when clean).
    uint32_t physics_dirty_slot = ~uint32_t(0);
#ifdef RADICAL_PHYSICS3D
    // Direct slot index in the main-thread Physics3D dirty-transform list (~0u when clean).
    uint32_t physics3d_dirty_slot = ~uint32_t(0);
    // Per-flush visit dedup (top 29 bits = flush stamp, bottom 3 bits = visit flags).
    uint32_t physics3d_visit = 0;
#endif
    // True while this Transform is a driven root Canvas RectTransform, one of its ancestors, or a
    // ScreenSpace-Camera Canvas's worldCamera Transform (or one of its ancestors). Fits in tail padding.
    bool canvas_drive_watched = false;
#ifdef RADICAL_PHYSICS3D
    bool physics3d_watched = false;
#endif
    // Flags for the hierarchical lazy world-space transform cache below (fits in tail padding).
    // Invariant: if any world validity bit is set on a Transform, kSubtreeHasCache is
    // set on this Transform and every ancestor up to the root, so invalidation early-stops at any
    // child with kSubtreeHasCache == 0 in O(1) amortized time.
    static constexpr uint8_t kWorldPoseValid = 1u << 0;
    static constexpr uint8_t kWorldBasisValid = 1u << 1;
    static constexpr uint8_t kSubtreeHasCache = 1u << 2;
    // Cumulative parity of negative local_scale axes from root down to and including this Transform
    // (valid whenever kWorldPoseValid is set). Lets local_rotation_from_world() conjugate by ancestor
    // scale signs in O(1) without walking the ancestor chain.
    static constexpr uint8_t kWorldNegScaleX = 1u << 3;
    static constexpr uint8_t kWorldNegScaleY = 1u << 4;
    static constexpr uint8_t kWorldNegScaleZ = 1u << 5;
    static constexpr uint8_t kWorldNegScaleMask = kWorldNegScaleX | kWorldNegScaleY | kWorldNegScaleZ;
    // Hints cleared by the same subtree walk as the pose. The render hint also requires
    // an epoch, slot key and creation match in the shared scene cache.
    static constexpr uint8_t kTcacheWorldValid = 1u << 6;
    static constexpr uint8_t kAnimatorCameraValid = 1u << 7;
    mutable uint8_t world_cache_flags_ = 0;
    // Transform.hasChanged state + subtree hints (fits in trailing 1-byte padding before cached_world_pos_).
    // Invariant: if any node in this subtree has kHasChanged == 0, kSubtreeHasCleanChanged is set on
    // that node and every ancestor up to the root so mark_transform_changed_impl() skips clean walks in O(1).
    // Invariant: if any node has kQuietTransform, kSubtreeHasQuiet is set on that node and every ancestor up
    // to the root; any move/reparent/retire clears the subtree and bumps quiet_transform_generation().
    // Invariant: if any node has kBoneWatched, every ancestor up to the root has kBoneWatched.
    // Invariant: if any node has kJoint2DWatched, every ancestor up to the root has kJoint2DWatched.
    static constexpr uint8_t kHasChanged = 1u << 0;
    static constexpr uint8_t kSubtreeHasCleanChanged = 1u << 1;
    static constexpr uint8_t kQuietTransform = 1u << 2;
    static constexpr uint8_t kSubtreeHasQuiet = 1u << 3;
    static constexpr uint8_t kBoneWatched = 1u << 4;
    static constexpr uint8_t kQuietBanned = 1u << 5;
    // Transient flag set on active SortingGroup Transforms during a camera cull pass (scene_collect.cpp)
    // and always cleared before after_cull or camera return. Excluded from kTransformChangeSlowMask.
    static constexpr uint8_t kHasActiveSortingGroup = 1u << 6;
    static constexpr uint8_t kJoint2DWatched = 1u << 7;
    static constexpr uint8_t kTransformChangeSlowMask =
        kSubtreeHasCleanChanged | kQuietTransform | kSubtreeHasQuiet | kBoneWatched | kJoint2DWatched;
    mutable uint8_t has_changed_flags_ = kHasChanged;

    bool mark_quiet_transform() const noexcept {
        if (!(world_cache_flags_ & kTcacheWorldValid)) return false;
        if (has_changed_flags_ & kQuietTransform) return true;
        if (has_changed_flags_ & kQuietBanned) return false;
        for (const Transform* cur = parent; cur; cur = cur->parent) {
            if (cur->has_changed_flags_ & kQuietBanned) return false;
        }
        has_changed_flags_ |= kQuietTransform | kSubtreeHasQuiet;
        for (const Transform* cur = parent; cur && !(cur->has_changed_flags_ & kSubtreeHasQuiet);
             cur = cur->parent) {
            cur->has_changed_flags_ |= kSubtreeHasQuiet;
        }
        return true;
    }
    void clear_quiet_subtree() noexcept {
        if (has_changed_flags_ & kSubtreeHasQuiet) clear_quiet_subtree_slow();
    }
    void watch_skin_bone() const noexcept {
        for (const Transform* cur = this; cur && !(cur->has_changed_flags_ & kBoneWatched); cur = cur->parent) {
            cur->has_changed_flags_ |= kBoneWatched;
        }
    }
    void watch_joint2d() const noexcept {
        for (const Transform* cur = this; cur && !(cur->has_changed_flags_ & kJoint2DWatched); cur = cur->parent) {
            cur->has_changed_flags_ |= kJoint2DWatched;
        }
    }
    // Hierarchical lazy world-space transform cache: world position & rotation (kWorldPoseValid)
    // and world linear basis columns x, y, z (kWorldBasisValid).
    mutable Vector3 cached_world_pos_{0, 0, 0};
    mutable Quaternion cached_world_rot_{0, 0, 0, 1};
    mutable Vector3 cached_world_x_{1, 0, 0};
    mutable Vector3 cached_world_y_{0, 1, 0};
    mutable Vector3 cached_world_z_{0, 0, 1};
    void bump_subtree_structure() noexcept {
        for (Transform* cur = this; cur; cur = cur->parent) {
            if (++cur->subtree_structure_version == 0) cur->subtree_structure_version = 1;
        }
    }

protected:
    Transform(ClassID id, DeferRegister) : Component(id, DeferRegister{}) {}
    void unlink_transform();

private:
    void mark_world_pose_dirty_slow() noexcept;
    void mark_has_changed_slow() noexcept;
    void clear_quiet_subtree_slow() noexcept;
    void ensure_world_pose_slow() const noexcept;
    void ensure_world_basis_slow() const noexcept;
    Vector3 lossy_scale_from_cache() const noexcept;
};

// Visits `t` and every ancestor from root down to `t` (root-first), iteratively.
// Uses a 64-entry stack buffer (no heap allocation for chains <= 64 deep) and falls back to
// std::vector for deeper bone chains without risking stack overflow.
template <class Fn>
inline void walk_ancestors_root_first(const Transform* t, Fn&& fn) {
    if (!t) return;
    const Transform* small[64];
    std::vector<const Transform*> big;
    const Transform** chain = small;
    size_t n = 0;
    for (const Transform* cur = t; cur; cur = cur->parent) {
        if (n == 64) {
            big.assign(small, small + 64);
            for (const Transform* up = cur; up; up = up->parent) big.push_back(up);
            chain = big.data();
            n = big.size();
            break;
        }
        small[n++] = cur;
    }
    for (size_t i = n; i-- > 0;) fn(chain[i]);
}

class RectTransform final : public Transform {
public:
    RectTransform() : Transform(ClassID::RectTransform, DeferRegister{}) { register_object(); }
    ~RectTransform() override { begin_destroy(); }
    Vector2 anchor_min{0.5f, 0.5f};
    Vector2 anchor_max{0.5f, 0.5f};
    Vector2 anchored_position{0, 0};
    Vector2 size_delta{100, 100};
    Vector2 pivot{0.5f, 0.5f};
    bool send_child_dimensions_change = false;

    Rect rect() const;
    Vector2 anchor_pivot_in_parent() const;
    Vector3 effective_local_position() const override;
    void set_local_position(const Vector3& lp) override;
};

class Behaviour : public Component {
public:
    explicit Behaviour(ClassID id) : Component(id, DeferRegister{}) { register_object(); }
    ~Behaviour() override { begin_destroy(); }
    bool enabled = true;

protected:
    Behaviour(ClassID id, DeferRegister) : Component(id, DeferRegister{}) {}
};

class MonoBehaviour final : public Behaviour {
public:
    MonoBehaviour() : Behaviour(ClassID::MonoBehaviour, DeferRegister{}) { register_object(); }
    ~MonoBehaviour() override { begin_destroy(); }
    int32_t execution_order = 0;
    // Unity's instance-ID order, which orders scripts of equal execution order woken by an activation (SetActive,
    // enabling, Instantiate): Unity wakes them by instance ID, highest first. A script loaded from a scene has a
    // positive ID that rises in file order (load_order, from 1); one made at run time (Instantiate, AddComponent) has
    // a negative ID that falls in creation order (load_order 0, ordered by Object::creation). activation_order_less.
    // 32 bits, as Unity's instance IDs: four billion scripts loaded from scenes before it wraps.
    uint32_t load_order = 0;
    // When OnEnable was last sent (a global sequence). Unity's Update, LateUpdate and FixedUpdate lists keep scripts of
    // equal execution order in the order they were enabled; one disabled and enabled again moves to the end, and isn't
    // called in a pass that was already running when it was enabled.
    // 32 bits (as load_order: 4 bytes a script instead of 16 with the padding a 64-bit field takes on the Vita),
    // compared by their difference (player.cpp's enable_seq_before), so the order holds across a wrap for scripts
    // enabled fewer than 2^31 enables apart.
    uint32_t enable_seq = 0;
    bool did_awake = false;
    bool did_start = false;
    bool start_pending = false;
    bool enabled_active = false;   // true while OnEnable has been sent and OnDisable has not
    bool on_destroy_sent = false;  // true once OnDestroy has been dispatched (guarantees at most once)
    bool has_coroutines = false;   // true once StartCoroutine ran on this script; cleared by stop_all_coroutines
    // Bitmask of player.cpp ActiveTickLists this MonoBehaviour is currently registered in (bits 0..3).
    uint8_t tick_mask = 0;
    // destroyCancellationToken was asked for (MonoBehaviour.OnCancellationTokenCreated): its source is cancelled
    // (MonoBehaviour.RaiseCancellation) when the script is destroyed. cancellation_raised: the destroy has raised it,
    // so a token first asked for after that (in OnDestroy, in a cancel callback) is cancelled at once. Atomic: the
    // getter may run on another thread; only the main thread raises.
    std::atomic<bool> cancellation_token_created{false};
    std::atomic<bool> cancellation_raised{false};
};

// A native object of a class we do not model yet. Keeps identity so later icalls on it
// reach a stub with a valid self pointer instead of a NullReferenceException.
// int32_t slot that bumps managed_class_epoch() whenever its value changes so untyped Placeholder caches stay exact.
struct SerializedClassIdSlot {
    int32_t value = 0;

    constexpr SerializedClassIdSlot() noexcept = default;
    constexpr explicit SerializedClassIdSlot(int32_t v) noexcept : value(v) {}
    int32_t operator=(int32_t v) noexcept {
        if (value != v) {
            value = v;
            bump_managed_class_epoch();
        }
        return v;
    }
    SerializedClassIdSlot& operator=(const SerializedClassIdSlot& o) noexcept {
        *this = o.value;
        return *this;
    }
    operator int32_t() const noexcept { return value; }
};

class Placeholder final : public Component {
public:
    Placeholder() : Component(ClassID::Placeholder, DeferRegister{}) { register_object(); }
    ~Placeholder() override;
    void on_retire() override;
    bool component = false;
    // A Behaviour's enabled state (m_Enabled in its data, then Behaviour.enabled's writes); -1 for an object that
    // isn't a Behaviour. Unity keeps it for engine components Radical doesn't model, and scripts read it back.
    int8_t enabled = -1;
    // Unity class id of the serialized object it stands for (0 when made at run time).
    SerializedClassIdSlot serialized_class_id{0};
};

using PlaceholderRetireHook = void (*)(Placeholder*);
void add_placeholder_retire_hook(PlaceholderRetireHook hook);

// Interned GameObject tag table (index 0 is always "Untagged").
// Interned GameObject tag table (id 0 is always "Untagged"). Only set_tag / intern_tag inserts;
// lookup paths (CompareTag, TagHandle, FindGameObjectsWithTag) use non-inserting find_tag_id().
uint16_t intern_tag(std::string_view tag);
int32_t find_tag_id(std::string_view tag);
const std::string& tag_from_id(uint16_t id);
bool tag_matches(uint16_t id, std::string_view name);

// When GameObjects became active in hierarchy, in order (GameObject::activation_seq): one number per GameObject made,
// and one per GameObject an activation activates (a subtree activated at once numbered in hierarchy order).
uint32_t next_activation_seq() noexcept;

class GameObject final : public Object {
public:
    GameObject() : Object(ClassID::GameObject, DeferRegister{}) { register_object(); }
    ~GameObject() override;
    void on_retire() override;
    std::vector<Component*> components;  // components[0] is the Transform
    int32_t layer = 0;
    // Scene handle: >0 for a loaded build/runtime scene, -1 for DontDestroyOnLoad, 0 unassigned.
    int32_t scene_handle = 0;
    bool is_static = false;
    // When it last became active in hierarchy (made active, or activated again): GameObject.Find returns the earliest,
    // as Unity's active-object list does.
    uint32_t activation_seq = next_activation_seq();

    uint16_t tag_id() const noexcept { return tag_id_; }
    const std::string& tag() const { return tag_from_id(tag_id_); }
    void set_tag(std::string_view t) { set_tag_id(intern_tag(t)); }
    void set_tag_id(uint16_t id);

    bool active_self() const { return active_; }
    bool active_in_hierarchy() const { return active_in_hierarchy_; }
    void set_active_self(bool active, bool from_animator = false);
    // Recomputes active_in_hierarchy_ from ancestors and propagates to descendants whose cached state changes
    // (or unconditionally when force_children is true, e.g. after out-of-order scene/clone wiring).
    void refresh_active_in_hierarchy(bool force_children = false);

    inline Transform* transform() const {
        // Transform and RectTransform are the only classes built on Transform, so the class id says it without a
        // dynamic_cast (this runs for every parent step of every activeInHierarchy check and Component.transform).
        if (components.empty()) return nullptr;
        Component* c = components[0];
        return c && (c->class_id == ClassID::Transform || c->class_id == ClassID::RectTransform)
                   ? static_cast<Transform*>(c)
                   : nullptr;
    }
    void add_component(Component* c, bool refresh_active = true);

    static constexpr uint16_t kObserverSpriteRenderer = 1u << 0;
    static constexpr uint16_t kObserverAnimator = 1u << 1;
    static constexpr uint16_t kObserverCanvas = 1u << 2;
    static constexpr uint16_t kObserverUi = 1u << 3;
    static constexpr uint16_t kObserverSceneRenderer = 1u << 4;
    static constexpr uint16_t kObserverCamera = 1u << 5;
    static constexpr uint16_t kObserverPhysics3D = 1u << 6;
    static constexpr uint16_t kObserverRigidbody = 1u << 7;
    static constexpr uint16_t kObserverLegacyAnimation = 1u << 8;
    static constexpr uint16_t kObserverLight = 1u << 9;

    bool has_activity_observer() const { return activity_observer_mask_ != 0; }
    bool has_activity_observer(uint16_t mask) const { return (activity_observer_mask_ & mask) != 0; }
    uint16_t activity_observer_mask() const noexcept { return activity_observer_mask_; }
    void mark_ui_observed() { activity_observer_mask_ |= kObserverUi; }
    void apply_active_in_hierarchy(bool v);
    uint32_t tag_index_slot_for_test() const noexcept { return tag_index_slot_; }

    // Per-GameObject visibility message listener cache (OnWillRenderObject / OnBecameVisible / OnBecameInvisible).
    // Lives in existing struct padding so sizeof(GameObject) is unchanged.
    static constexpr uint8_t kVisHasMono = 1u << 0;
    static constexpr uint8_t kVisChecked = 1u << 1;
    static constexpr uint8_t kVisWillRender = 1u << 2;
    static constexpr uint8_t kVisBecame = 1u << 3;

    bool may_have_will_render() const noexcept {
        return (visibility_msg_flags_ & kVisHasMono) != 0 &&
               (!(visibility_msg_flags_ & kVisChecked) || (visibility_msg_flags_ & kVisWillRender) != 0);
    }
    bool may_have_became_vis() const noexcept {
        return (visibility_msg_flags_ & kVisHasMono) != 0 &&
               (!(visibility_msg_flags_ & kVisChecked) || (visibility_msg_flags_ & kVisBecame) != 0);
    }
    bool visibility_msg_checked() const noexcept { return (visibility_msg_flags_ & kVisChecked) != 0; }
    void set_visibility_msg_cache(bool will_render, bool became) noexcept {
        visibility_msg_flags_ = uint8_t((visibility_msg_flags_ & kVisHasMono) | kVisChecked |
                                        (will_render ? kVisWillRender : 0u) | (became ? kVisBecame : 0u));
    }
    void invalidate_visibility_msg_cache(bool added_mono = false) noexcept {
        visibility_msg_flags_ = uint8_t((visibility_msg_flags_ & kVisHasMono) | (added_mono ? kVisHasMono : 0u));
    }

    // Set once destroy_immediate enters the OnDestroy phase (after OnDisable): Unity rejects
    // Transform.SetParent on or into an object once OnDestroy starts, while still allowing
    // reparenting with full notifications during OnDisable. Lives in trailing struct padding.
    bool destroy_reparent_locked = false;

private:
    friend class Object;
    friend void remove_from_tag_bucket_locked(GameObject* go) noexcept;
    void unlink_game_object();
    uint32_t tag_index_slot_ = ~uint32_t(0);  // index in g_tag_buckets[tag_id_] when tag_id_ != 0, ~0u otherwise
    uint16_t tag_id_ = 0;                     // interned tag index (0 = "Untagged")
    uint16_t activity_observer_mask_ = 0;
    bool active_ = true;
    bool active_in_hierarchy_ = true;
    uint8_t visibility_msg_flags_ = 0;
};

// Hooks notified when a GameObject with an observed component (SpriteRenderer, Animator) flips
// active_in_hierarchy(), or when an observed component is attached/unlinked/retired, or when an
// object is marked persistent_asset after attach (prefab finishing). Multiple observers may register.
// Passing a specific observer_mask (e.g. GameObject::kObserverAnimator) lets notify_activity_changed()
// skip hooks whose bits do not overlap go->activity_observer_mask().
using GameObjectActivityHook = void (*)(GameObject* go);
using ComponentAttachHook = void (*)(Component* c);
void add_game_object_activity_hook(GameObjectActivityHook hook, uint16_t observer_mask = 0xffffu);
void add_component_attach_hook(ComponentAttachHook hook);
void notify_persistent_asset_changed(Object* o);
// Monotonic structural generation for uGUI Canvas batch caches: bumped globally when a UI asset
// retires or a detached/unowned UI node changes, or targeted to the owning root Canvas via
// notify_ui_structure_changed_for() so edits in one canvas do not invalidate unrelated canvases.
using UiStructureHook = bool (*)(const GameObject* go);
void set_ui_structure_hook(UiStructureHook hook);
uint64_t ui_structure_generation();
void notify_ui_structure_changed();
void notify_ui_structure_changed_for(const GameObject* go);
// Next Object::creation value to be assigned (monotonically increasing).
uint32_t next_object_creation();
// Monotonic sequence for Camera::enable_order (Unity's RenderManager::AddCamera order).
uint64_t next_camera_enable_seq() noexcept;

// Lifetime invariant (graveyard):
// Destroy/DestroyImmediate and component upgrades (Transform -> RectTransform) never `delete` a native Object
// inline while any native call frame might still hold a raw Object* across a managed callback. Instead,
// retire_object() marks the object destroyed, unregisters it (managed `== null`, find_object/object_from_ptr
// return null), unlinks it from scene/component/engine lists via on_retire(), and queues its memory in the
// graveyard. Native memory is freed only at safe points via flush_graveyard():
//   1. Frame boundary after rendering, draw-queue resolution, end-of-frame coroutines, and all dispatch.
//   2. End of a top-level scene load or unload that is not nested inside a managed callback.
//   3. Player shutdown.
// Every holder keeping a raw Object* across callbacks must treat `obj->is_destroyed()` as absent.
void retire_object(Object* o);
void flush_graveyard();
// While an animation forget batch is open, retiring AnimationClips and RuntimeAnimatorControllers only notes them;
// when the last batch closes, every Animator, AnimatorController, and AnimatorOverrideController is swept once.
void begin_animation_forget_batch();
void end_animation_forget_batch();
struct AnimationForgetBatch {
    explicit AnimationForgetBatch(bool on) : on_(on) {
        if (on_) begin_animation_forget_batch();
    }
    ~AnimationForgetBatch() {
        if (on_) end_animation_forget_batch();
    }
    AnimationForgetBatch(const AnimationForgetBatch&) = delete;
    AnimationForgetBatch& operator=(const AnimationForgetBatch&) = delete;
private:
    bool on_;
};
size_t graveyard_size();
// Incremented each time flush_graveyard() actually frees retired objects; while unchanged, raw Object* pointers
// collected on the main thread remain valid memory (callers still check o->is_destroyed() / o->destroying).
uint64_t graveyard_flush_epoch() noexcept;
// Runs at the start of every flush that frees something, for holders that keep raw pointers across
// frames (the renderer's draw queue) to let go of destroyed objects first. One hook.
using GraveyardFlushHook = void (*)();
void set_graveyard_flush_hook(GraveyardFlushHook hook);
// Registers a drain callback invoked on the main thread during flush_graveyard() for deferred
// non-Object native handle tables (RectOffset, MaterialPropertyBlock, TextGenerator, ...).
using NativeGraveyardDrainFn = void (*)(void* ctx);
void add_native_graveyard_drain(NativeGraveyardDrainFn fn, void* ctx);

// Scoped snapshot of live native objects.
// Guarantee: while an ObjectSnapshot is alive, every Object* in it was fully constructed before publication
// (derived constructors publish via register_object() only once built), and any other thread destroying an
// Object blocks in Object::begin_destroy() (before derived members, vtable, or wrappers are torn down) until
// this snapshot is released. Non-copyable and non-movable (C++17 guaranteed copy elision covers returns).
// Destroy on the same thread that created it; keep snapshots short-lived and do not hold one across managed
// callbacks or object destruction (a thread holding an ObjectSnapshot must not destroy Objects).
struct ClassDeltaBatch;

class ObjectSnapshot {
public:
    ObjectSnapshot() = default;
    ~ObjectSnapshot();
    ObjectSnapshot(const ObjectSnapshot&) = delete;
    ObjectSnapshot& operator=(const ObjectSnapshot&) = delete;
    ObjectSnapshot(ObjectSnapshot&&) = delete;
    ObjectSnapshot& operator=(ObjectSnapshot&&) = delete;

    auto begin() const { return objects_.begin(); }
    auto end() const { return objects_.end(); }
    size_t size() const { return objects_.size(); }
    bool empty() const { return objects_.empty(); }
    Object* operator[](size_t i) const { return objects_[i]; }
    const std::vector<Object*>& objects() const { return objects_; }

private:
    friend ObjectSnapshot all_objects();
    friend ObjectSnapshot snapshot_guard();
    friend ObjectSnapshot objects_of_class_raw(ClassID id);
    friend ObjectSnapshot objects_with_tag_id(uint16_t tag_id);
    friend ObjectSnapshot objects_of_classes(const std::vector<ClassID>& ids);
    friend struct ClassDeltaBatch;
    friend ClassDeltaBatch drain_class_delta(ClassID id, const void* reader_tag);
    ObjectSnapshot(std::vector<Object*>&& objects, bool active, bool on_main) noexcept;
    std::vector<Object*> objects_;
    // Always present so sizeof(ObjectSnapshot) cannot differ across TUs with mismatched NDEBUG;
    // populated and checked only under !NDEBUG in object.cpp.
    std::thread::id owner_{};
    bool active_ = false;
    bool on_main_ = false;
};

// Scoped snapshot of all live native objects (protects object lifetime while held).
ObjectSnapshot all_objects();
// Lightweight zero-copy lifetime guard: prevents other threads from tearing down live Objects while held
// without copying any class vectors.
ObjectSnapshot snapshot_guard();
// Batch-validates `ptrs` against the live object registry under a single lock, appending every live non-destroyed
// Object* to `out` (used by UnloadUnusedAssets' managed reference scan to avoid per-reference mutex locks).
void resolve_live_object_ptrs(const intptr_t* ptrs, size_t count, std::vector<Object*>& out);
size_t live_object_count();
// Scoped snapshot of live objects whose class_id is id (protects object lifetime while held).
ObjectSnapshot objects_of_class_raw(ClassID id);
// Scoped snapshot of live GameObjects currently indexed under `tag_id` (tag_id == 0 returns all live GameObjects
// so callers filter tag_id() == 0; non-zero tags return the exact per-tag bucket).
ObjectSnapshot objects_with_tag_id(uint16_t tag_id);
// The class ids that have live objects.
std::vector<ClassID> live_class_ids();
// Incremented whenever a ClassID enters or leaves the set of non-empty live classes.
uint64_t live_classes_generation() noexcept;
// Scoped snapshot of the live objects of these class ids, class by class (protects object lifetime while held).
ObjectSnapshot objects_of_classes(const std::vector<ClassID>& ids);
// A number that changes whenever an object of class id is registered or unregistered (made, destroyed or
// retired), so a cache built from objects_of_class_raw(id) can tell it is stale without taking a snapshot.
uint64_t class_generation(ClassID id);
// Incremental lifecycle batch for a class id and a process-lifetime reader:
// - On the first call (or after an overflow of >4096 queued events), `full_reset` is true and `events` holds
//   {o, true} for every currently live object of `id`.
// - On subsequent calls, `events` holds chronological {o, true} (registered) and {o, false} (begin_destroy)
//   entries since the previous drain. Never dereference pointers from {o, false} entries!
// `snapshot` keeps all live objects alive while the caller updates its index; drop it before calling managed code.
// Use a distinct stable tag per consumer. Each (id, tag) retains a bounded queue for the life of the process.
struct ClassDeltaBatch {
    bool full_reset = false;
    uint64_t generation = 0;
    std::vector<std::pair<Object*, bool>> events;
    ObjectSnapshot snapshot;
};
ClassDeltaBatch drain_class_delta(ClassID id, const void* reader_tag);
// Start at the current generation when the caller has already rebuilt its own index.
uint64_t reset_class_delta(ClassID id, const void* reader_tag);
// Notify tracked class-delta caches when an already-registered object's managed_class changes.
void note_object_reclassified(Object* o) noexcept;
// Incremented whenever a GameObject's layer changes, so per-layer renderer caches can tell they are stale.
uint64_t layer_generation();
void bump_layer_generation();
// Targeted layer-change notification for a single GameObject: bumps layer_generation() for render/ui
// caches, and invokes the Physics2D / Physics3D layer hooks without forcing global full-scene layer rescans.
uint64_t physics2d_layer_generation() noexcept;
void bump_physics2d_layer_generation() noexcept;
using Physics2DLayerHook = void (*)(GameObject* go);
void set_physics2d_layer_hook(Physics2DLayerHook hook);
uint64_t physics3d_layer_generation() noexcept;
using Physics3DLayerHook = void (*)(GameObject* go);
void set_physics3d_layer_hook(Physics3DLayerHook hook);
void bump_layer_generation_for(GameObject* go);
// Main-thread convenience copy: takes a short-lived snapshot and releases it before returning,
// for main-thread loops (player script/camera dispatch) that invoke managed callbacks or render.
template <class T>
std::vector<T*> objects_of_class(ClassID id) {
    ObjectSnapshot v = objects_of_class_raw(id);
    std::vector<T*> out;
    out.reserve(v.size());
    for (Object* o : v) out.push_back(static_cast<T*>(o));
    return out;
}

// Heap bytes of the tables behind all_objects(), find_object() and object_from_ptr().
struct ObjectTableMemory {
    HeapBytes slots;
    HeapBytes live;
    HeapBytes classes;
    HeapBytes moved;
    size_t moved_count = 0;
    HeapBytes total() const {
        HeapBytes h;
        h.add(slots);
        h.add(live);
        h.add(classes);
        h.add(moved);
        return h;
    }
};
ObjectTableMemory object_table_memory();
HeapBytes object_table_bytes();

template <class T>
inline constexpr bool kObjectCastTraitMissing = false;

// Fast type-checked casts from Object* using ClassID (zero bytes added to Object). Every Object type cast this way
// needs a specialization below (RADICAL_OBJECT_CAST_CLASS_ID or RADICAL_OBJECT_CAST_PRED, next to its class), visible
// where the cast is: there is no RTTI fallback, because dynamic_cast costs a hierarchy walk per call on hot binding
// paths (Behaviour.enabled through Placeholder, #491). Debug builds assert exact agreement with RTTI.
template <class T>
struct ObjectCastTraits {
    static_assert(kObjectCastTraitMissing<T>,
                  "object_cast<T>: no ObjectCastTraits<T>; add RADICAL_OBJECT_CAST_CLASS_ID/PRED for T, or include its "
                  "header");
    static T* cast(Object*);
    static const T* cast(const Object*);
};

template <>
struct ObjectCastTraits<Object> {
    static Object* cast(Object* o) { return o; }
    static const Object* cast(const Object* o) { return o; }
};

#define RADICAL_OBJECT_CAST_CLASS_ID(Type, Id)                                \
    template <>                                                               \
    struct ObjectCastTraits<Type> {                                           \
        static Type* cast(Object* o) {                                        \
            return o->class_id == (Id) ? static_cast<Type*>(o) : nullptr;     \
        }                                                                     \
        static const Type* cast(const Object* o) {                            \
            return o->class_id == (Id) ? static_cast<const Type*>(o) : nullptr; \
        }                                                                     \
    }

#define RADICAL_OBJECT_CAST_PRED(Type, Pred)                                  \
    template <>                                                               \
    struct ObjectCastTraits<Type> {                                           \
        static Type* cast(Object* o) {                                        \
            return (Pred)(o->class_id) ? static_cast<Type*>(o) : nullptr;     \
        }                                                                     \
        static const Type* cast(const Object* o) {                            \
            return (Pred)(o->class_id) ? static_cast<const Type*>(o) : nullptr; \
        }                                                                     \
    }

namespace object_detail {

constexpr uint32_t kSmallClassIdMax = 383;
constexpr size_t kSmallClassIdWords = (kSmallClassIdMax + 32) / 32;

// 32-bit words (12 x uint32_t = 48 B) avoid 64-bit variable shifts on 32-bit ARMv7 Thumb-2.
struct ClassIdBitset {
    uint32_t words[kSmallClassIdWords] = {};
    constexpr void set(ClassID id) noexcept {
        const uint32_t v = static_cast<uint32_t>(id);
        words[v >> 5] |= (uint32_t(1) << (v & 31u));
    }
    constexpr bool test(uint32_t v) const noexcept {
        return (words[v >> 5] & (uint32_t(1) << (v & 31u))) != 0;
    }
};

// Non-component ClassIDs in [0..kSmallClassIdMax]; everything else in that range is a Component subclass.
constexpr ClassIdBitset kNonComponentSmallBits = []() constexpr {
    ClassIdBitset b;
    constexpr ClassID kNonComponents[] = {
        ClassID::Object, ClassID::GameObject, ClassID::Avatar, ClassID::AvatarMask,
        ClassID::AnimationClip, ClassID::AudioClip, ClassID::AnimatorController, ClassID::MonoScript,
        ClassID::AnimatorOverrideController, ClassID::TextAsset, ClassID::AssetBundle, ClassID::Font, ClassID::Material,
        ClassID::Texture, ClassID::Texture2D, ClassID::Cubemap, ClassID::Mesh, ClassID::Shader,
        ClassID::RenderTexture, ClassID::Sprite, ClassID::PhysicsMaterial2D, ClassID::PhysicsMaterial,
        ClassID::RenderSettings, ClassID::LightmapSettings, ClassID::AudioMixer, ClassID::AudioMixerGroup,
        ClassID::AudioMixerSnapshot,
    };
    for (ClassID id : kNonComponents) b.set(id);
    return b;
}();

// Behaviour subclass ClassIDs in [0..kSmallClassIdMax] (all Behaviour ClassIDs except Grid/Tilemap > 156M).
constexpr ClassIdBitset kBehaviourSmallBits = []() constexpr {
    ClassIdBitset b;
    constexpr ClassID kBehaviours[] = {
        ClassID::Behaviour, ClassID::Camera, ClassID::AudioListener, ClassID::AudioSource,
        ClassID::AudioHighPassFilter, ClassID::AudioLowPassFilter, ClassID::AudioReverbZone,
        ClassID::AudioDistortionFilter, ClassID::Animation, ClassID::Animator, ClassID::MonoBehaviour,
        ClassID::PlayableDirector, ClassID::SortingGroup, ClassID::Canvas, ClassID::CanvasGroup, ClassID::CircleCollider2D,
        ClassID::PolygonCollider2D, ClassID::BoxCollider2D, ClassID::CompositeCollider2D,
        ClassID::EdgeCollider2D, ClassID::CapsuleCollider2D, ClassID::PlatformEffector2D,
        ClassID::SpringJoint2D, ClassID::HingeJoint2D, ClassID::RelativeJoint2D, ClassID::TargetJoint2D,
        ClassID::Light, ClassID::MeshCollider, ClassID::BoxCollider,
        ClassID::SphereCollider, ClassID::CapsuleCollider, ClassID::CharacterController,
        ClassID::ConstantForce, ClassID::NavMeshAgent, ClassID::NavMeshObstacle,
    };
    for (ClassID id : kBehaviours) b.set(id);
    return b;
}();

}  // namespace object_detail

inline bool class_is_component_base(ClassID id) noexcept {
    const uint32_t v = static_cast<uint32_t>(id);
    if (__builtin_expect(v <= object_detail::kSmallClassIdMax, 1)) return !object_detail::kNonComponentSmallBits.test(v);
    // Out-of-range ClassIDs (Placeholder = -1, Grid, Tilemap, TilemapRenderer, SpriteShapeRenderer) are all Components.
    return true;
}

inline bool class_is_transform_base(ClassID id) noexcept {
    return id == ClassID::Transform || id == ClassID::RectTransform;
}

inline bool class_is_behaviour_base(ClassID id) noexcept {
    const uint32_t v = static_cast<uint32_t>(id);
    if (__builtin_expect(v <= object_detail::kSmallClassIdMax, 1)) return object_detail::kBehaviourSmallBits.test(v);
    return id == ClassID::Grid || id == ClassID::Tilemap;
}

static_assert(!object_detail::kNonComponentSmallBits.test(uint32_t(ClassID::MonoBehaviour)));
static_assert(object_detail::kNonComponentSmallBits.test(uint32_t(ClassID::GameObject)));
static_assert(object_detail::kNonComponentSmallBits.test(uint32_t(ClassID::Cubemap)));
static_assert(object_detail::kNonComponentSmallBits.test(uint32_t(ClassID::Material)));
static_assert(object_detail::kNonComponentSmallBits.test(uint32_t(ClassID::AssetBundle)));
static_assert(object_detail::kBehaviourSmallBits.test(uint32_t(ClassID::MonoBehaviour)));
static_assert(object_detail::kBehaviourSmallBits.test(uint32_t(ClassID::AudioSource)));
static_assert(!object_detail::kBehaviourSmallBits.test(uint32_t(ClassID::Transform)));
static_assert(!object_detail::kBehaviourSmallBits.test(uint32_t(ClassID::GameObject)));

RADICAL_OBJECT_CAST_PRED(Component, class_is_component_base);
RADICAL_OBJECT_CAST_PRED(Transform, class_is_transform_base);
RADICAL_OBJECT_CAST_CLASS_ID(RectTransform, ClassID::RectTransform);
RADICAL_OBJECT_CAST_PRED(Behaviour, class_is_behaviour_base);
RADICAL_OBJECT_CAST_CLASS_ID(MonoBehaviour, ClassID::MonoBehaviour);
RADICAL_OBJECT_CAST_CLASS_ID(GameObject, ClassID::GameObject);
RADICAL_OBJECT_CAST_CLASS_ID(Placeholder, ClassID::Placeholder);

template <class T>
T* fast_object_cast(Object* o) {
    if (!o) return nullptr;
    T* out = ObjectCastTraits<T>::cast(o);
    assert(out == dynamic_cast<T*>(o) && "ObjectCastTraits mismatch with RTTI");
    return out;
}

template <class T>
const T* fast_object_cast(const Object* o) {
    if (!o) return nullptr;
    const T* out = ObjectCastTraits<T>::cast(o);
    assert(out == dynamic_cast<const T*>(o) && "ObjectCastTraits mismatch with RTTI");
    return out;
}

template <class T>
T* object_cast(intptr_t ptr) {
    return fast_object_cast<T>(object_from_ptr(ptr));
}

// TEST-ONLY (tests/core/object_test.cpp): suppresses the debug assert for destroying an Object while holding
// an ObjectSnapshot so the AB-BA deadlock-avoidance test can run in Debug builds.
void set_allow_destroy_under_snapshot_for_test(bool allow);

}  // namespace radical

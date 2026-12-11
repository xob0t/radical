// The native object model: what a managed UnityEngine.Object's m_CachedPtr points at.
//
// Managed code reads exactly one thing from this memory itself: the instance id, at the
// offset our GetOffsetOfInstanceIDInCPlusPlusObject icall reports (instance_id_offset()).
// Everything else goes through icalls, so the layout is otherwise ours.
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

struct Il2CppClass;
struct Il2CppObject;

namespace radical {

// Unity's persistent class ids, for the types we model. The numbers match Unity's so
// serialized data can be mapped onto them later.
enum class ClassID : int32_t {
    Object = 0,
    GameObject = 1,
    Component = 2,
    Transform = 4,
    Behaviour = 8,
    Camera = 20,
    AnimationClip = 74,
    AudioListener = 81,
    AudioSource = 82,
    AudioClip = 83,
    AnimatorController = 91,
    Animator = 95,
    MonoBehaviour = 114,
    MonoScript = 115,
    AnimatorOverrideController = 221,
    // AudioMixer assets (runtime/audio/audio_mixer.h): the ids a build stores them under.
    AudioMixer = 241,
    AudioMixerGroup = 243,
    AudioMixerSnapshot = 245,
    RectTransform = 224,
    PlayableDirector = 320,
    // Assets (runtime/assets).
    TextAsset = 49,
    // Legacy text (runtime/text).
    Font = 128,
    // Render objects (runtime/render).
    Material = 21,
    MeshRenderer = 23,
    Renderer = 25,
    Texture = 27,
    Texture2D = 28,
    MeshFilter = 33,
    Mesh = 43,
    Shader = 48,
    RenderTexture = 84,
    SpriteRenderer = 212,
    Sprite = 213,
    CanvasRenderer = 222,
    Canvas = 223,
    CanvasGroup = 225,
    SpriteMask = 331,
    Grid = 156049354,
    TilemapRenderer = 483693784,
    SpriteShapeRenderer = 1971053207,
    LineRenderer = 120,
    TrailRenderer = 96,
    Tilemap = 1839735485,
    // Physics2D (runtime/physics2d).
    Rigidbody2D = 50,
    CircleCollider2D = 58,
    PolygonCollider2D = 60,
    BoxCollider2D = 61,
    PhysicsMaterial2D = 62,
    CompositeCollider2D = 66,
    EdgeCollider2D = 68,
    CapsuleCollider2D = 70,
    PlatformEffector2D = 251,
    SpringJoint2D = 231,
    // Lighting (runtime/render/lighting.h).
    Light = 108,
    RenderSettings = 104,
    // 3D colliders as data (bindings/box_collider.cpp).
    BoxCollider = 65,
    // ParticleSystem (runtime/particles).
    ParticleSystem = 198,
    ParticleSystemRenderer = 199,
    // Native objects the spike creates without modelling (RenderTexture, AudioSource, ...).
    Placeholder = -1,
};

const char* class_id_name(ClassID id);

class Object;
// Called by ~Object first, while the object is still whole as an Object (scripting/managed.cpp sets it, to release
// the object's managed wrapper).
using ObjectDestroyHook = void (*)(Object*);
void set_object_destroy_hook(ObjectDestroyHook hook);

class GameObject;

// Monotonic epochs for AnimatorBindCache and PPtr/target invalidation (defined in object.cpp).
uint64_t object_retire_epoch() noexcept;
uint64_t instance_id_change_epoch() noexcept;
uint64_t compact_name_rename_epoch() noexcept;
uint64_t compact_name_any_write_epoch() noexcept;
void note_compact_name_write(bool was_nonempty) noexcept;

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
    bool retired_ = false;

private:
    friend void retire_object(Object* o);
    friend void note_object_reclassified(Object* o) noexcept;
    bool deferred_register_ = false;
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

// Incremented whenever a Transform or RectTransform changes pose, scale, rect layout, or parent.
uint64_t transform_change_generation() noexcept;
uint64_t bump_transform_change_generation() noexcept;
// Incremented whenever any Transform's parent pointer changes (set_parent, unlink, scene/clone/upgrade wiring).
uint64_t transform_reparent_generation() noexcept;
uint64_t bump_transform_reparent_generation() noexcept;

// Rounds of transform changes, for caches that keep a world matrix across frames (sprite.cpp's cull):
// mark_transform_changed() stamps the transform with the current round (Transform::world_change_round), and
// begin_transform_change_round() starts the next one. A world matrix computed during round R is still current while
// neither its transform nor any ancestor has a stamp >= R (a world matrix changes only through a local pose or a
// parent change of the transform or an ancestor, and each marks that transform). Main thread only, as the writes are.
extern uint32_t g_transform_change_round;
uint32_t begin_transform_change_round();

class Transform : public Component {
public:
    Transform() : Component(ClassID::Transform, DeferRegister{}) { register_object(); }
    ~Transform() override;
    void on_retire() override;
    // What a cache's check of an unchanged transform reads, first (sprite.cpp's cull): parent, cache slot, version,
    // round; the local pose after them.
    Transform* parent = nullptr;
    // Direct slot index in sprite.cpp's shared TransformWorldCache (~0u when unassigned).
    mutable uint32_t render_world_slot = ~uint32_t(0);
    // Monotonic version bumped whenever this Transform (or RectTransform) changes locally or reparents. Every write
    // of the local pose goes through mark_transform_changed(), so physics2d's pose sync and sprite.cpp's
    // TransformWorldCache read this instead of comparing the pose. Kept beside `parent` and `render_world_slot`: the
    // cache's check of an unchanged transform reads those three.
    uint64_t transform_version = bump_transform_change_generation();
    // The round of this transform's last local pose or parent change (begin_transform_change_round).
    uint32_t world_change_round = 0;
    Vector3 local_position{0, 0, 0};
    Quaternion local_rotation{0, 0, 0, 1};
    Vector3 local_scale{1, 1, 1};
    std::vector<Transform*> children;
    mutable uint64_t cached_world_version = 0;
    mutable uint64_t cached_world_epoch = 0;

    void mark_transform_changed() noexcept {
        transform_version = bump_transform_change_generation();
        world_change_round = g_transform_change_round;
    }

    Vector3 position() const;  // world position (translation and parent scale/rotation)
    void set_position(const Vector3& world_pos);
    virtual Vector3 effective_local_position() const { return local_position; }
    virtual void set_local_position(const Vector3& lp) {
        if (local_position.x == lp.x && local_position.y == lp.y && local_position.z == lp.z) return;
        local_position = lp;
        mark_transform_changed();
    }
    Quaternion rotation() const;
    void set_rotation(const Quaternion& world_rot);
    Vector3 lossy_scale() const;
    Vector3 transform_point(const Vector3& local_p) const;
    Vector3 inverse_transform_point(const Vector3& world_p) const;
    Vector3 transform_vector(const Vector3& local_v) const;  // linear (rotation + scale) into world space
    Vector3 inverse_transform_vector(const Vector3& world_v) const;
    Vector3 transform_direction(const Vector3& local_d) const;
    Vector3 inverse_transform_direction(const Vector3& world_d) const;
    void set_parent(Transform* new_parent, bool world_position_stays = true);
    bool is_child_of(const Transform* ancestor) const;

    // Monotonic per-subtree structural version bumped when children, components, sibling order,
    // or descendant names/destroying flags change under this Transform.
    uint32_t subtree_structure_version = 1;
    void bump_subtree_structure() noexcept {
        for (Transform* cur = this; cur; cur = cur->parent) {
            if (++cur->subtree_structure_version == 0) cur->subtree_structure_version = 1;
        }
    }

protected:
    Transform(ClassID id, DeferRegister) : Component(id, DeferRegister{}) {}
    void unlink_transform();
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

class Camera final : public Behaviour {
public:
    Camera() : Behaviour(ClassID::Camera, DeferRegister{}) { register_object(); }
    ~Camera() override { begin_destroy(); }
    float depth = 0;
    float field_of_view = 60.0f;
    float orthographic_size = 5;
    bool orthographic = true;
    float near_clip = 0.3f;
    float far_clip = 1000;
    int32_t clear_flags = 1;
    uint32_t culling_mask = 0xffffffffu;
    Color background{0, 0, 0, 0};
    Rect rect{0, 0, 1, 1};
    Object* target_texture = nullptr;
    float aspect = 0;  // Camera.aspect a script set; 0 = implicit (the pixel rect's), as after ResetAspect
    // Camera.allowHDR: with image effects, the camera draws into a half-float target where the device has them
    // (render::camera_effect_format).
    bool allow_hdr = true;
    bool use_physical_properties = false;
    Vector2 lens_shift{0, 0};  // a physical perspective camera's, in sensor sizes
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
    uint64_t load_order = 0;
    // When OnEnable was last sent (a global sequence). Unity's Update, LateUpdate and FixedUpdate lists keep scripts of
    // equal execution order in the order they were enabled; one disabled and enabled again moves to the end, and isn't
    // called in a pass that was already running when it was enabled.
    uint64_t enable_seq = 0;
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

struct NativeAnimationCurve;

class PlayableDirector final : public Behaviour {
public:
    PlayableDirector() : Behaviour(ClassID::PlayableDirector, DeferRegister{}) { register_object(); }
    ~PlayableDirector() override { begin_destroy(); }
    int32_t playable_asset_id = 0;
    int32_t initial_state = 1;  // 0 Paused, 1 Playing (playOnAwake)
    int32_t wrap_mode = 2;      // 0 Hold, 1 Loop, 2 None
    int32_t update_mode = 1;    // 0 DSPClock, 1 GameTime, 2 UnscaledGameTime, 3 Manual
    double initial_time = 0.0;
    double time = 0.0;
    double duration = 0.0;
    int32_t play_state = 0;     // 0 Paused, 1 Playing
    bool graph_active = false;  // true from Play() until Stop(), including while Paused
    // The PlayableGraph scripts reach through playableGraph: a new version each time a graph is made, so a handle to
    // a destroyed graph stops being valid, and its root playable's speed (time moves by dt * speed; 0 holds it).
    uint32_t graph_version = 0;
    double root_speed = 1.0;
    bool root_paused = false;  // the root playable's Pause() (PlayableHandle.Pause): holds time like speed 0
    bool started_initial = false;
    bool tracks_parsed = false;
    // The directors' pass (player.cpp's update_directors) it holds its start time on after Play(): Unity's director
    // doesn't advance on its first update after Play, so time is 0 at LateUpdate on the frame it is played from
    // Awake/playOnAwake, Start or Update, and on the next frame when it is played from another director's stopped
    // event.
    int64_t hold_pass = -1;
    // Play() made or restarted the graph and it hasn't been evaluated yet: Unity evaluates a played graph (its activation
    // and animation tracks) in its first directors' pass (hold_pass), not inside Play().
    bool eval_pending = false;

    Object* playable_asset() const;
    void set_playable_asset(Object* o);

    // Keyed by instance_id so bindings never dangle across graveyard flushes or Transform->RectTransform upgrades.
    struct SceneBinding {
        int32_t key_id = 0;
        int32_t value_id = 0;
    };
    std::vector<SceneBinding> scene_bindings;
    // The exposed-reference table (ExposedReference.Resolve, GetReferenceValue): PropertyName id -> instance id.
    struct ExposedReference {
        int32_t name_id = 0;
        int32_t value_id = 0;
    };
    std::vector<ExposedReference> exposed_references;

    struct ActivationTrackState {
        int32_t target_id = 0;
        int32_t post_playback_state = 2;  // 0 Active, 1 Inactive, 2 Revert, 3 LeaveAsIs
        bool initial_active = false;
        bool captured_initial = false;
        struct Clip {
            double start = 0.0;
            double end = 0.0;
        };
        std::vector<Clip> clips;
    };
    std::vector<ActivationTrackState> activation_tracks;
    bool has_activation_track = false;  // any unmuted ActivationTrack, bound or not (director_advance)

    // An AnimationTrack (TimelineClips of AnimationPlayableAssets, or its recorded infinite clip) and its override
    // tracks, driving the Animator it is bound to.
    struct AnimationClipState {
        double start = 0.0, end = 0.0;  // timeline seconds
        double clip_in = 0.0, time_scale = 1.0;
        int32_t pre_mode = 0, post_mode = 0;  // TimelineClip.ClipExtrapolation: 0 None, 1 Hold, 2 Loop, 3 PingPong, 4 Continue
        double pre_time = 0.0, post_time = 0.0;
        double mix_in = 0.0, mix_out = 0.0;  // blend (or ease) durations
        // The clip's authored mix curves (TimelineClip.mixInCurve / mixOutCurve); null: Timeline's defaults.
        std::shared_ptr<NativeAnimationCurve> mix_in_curve, mix_out_curve;
        int32_t clip_id = 0;                 // the AnimationClip
        int32_t loop = 0;                    // AnimationPlayableAsset.LoopMode: 0 UseSourceAsset, 1 On, 2 Off
        // Root transform offsets (the track's composed with the clip's, see anim::TimelineSample), when the track
        // applies transform offsets; remove_start: AnimationPlayableAsset.removeStartOffset.
        bool root_offset = false, remove_start = false;
        Vector3 offset_pos{0, 0, 0};
        Quaternion offset_rot{0, 0, 0, 1};
        // A track's recorded infinite clip: plays at timeline time (less `start`) for the whole timeline.
        bool infinite = false;
        double reach() const { return start - pre_time; }  // the earliest time it contributes
    };
    struct AnimationTrackState {
        int32_t animator_id = 0;
        // [0] the track, then its override tracks in order; each layer's clips by reach().
        std::vector<std::vector<AnimationClipState>> layers;
    };
    std::vector<AnimationTrackState> animation_tracks;
};

namespace anim {
struct ClipData;
struct ControllerData;
struct CompiledControllerBindings;
struct AnimatorBindCache;
struct AnimatorRuntime;
struct TimelineRuntime;
}  // namespace anim

class AnimationClip final : public Object {
public:
    AnimationClip() : Object(ClassID::AnimationClip, DeferRegister{}) { register_object(); }
    ~AnimationClip() override;
    void on_retire() override;
    float length = 0.0f;
    float sample_rate = 60.0f;
    bool legacy = false;
    bool loop_time = false;
    // Curves, bindings and events (animation/data.h); null for a clip with none. Shared and immutable once loaded.
    std::shared_ptr<const anim::ClipData> data;
};

class RuntimeAnimatorController final : public Object {
public:
    explicit RuntimeAnimatorController(ClassID id = ClassID::AnimatorController) : Object(id, DeferRegister{}) {
        register_object();
    }
    ~RuntimeAnimatorController() override;
    void on_retire() override;

    // Layers, state machines and parameters (animation/data.h); null for an override controller.
    std::shared_ptr<const anim::ControllerData> data;
    std::vector<AnimationClip*> clips;
    // Cached deduplicated binding plan built on demand by animation/animator.cpp; cleared on retire.
    mutable std::shared_ptr<anim::CompiledControllerBindings> binding_plan;

    // For AnimatorOverrideController (ClassID 221):
    RuntimeAnimatorController* base_controller = nullptr;
    std::vector<std::pair<AnimationClip*, AnimationClip*>> overrides;

    // The state machines this controller plays: its own, or its base controller's (override controllers). Null when
    // there are none.
    const anim::ControllerData* effective_data() const;
    // The clip a state's blend tree leaf plays: m_AnimationClips[clip_index] of the controller that owns the state
    // machine, through every override on the way. Null when absent or destroyed.
    AnimationClip* resolve_clip(uint32_t clip_index) const;
    // Every clip the controller can play, overrides applied (AnimatorController.animationClips).
    std::vector<AnimationClip*> all_clips() const;
};

class Animator final : public Behaviour {
public:
    Animator() : Behaviour(ClassID::Animator, DeferRegister{}) { register_object(); }
    ~Animator() override;
    void on_retire() override;
    RuntimeAnimatorController* controller = nullptr;
    // Keyed by instance id, like PlayableDirector::playable_asset_id: an avatar retired or freed by the graveyard
    // reads as null instead of dangling.
    int32_t avatar_id = 0;
    Object* avatar() const;
    void set_avatar(Object* o);
    int32_t culling_mode = 0;  // AnimatorCullingMode: 0 AlwaysAnimate, 1 CullUpdateTransforms, 2 CullCompletely
    int32_t update_mode = 0;   // AnimatorUpdateMode: 0 Normal, 1 Fixed (AnimatePhysics), 2 UnscaledTime
    float speed = 1.0f;
    bool apply_root_motion = false;
    bool keep_state_on_disable = false;
    bool write_defaults_on_disable = false;
    bool fire_events = true;
    bool log_warnings = true;

    // The playing state: parameters, layer states, bindings to the scene (animation/animator.cpp). Made on first
    // use and dropped when the controller changes or is destroyed.
    std::shared_ptr<anim::AnimatorRuntime> runtime;
    // Structural bind cache preserved across pooled SetActive(false)/SetActive(true) cycles, validated against
    // root->subtree_structure_version, controller binding_plan, and global epochs.
    std::shared_ptr<anim::AnimatorBindCache> bind_cache;
    // What a PlayableDirector's AnimationTracks drive on this Animator (animation/animator.cpp), while one does.
    std::shared_ptr<anim::TimelineRuntime> timeline;
    // What they drove when the director let go of an Animator with a controller: the controller writes those
    // properties' defaults when it next runs (animation/animator.cpp, release_timeline).
    std::shared_ptr<anim::TimelineRuntime> released_timeline;

    // Makes the runtime for the controller if it has none (the layers' default states, the default parameters).
    void ensure_initialized();
    // Slot inside animation/animator.cpp's active-animator index (-1 when absent).
    int32_t active_slot = -1;
    // Whether this Animator is currently counted toward the active-animator index's AnimatePhysics count.
    bool active_is_fixed = false;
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
    ~Placeholder() override { begin_destroy(); }
    bool component = false;
    // A Behaviour's enabled state (m_Enabled in its data, then Behaviour.enabled's writes); -1 for an object that
    // isn't a Behaviour. Unity keeps it for engine components Radical doesn't model, and scripts read it back.
    int8_t enabled = -1;
    // Unity class id of the serialized object it stands for (0 when made at run time).
    SerializedClassIdSlot serialized_class_id{0};
};

// Interned GameObject tag table (index 0 is always "Untagged").
// Interned GameObject tag table (id 0 is always "Untagged"). Only set_tag / intern_tag inserts;
// lookup paths (CompareTag, TagHandle, FindGameObjectsWithTag) use non-inserting find_tag_id().
uint16_t intern_tag(const std::string& tag);
int32_t find_tag_id(const std::string& tag);
const std::string& tag_from_id(uint16_t id);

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
    uint16_t tag_id = 0;  // interned tag index (0 = "Untagged")
    // When it last became active in hierarchy (made active, or activated again): GameObject.Find returns the earliest,
    // as Unity's active-object list does.
    uint32_t activation_seq = next_activation_seq();

    const std::string& tag() const { return tag_from_id(tag_id); }
    void set_tag(const std::string& t) { tag_id = intern_tag(t); }

    bool active_self() const { return active_; }
    bool active_in_hierarchy() const { return active_in_hierarchy_; }
    void set_active_self(bool active);
    // Recomputes active_in_hierarchy_ from ancestors and propagates to descendants whose cached state changes
    // (or unconditionally when force_children is true, e.g. after out-of-order scene/clone wiring).
    void refresh_active_in_hierarchy(bool force_children = false);

    Transform* transform() const;
    void add_component(Component* c, bool refresh_active = true);

    static constexpr uint8_t kObserverSpriteRenderer = 1u << 0;
    static constexpr uint8_t kObserverAnimator = 1u << 1;
    static constexpr uint8_t kObserverCanvas = 1u << 2;
    static constexpr uint8_t kObserverUi = 1u << 3;
    static constexpr uint8_t kObserverSceneRenderer = 1u << 4;

    bool has_activity_observer() const { return activity_observer_mask_ != 0; }
    bool has_activity_observer(uint8_t mask) const { return (activity_observer_mask_ & mask) != 0; }
    void mark_ui_observed() { activity_observer_mask_ |= kObserverUi; }
    void apply_active_in_hierarchy(bool v);

private:
    void unlink_game_object();
    bool active_ = true;
    bool active_in_hierarchy_ = true;
    uint8_t activity_observer_mask_ = 0;
};

// Hooks notified when a GameObject with an observed component (SpriteRenderer, Animator) flips
// active_in_hierarchy(), or when an observed component is attached/unlinked/retired, or when an
// object is marked persistent_asset after attach (prefab finishing). Multiple observers may register.
using GameObjectActivityHook = void (*)(GameObject* go);
using ComponentAttachHook = void (*)(Component* c);
void add_game_object_activity_hook(GameObjectActivityHook hook);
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
size_t graveyard_size();
// Incremented each time flush_graveyard() actually frees retired objects; while unchanged, raw Object* pointers
// collected on the main thread remain valid memory (callers still check o->is_destroyed() / o->destroying).
uint64_t graveyard_flush_epoch() noexcept;
// Runs at the start of every flush that frees something, for holders that keep raw pointers across
// frames (the renderer's draw queue) to let go of destroyed objects first. One hook.
using GraveyardFlushHook = void (*)();
void set_graveyard_flush_hook(GraveyardFlushHook hook);

// Offset of Object::instance_id inside every native object.
int32_t instance_id_offset();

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
size_t live_object_count();
// Scoped snapshot of live objects whose class_id is id (protects object lifetime while held).
ObjectSnapshot objects_of_class_raw(ClassID id);
// The class ids that have live objects.
std::vector<ClassID> live_class_ids();
// Incremented whenever a ClassID enters or leaves the set of non-empty live classes.
uint64_t live_classes_generation() noexcept;
// Scoped snapshot of the live objects of these class ids, class by class (protects object lifetime while held).
ObjectSnapshot objects_of_classes(const std::vector<ClassID>& ids);
// A number that changes whenever an object of class id is registered or unregistered (made, destroyed or
// retired), so a cache built from objects_of_class_raw(id) can tell it is stale without taking a snapshot.
uint64_t class_generation(ClassID id);
// Incremental lifecycle batch for a class id (for ClassGroupCache in FindObjectsByType):
// - On the first call (or after an overflow of >4096 queued events), `full_reset` is true and `events` holds
//   {o, true} for every currently live object of `id`.
// - On subsequent calls, `events` holds chronological {o, true} (registered) and {o, false} (begin_destroy)
//   entries since the previous drain. Never dereference pointers from {o, false} entries!
// `snapshot` keeps all live objects alive while the caller updates its index; drop it before calling managed code.
// Draining is destructive, so each ClassID supports only a single reader (checked via `reader_tag` in debug builds).
struct ClassDeltaBatch {
    bool full_reset = false;
    uint64_t generation = 0;
    std::vector<std::pair<Object*, bool>> events;
    ObjectSnapshot snapshot;
};
ClassDeltaBatch drain_class_delta(ClassID id, const void* reader_tag = nullptr);
// Notify tracked class-delta caches when an already-registered object's managed_class changes.
void note_object_reclassified(Object* o) noexcept;
// Incremented whenever a GameObject's layer changes, so per-layer renderer caches can tell they are stale.
uint64_t layer_generation();
void bump_layer_generation();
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

// Generation-keyed cache over objects_of_class<T>(id), returning an immutable shared_ptr snapshot.
// Rebuilds only when class_generation(id) changes (an object of that class is made, destroyed, or retired).
// Callers keep the returned shared_ptr alive across their loop so re-entrant creation/destruction cannot
// invalidate the vector being iterated.
template <class T>
class ClassCache {
public:
    using Snapshot = std::shared_ptr<const std::vector<T*>>;

    explicit ClassCache(ClassID id) : id_(id) {}

    Snapshot get(bool* rebuilt = nullptr) { return get_impl(nullptr, nullptr, rebuilt); }

    template <class Compare>
    Snapshot get(Compare&& less, bool* rebuilt = nullptr) {
        return get_impl(nullptr, &less, rebuilt);
    }

    // Zero-refcount read-only view for tight main-thread queries that neither invoke managed callbacks nor
    // create/destroy objects while iterating.
    const std::vector<T*>& view(bool* rebuilt = nullptr) { return *view_impl(nullptr, nullptr, rebuilt); }

    template <class Compare>
    const std::vector<T*>& view(Compare&& less, bool* rebuilt = nullptr) {
        return *view_impl(nullptr, &less, rebuilt);
    }

    template <class Keep, class Compare>
    Snapshot get_filtered(Keep&& keep, Compare&& less, bool* rebuilt = nullptr) {
        return get_impl(&keep, &less, rebuilt);
    }

    uint64_t generation() const { return generation_; }

private:
    template <class KeepPtr, class ComparePtr>
    const Snapshot& view_impl(KeepPtr keep, ComparePtr less, bool* rebuilt) {
        const uint64_t gen = class_generation(id_);
        if (list_ && gen == generation_) {
            if (rebuilt) *rebuilt = false;
            return list_;
        }
        std::vector<T*> out = objects_of_class<T>(id_);
        if constexpr (!std::is_same_v<KeepPtr, std::nullptr_t>) {
            out.erase(std::remove_if(out.begin(), out.end(), [&](const T* o) { return !(*keep)(o); }), out.end());
        }
        if constexpr (!std::is_same_v<ComparePtr, std::nullptr_t>) {
            std::sort(out.begin(), out.end(), *less);
        }
        generation_ = gen;
        list_ = std::make_shared<const std::vector<T*>>(std::move(out));
        if (rebuilt) *rebuilt = true;
        return list_;
    }

    template <class KeepPtr, class ComparePtr>
    Snapshot get_impl(KeepPtr keep, ComparePtr less, bool* rebuilt) {
        return view_impl(keep, less, rebuilt);
    }

    ClassID id_;
    uint64_t generation_ = ~uint64_t(0);
    Snapshot list_;
};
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
Object* find_object(int32_t instance_id);
// Gives an object a new instance id (objects loaded from files get positive ones, like Unity's).
// Returns false without changing the object if another live object already owns instance_id.
bool set_instance_id(Object* o, int32_t instance_id);

// Treats a managed m_CachedPtr / _unity_self value as a native object. Returns null for
// zero and for pointers that are not live objects of ours.
Object* object_from_ptr(intptr_t ptr);

// Fast type-checked casts from Object* using ClassID where specialized (zero bytes added to Object),
// falling back to dynamic_cast<T*> for any unspecialized type. Debug builds assert exact agreement with RTTI.
template <class T>
struct ObjectCastTraits {
    static T* cast(Object* o) { return dynamic_cast<T*>(o); }
    static const T* cast(const Object* o) { return dynamic_cast<const T*>(o); }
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

inline bool class_is_component_base(ClassID id) {
    switch (id) {
        case ClassID::Object:
        case ClassID::GameObject:
        case ClassID::AnimationClip:
        case ClassID::AudioClip:
        case ClassID::AnimatorController:
        case ClassID::MonoScript:
        case ClassID::AnimatorOverrideController:
        case ClassID::TextAsset:
        case ClassID::Font:
        case ClassID::Material:
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::Mesh:
        case ClassID::Shader:
        case ClassID::RenderTexture:
        case ClassID::Sprite:
        case ClassID::PhysicsMaterial2D:
        case ClassID::RenderSettings:
        case ClassID::AudioMixer:
        case ClassID::AudioMixerGroup:
        case ClassID::AudioMixerSnapshot:
            return false;
        default:
            return true;
    }
}

inline bool class_is_transform_base(ClassID id) {
    return id == ClassID::Transform || id == ClassID::RectTransform;
}

inline bool class_is_behaviour_base(ClassID id) {
    switch (id) {
        case ClassID::Behaviour:
        case ClassID::Camera:
        case ClassID::AudioListener:
        case ClassID::AudioSource:
        case ClassID::Animator:
        case ClassID::MonoBehaviour:
        case ClassID::PlayableDirector:
        case ClassID::Grid:
        case ClassID::Tilemap:
        case ClassID::Canvas:
        case ClassID::CanvasGroup:
        case ClassID::CircleCollider2D:
        case ClassID::PolygonCollider2D:
        case ClassID::BoxCollider2D:
        case ClassID::CompositeCollider2D:
        case ClassID::EdgeCollider2D:
        case ClassID::CapsuleCollider2D:
        case ClassID::PlatformEffector2D:
        case ClassID::SpringJoint2D:
        case ClassID::Light:
        case ClassID::BoxCollider:
            return true;
        default:
            return false;
    }
}

RADICAL_OBJECT_CAST_PRED(Component, class_is_component_base);
RADICAL_OBJECT_CAST_PRED(Transform, class_is_transform_base);
RADICAL_OBJECT_CAST_CLASS_ID(RectTransform, ClassID::RectTransform);
RADICAL_OBJECT_CAST_PRED(Behaviour, class_is_behaviour_base);
RADICAL_OBJECT_CAST_CLASS_ID(Camera, ClassID::Camera);
RADICAL_OBJECT_CAST_CLASS_ID(MonoBehaviour, ClassID::MonoBehaviour);
RADICAL_OBJECT_CAST_CLASS_ID(PlayableDirector, ClassID::PlayableDirector);
RADICAL_OBJECT_CAST_CLASS_ID(AnimationClip, ClassID::AnimationClip);
template <>
struct ObjectCastTraits<RuntimeAnimatorController> {
    static bool matches(const Object* o) {
        return o->class_id == ClassID::AnimatorController || o->class_id == ClassID::AnimatorOverrideController;
    }
    static RuntimeAnimatorController* cast(Object* o) {
        return matches(o) ? static_cast<RuntimeAnimatorController*>(o) : nullptr;
    }
    static const RuntimeAnimatorController* cast(const Object* o) {
        return matches(o) ? static_cast<const RuntimeAnimatorController*>(o) : nullptr;
    }
};
RADICAL_OBJECT_CAST_CLASS_ID(Animator, ClassID::Animator);
RADICAL_OBJECT_CAST_CLASS_ID(GameObject, ClassID::GameObject);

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

// Native backing for UnityEngine.RectOffset (referenced via managed m_Ptr).
struct NativeRectOffset {
    int32_t left = 0;
    int32_t right = 0;
    int32_t top = 0;
    int32_t bottom = 0;
};
NativeRectOffset* create_rect_offset(int32_t left = 0, int32_t right = 0, int32_t top = 0, int32_t bottom = 0);
NativeRectOffset* rect_offset_from_ptr(intptr_t ptr);
void destroy_rect_offset(intptr_t ptr);

// Native backing for UnityEngine.AnimationCurve (referenced via managed m_Ptr).
struct NativeKeyframe {
    float time = 0.0f;
    float value = 0.0f;
    float in_tangent = 0.0f;
    float out_tangent = 0.0f;
    int32_t weighted_mode = 0;
    float in_weight = 0.0f;
    float out_weight = 0.0f;
};
static_assert(sizeof(NativeKeyframe) == 28, "UnityEngine.Keyframe layout");

// Lightweight reader-writer lock satisfying Lockable + SharedLockable.
// Used by NativeAnimationCurve so uncontended Evaluate() calls take a single atomic fetch_add/fetch_sub
// instead of a pthread/Vita lwmutex lock, while rare writers stay strictly exclusive.
// Under contention, spins a bounded number of iterations and then blocks on a striped wait table
// (untimed condition variable wait — safe under PS Vita's strict priority scheduler and avoids
// Vita's pthread_cond_timedwait clock mismatch).
struct SpinRwMutex {
    static constexpr uint32_t kWriter = 1u;
    static constexpr uint32_t kWaiters = 2u;
    static constexpr uint32_t kReaderUnit = 4u;

    std::atomic<uint32_t> state{0};  // bit 0: writer active; bit 1: waiters parked; bits 2..31: active reader count

    void lock() {
        uint32_t expected = 0;
        if (state.compare_exchange_strong(expected, kWriter, std::memory_order_acquire, std::memory_order_relaxed))
            return;
        lock_slow();
    }
    bool try_lock() {
        uint32_t expected = state.load(std::memory_order_relaxed);
        while ((expected & ~kWaiters) == 0u) {
            if (state.compare_exchange_weak(expected, expected | kWriter, std::memory_order_acquire,
                                            std::memory_order_relaxed))
                return true;
        }
        return false;
    }
    void unlock() {
        const uint32_t prev = state.fetch_sub(kWriter, std::memory_order_release);
        if ((prev & kWaiters) != 0u) wake_waiters();
    }

    void lock_shared() {
        const uint32_t prev = state.fetch_add(kReaderUnit, std::memory_order_acquire);
        if ((prev & kWriter) == 0u) return;
        lock_shared_slow();
    }
    void unlock_shared() {
        const uint32_t prev = state.fetch_sub(kReaderUnit, std::memory_order_release);
        if ((prev & ~kWriter) == (kReaderUnit | kWaiters)) wake_waiters();
    }

private:
    void lock_slow() noexcept;
    void lock_shared_slow() noexcept;
    void wake_waiters() noexcept;
};

struct NativeAnimationCurve {
    using Mutex = SpinRwMutex;
    // Unity marks AnimationCurve bindings thread-safe; guard writes with `mutex` (exclusive) and
    // reads with `mutex.lock_shared()` or exclusive `mutex`.
    mutable Mutex mutex;
    std::vector<NativeKeyframe> keys;
    int32_t pre_wrap_mode = 8;   // UnityEngine.WrapMode.ClampForever
    int32_t post_wrap_mode = 8;  // UnityEngine.WrapMode.ClampForever
    int32_t rotation_order = 4;
    std::atomic<bool> alive{true};

    NativeAnimationCurve() = default;
    NativeAnimationCurve(const NativeAnimationCurve&) = delete;
    NativeAnimationCurve& operator=(const NativeAnimationCurve&) = delete;

    float evaluate(float time) const;
    float evaluate_unlocked(float time) const;
    int32_t add_key(const NativeKeyframe& key);
    int32_t add_key_locked(const NativeKeyframe& key);
};
NativeAnimationCurve* create_animation_curve(const NativeKeyframe* keys = nullptr, size_t count = 0,
                                             int32_t pre_wrap = 8, int32_t post_wrap = 8, int32_t rot_order = 4);
std::shared_ptr<NativeAnimationCurve> acquire_animation_curve(intptr_t ptr);
float evaluate_animation_curve(intptr_t ptr, float time);
NativeAnimationCurve* animation_curve_from_ptr(intptr_t ptr);
void destroy_animation_curve(intptr_t ptr);

// TEST-ONLY (tests/core/object_test.cpp): suppresses the debug assert for destroying an Object while holding
// an ObjectSnapshot so the AB-BA deadlock-avoidance test can run in Debug builds.
void set_allow_destroy_under_snapshot_for_test(bool allow);

}  // namespace radical

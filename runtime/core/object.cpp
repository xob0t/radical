#include "core/object.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "core/log.h"
#include "core/profile.h"

namespace radical {

namespace {

// The object tables, protected by g_objects_mutex (icalls and stub placeholders can run on worker threads).
// Every fresh slot n gets the run-time instance id -(n + 1), which finds g_slots[n] directly without a map
// entry. Destroyed slots are pushed to g_free_slots and reused; objects placed in reused slots receive unique
// negative ids from g_next_recycled_id and are indexed in g_moved alongside persistent ids from set_instance_id.
// g_live answers "is this pointer a live object" for m_CachedPtr values; g_classes lists each class's live
// objects with O(1) swap-and-pop removal via Object::class_index.
std::mutex g_objects_mutex;
std::condition_variable g_snapshot_cv;
size_t g_active_snapshots = 0;
size_t g_blocked_snapshots = 0;  // snapshots held by threads currently blocked inside begin_destroy()
size_t g_destroy_waiters = 0;
thread_local size_t t_snapshot_depth = 0;
std::atomic<bool> g_allow_destroy_under_snapshot_for_test{false};
std::vector<Object*> g_slots;
std::vector<uint32_t> g_free_slots;
size_t g_live_count = 0;
uint32_t g_next_creation = 0;
int32_t g_next_recycled_id = -0x40000000;
std::unordered_map<int32_t, Object*> g_moved;
std::unordered_map<int32_t, std::vector<Object*>> g_classes;

// Open addressing (linear probing, backward-shift deletion) over object pointers.
struct PointerSet {
    std::vector<const Object*> slots;
    size_t used = 0;
    static size_t hash(const Object* p) {
        uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(p)) >> 3;
        x *= 0x9E3779B97F4A7C15ull;
        return size_t(x ^ (x >> 29));
    }
    size_t mask() const { return slots.size() - 1; }
    void insert(const Object* p) {
        if ((used + 1) * 2 > slots.size()) {
            std::vector<const Object*> grown(slots.empty() ? 1024 : slots.size() * 2, nullptr);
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
        size_t i = hash(p) & mask();
        while (slots[i]) i = (i + 1) & mask();
        slots[i] = p;
    }
    bool contains(const Object* p) const {
        if (slots.empty()) return false;
        for (size_t i = hash(p) & mask(); slots[i]; i = (i + 1) & mask())
            if (slots[i] == p) return true;
        return false;
    }
    void erase(const Object* p) {
        if (slots.empty()) return;
        size_t i = hash(p) & mask();
        while (slots[i] && slots[i] != p) i = (i + 1) & mask();
        if (!slots[i]) return;
        for (size_t j = (i + 1) & mask(); slots[j]; j = (j + 1) & mask()) {
            size_t home = hash(slots[j]) & mask();
            if (((j - home) & mask()) >= ((j - i) & mask())) {
                slots[i] = slots[j];
                i = j;
            }
        }
        slots[i] = nullptr;
        used--;
    }
};
PointerSet g_live;
std::atomic<uint64_t> g_destroy_epoch{0};
struct LiveCache {
    Object* ptrs[4] = {};
    uint8_t next = 0;
    uint64_t epoch = ~uint64_t(0);
};
thread_local LiveCache t_live_cache;

void cache_live_object(Object* o, uint64_t epoch) {
    if (t_live_cache.epoch != epoch) {
        t_live_cache.ptrs[0] = o;
        t_live_cache.ptrs[1] = t_live_cache.ptrs[2] = t_live_cache.ptrs[3] = nullptr;
        t_live_cache.next = 1;
        t_live_cache.epoch = epoch;
        return;
    }
    for (Object* p : t_live_cache.ptrs)
        if (p == o) return;
    t_live_cache.ptrs[t_live_cache.next] = o;
    t_live_cache.next = uint8_t((t_live_cache.next + 1) & 3u);
}

std::atomic<ObjectDestroyHook> g_destroy_hook{nullptr};

// Graveyard: logically destroyed Objects wait here until a safe point (frame boundary or top-level
// scene load/unload) so raw Object* pointers held across managed callbacks remain valid to check
// `is_destroyed()` without use-after-free.
std::mutex g_graveyard_mutex;
std::vector<Object*> g_graveyard;
std::atomic<size_t> g_graveyard_count{0};
std::atomic<GraveyardFlushHook> g_graveyard_flush_hook{nullptr};

int32_t slot_id(uint32_t s) { return -int32_t(s) - 1; }

// Under g_objects_mutex.
Object* find_object_locked(int32_t instance_id) {
    if (instance_id < 0) {
        size_t n = size_t(-int64_t(instance_id) - 1);
        if (n < g_slots.size() && g_slots[n] && g_slots[n]->instance_id == instance_id) return g_slots[n];
    }
    auto it = g_moved.find(instance_id);
    return it == g_moved.end() ? nullptr : it->second;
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
        case ClassID::AnimationClip: return "AnimationClip";
        case ClassID::AudioListener: return "AudioListener";
        case ClassID::AudioSource: return "AudioSource";
        case ClassID::AudioClip: return "AudioClip";
        case ClassID::AnimatorController: return "AnimatorController";
        case ClassID::Animator: return "Animator";
        case ClassID::MonoBehaviour: return "MonoBehaviour";
        case ClassID::MonoScript: return "MonoScript";
        case ClassID::AnimatorOverrideController: return "AnimatorOverrideController";
        case ClassID::RectTransform: return "RectTransform";
        case ClassID::PlayableDirector: return "PlayableDirector";
        case ClassID::TextAsset: return "TextAsset";
        case ClassID::Material: return "Material";
        case ClassID::MeshRenderer: return "MeshRenderer";
        case ClassID::Renderer: return "Renderer";
        case ClassID::Texture: return "Texture";
        case ClassID::Texture2D: return "Texture2D";
        case ClassID::MeshFilter: return "MeshFilter";
        case ClassID::Mesh: return "Mesh";
        case ClassID::Shader: return "Shader";
        case ClassID::RenderTexture: return "RenderTexture";
        case ClassID::SpriteRenderer: return "SpriteRenderer";
        case ClassID::Sprite: return "Sprite";
        case ClassID::CanvasRenderer: return "CanvasRenderer";
        case ClassID::Canvas: return "Canvas";
        case ClassID::CanvasGroup: return "CanvasGroup";
        case ClassID::SpriteMask: return "SpriteMask";
        case ClassID::Placeholder: return "Placeholder";
    }
    return "?";
}

Object::Object(ClassID id, DeferRegister) : class_id(id), deferred_register_(true) {}

Object::Object(ClassID id) : class_id(id) { register_object(); }

void Object::register_object() {
    if (registered_.load(std::memory_order_acquire)) return;
    // Unity hands out positive ids to objects loaded from files and negative ones to objects
    // made at run time. Ours are all made at run time.
    std::lock_guard<std::mutex> lock(g_objects_mutex);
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
            if (inserted_moved) g_moved.erase(self->instance_id);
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

    uint32_t new_slot = 0;
    int32_t new_id = 0;
    bool take_free = false;
    bool need_moved = false;
    if (!g_free_slots.empty()) {
        new_slot = g_free_slots.back();
        take_free = true;
        // A recycled slot gets a fresh negative id so a stale id from the previous occupant never resolves here.
        do {
            new_id = g_next_recycled_id--;
        } while (find_object_locked(new_id) != nullptr);
        need_moved = true;
    } else {
        new_slot = uint32_t(g_slots.size());
        new_id = slot_id(new_slot);
        // If set_instance_id previously placed another object at this id, give this one a unique recycled id.
        if (g_moved.count(new_id)) {
            do {
                new_id = g_next_recycled_id--;
            } while (find_object_locked(new_id) != nullptr);
            need_moved = true;
        }
    }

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
        g_moved.emplace(instance_id, this);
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
    creation = g_next_creation++;
    class_index = uint32_t(cv.size());
    cv.push_back(this);
    g_live_count++;
    registered_.store(true, std::memory_order_release);
    committed = true;
    cache_live_object(this, g_destroy_epoch.load(std::memory_order_relaxed));
}

void set_object_destroy_hook(ObjectDestroyHook hook) { g_destroy_hook.store(hook, std::memory_order_release); }

void set_allow_destroy_under_snapshot_for_test(bool allow) {
    g_allow_destroy_under_snapshot_for_test.store(allow, std::memory_order_release);
}

void Object::begin_destroy() {
    if (!registered_.exchange(false, std::memory_order_acq_rel)) return;
    if (profile::main_thread_set() && !profile::on_main()) {
        static std::atomic<bool> warned_off_main{false};
        if (!warned_off_main.exchange(true, std::memory_order_relaxed))
            RWARN("object", "Object::begin_destroy() called off the main thread (%s %d)", class_id_name(class_id),
                  instance_id);
    }
    if (t_snapshot_depth > 0) {
        // Contract: a thread holding an ObjectSnapshot must not destroy Objects (risk of AB-BA wait with
        // another thread doing the same). Debug builds assert; release builds warn once and avoid AB-BA hang.
        static std::atomic<bool> warned_snap{false};
        if (!warned_snap.exchange(true, std::memory_order_relaxed))
            RWARN("object", "Object::begin_destroy() called while holding an ObjectSnapshot (%s %d)",
                  class_id_name(class_id), instance_id);
        assert((g_allow_destroy_under_snapshot_for_test.load(std::memory_order_acquire) || t_snapshot_depth == 0) &&
               "must not destroy an Object while holding an ObjectSnapshot");
    }
    {
        std::unique_lock<std::mutex> lock(g_objects_mutex);
        if (slot < g_slots.size() && g_slots[slot] == this) {
            g_slots[slot] = nullptr;
            try {
                g_free_slots.push_back(slot);
            } catch (...) {
            }
        }
        g_live_count--;
        if (instance_id != slot_id(slot)) {
            auto it = g_moved.find(instance_id);
            if (it != g_moved.end() && it->second == this) g_moved.erase(it);
        }
        g_live.erase(this);
        g_destroy_epoch.fetch_add(1, std::memory_order_release);
        std::vector<Object*>& c = g_classes[int32_t(class_id)];
        const uint32_t idx = class_index;
        if (idx < c.size() && c[idx] == this) {
            Object* last = c.back();
            c[idx] = last;
            last->class_index = idx;
            c.pop_back();
        }
        // Defer member teardown and wrapper release while any other thread holds an ObjectSnapshot.
        // Normal destroyers (t_snapshot_depth == 0) wait until every snapshot on every other thread finishes.
        // If a thread violates the contract and destroys while holding a snapshot (t_snapshot_depth > 0),
        // exclude snapshots held by blocked destroyers so two such threads cannot AB-BA deadlock while still
        // waiting for any unblocked snapshot reader.
        if (t_snapshot_depth == 0) {
            if (g_active_snapshots > 0) {
                g_destroy_waiters++;
                while (g_active_snapshots > 0) g_snapshot_cv.wait(lock);
                g_destroy_waiters--;
            }
        } else if (g_active_snapshots > t_snapshot_depth + g_blocked_snapshots) {
            g_blocked_snapshots += t_snapshot_depth;
            g_destroy_waiters++;
            g_snapshot_cv.notify_all();
            while (g_active_snapshots > g_blocked_snapshots) g_snapshot_cv.wait(lock);
            g_destroy_waiters--;
            g_blocked_snapshots -= t_snapshot_depth;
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
        case ClassID::Animator:
        case ClassID::RectTransform:
        case ClassID::PlayableDirector:
        case ClassID::Renderer:
        case ClassID::MeshRenderer:
        case ClassID::MeshFilter:
        case ClassID::SpriteRenderer:
        case ClassID::CanvasRenderer:
        case ClassID::Canvas:
        case ClassID::CanvasGroup:
        case ClassID::SpriteMask:
            return true;
        case ClassID::Placeholder:
            return static_cast<const Placeholder*>(this)->component;
        case ClassID::Object:
        case ClassID::GameObject:
        case ClassID::AnimationClip:
        case ClassID::AnimatorController:
        case ClassID::AnimatorOverrideController:
        case ClassID::TextAsset:
        case ClassID::AudioClip:
        case ClassID::MonoScript:
        case ClassID::Material:
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::Mesh:
        case ClassID::Shader:
        case ClassID::RenderTexture:
        case ClassID::Sprite:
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
        std::lock_guard<std::mutex> lock(g_graveyard_mutex);
        g_graveyard.push_back(o);
        g_graveyard_count.store(g_graveyard.size(), std::memory_order_release);
    }
}

void set_graveyard_flush_hook(GraveyardFlushHook hook) {
    g_graveyard_flush_hook.store(hook, std::memory_order_release);
}

void flush_graveyard() {
    if (g_graveyard_count.load(std::memory_order_acquire) == 0) return;
    if (GraveyardFlushHook hook = g_graveyard_flush_hook.load(std::memory_order_acquire)) hook();
    for (;;) {
        std::vector<Object*> dead;
        {
            std::lock_guard<std::mutex> lock(g_graveyard_mutex);
            if (g_graveyard.empty()) {
                g_graveyard_count.store(0, std::memory_order_release);
                break;
            }
            dead.swap(g_graveyard);
            g_graveyard_count.store(0, std::memory_order_release);
        }
        for (Object* o : dead) delete o;
    }
}

size_t graveyard_size() { return g_graveyard_count.load(std::memory_order_acquire); }

void Component::unlink_component() {
    if (game_object) {
        auto& comps = game_object->components;
        comps.erase(std::remove(comps.begin(), comps.end(), this), comps.end());
        game_object = nullptr;
    }
}

void Component::on_retire() { unlink_component(); }

Component::~Component() {
    begin_destroy();
    if (!retired_) unlink_component();
}

void Transform::unlink_transform() {
    if (parent) {
        auto& kids = parent->children;
        kids.erase(std::remove(kids.begin(), kids.end(), this), kids.end());
        parent = nullptr;
    }
    for (Transform* child : children) {
        if (child && child->parent == this) child->parent = nullptr;
    }
    children.clear();
}

void Transform::on_retire() {
    unlink_transform();
    Component::on_retire();
}

Transform::~Transform() {
    begin_destroy();
    if (!retired_) unlink_transform();
}

void GameObject::unlink_game_object() {
    // Unlink without deleting components: components may be owned independently (e.g. AssetDatabase cache).
    for (Component* c : components) {
        if (c && c->game_object == this) c->game_object = nullptr;
    }
    components.clear();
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

void Animator::set_avatar(Object* o) { avatar_id = (o && !o->destroyed) ? o->instance_id : 0; }

namespace {

void detach_animation_clip(AnimationClip* clip) {
    for (ClassID cid : {ClassID::AnimatorController, ClassID::AnimatorOverrideController}) {
        for (Object* o : objects_of_class_raw(cid)) {
            auto* ctrl = static_cast<RuntimeAnimatorController*>(o);
            for (AnimationClip*& c : ctrl->clips)
                if (c == clip) c = nullptr;
            ctrl->overrides.erase(std::remove_if(ctrl->overrides.begin(), ctrl->overrides.end(),
                                                 [clip](const auto& p) { return p.first == clip || p.second == clip; }),
                                  ctrl->overrides.end());
        }
    }
}

void detach_animator_controller(RuntimeAnimatorController* ctrl) {
    for (Object* o : objects_of_class_raw(ClassID::Animator)) {
        auto* a = static_cast<Animator*>(o);
        if (a->controller == ctrl) a->controller = nullptr;
    }
    for (Object* o : objects_of_class_raw(ClassID::AnimatorOverrideController)) {
        auto* ov = static_cast<RuntimeAnimatorController*>(o);
        if (ov->base_controller == ctrl) ov->base_controller = nullptr;
    }
}

}  // namespace

void AnimationClip::on_retire() { detach_animation_clip(this); }

AnimationClip::~AnimationClip() {
    begin_destroy();
    if (!retired_) detach_animation_clip(this);
}

void RuntimeAnimatorController::on_retire() { detach_animator_controller(this); }

RuntimeAnimatorController::~RuntimeAnimatorController() {
    begin_destroy();
    if (!retired_) detach_animator_controller(this);
}

Transform* GameObject::transform() const {
    return components.empty() ? nullptr : dynamic_cast<Transform*>(components[0]);
}

void GameObject::add_component(Component* c) {
    if (!c || c->game_object == this) return;
    if (c->game_object) {
        auto& old = c->game_object->components;
        old.erase(std::remove(old.begin(), old.end(), c), old.end());
    }
    c->game_object = this;
    if (c->name.empty()) c->name = name;
    components.push_back(c);
}

Vector3 Transform::position() const {
    Vector3 p = effective_local_position();
    for (const Transform* t = parent; t; t = t->parent) {
        p = {p.x * t->local_scale.x, p.y * t->local_scale.y, p.z * t->local_scale.z};
        p = rotate(t->local_rotation, p);
        Vector3 lp = t->effective_local_position();
        p = {p.x + lp.x, p.y + lp.y, p.z + lp.z};
    }
    return p;
}

static Quaternion quat_normalize(const Quaternion& q) {
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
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

// World -> local of `t` for a direction (rotation and scale only). Root first, no allocation.
static Vector3 inverse_transform_vector(const Transform* t, Vector3 v) {
    if (!t) return v;
    if (t->parent) v = inverse_transform_vector(t->parent, v);
    return divide_scale(rotate(quat_inverse(t->local_rotation), v), t->local_scale);
}

// World -> local of `t` for a point. Root first, no allocation.
static Vector3 inverse_transform_point_impl(const Transform* t, Vector3 p) {
    if (!t) return p;
    if (t->parent) p = inverse_transform_point_impl(t->parent, p);
    Vector3 lp = t->effective_local_position();
    p = {p.x - lp.x, p.y - lp.y, p.z - lp.z};
    return divide_scale(rotate(quat_inverse(t->local_rotation), p), t->local_scale);
}

Vector3 Transform::transform_point(const Vector3& local_p) const {
    Vector3 p = local_p;
    for (const Transform* t = this; t; t = t->parent) {
        p = {p.x * t->local_scale.x, p.y * t->local_scale.y, p.z * t->local_scale.z};
        p = rotate(t->local_rotation, p);
        Vector3 lp = t->effective_local_position();
        p = {p.x + lp.x, p.y + lp.y, p.z + lp.z};
    }
    return p;
}

Vector3 Transform::inverse_transform_point(const Vector3& world_p) const {
    return inverse_transform_point_impl(this, world_p);
}

Vector3 Transform::transform_vector(const Vector3& local_v) const {
    Vector3 v = local_v;
    for (const Transform* t = this; t; t = t->parent) {
        v = {v.x * t->local_scale.x, v.y * t->local_scale.y, v.z * t->local_scale.z};
        v = rotate(t->local_rotation, v);
    }
    return v;
}

Vector3 Transform::inverse_transform_vector(const Vector3& world_v) const {
    return ::radical::inverse_transform_vector(this, world_v);
}

Vector3 Transform::transform_direction(const Vector3& local_d) const {
    return rotate(rotation(), local_d);
}

Vector3 Transform::inverse_transform_direction(const Vector3& world_d) const {
    return rotate(quat_inverse(rotation()), world_d);
}

void Transform::set_position(const Vector3& world_pos) {
    set_local_position(parent ? inverse_transform_point_impl(parent, world_pos) : world_pos);
}

Quaternion Transform::rotation() const {
    Quaternion q = local_rotation;
    for (const Transform* t = parent; t; t = t->parent) q = t->local_rotation * q;
    return q;
}

void Transform::set_rotation(const Quaternion& world_rot) {
    if (!parent) {
        local_rotation = world_rot;
        return;
    }
    local_rotation = quat_inverse(parent->rotation()) * world_rot;
}

Vector3 Transform::lossy_scale() const {
    if (!parent) return local_scale;
    const Quaternion inv_rot = quat_inverse(rotation());
    const Vector3 cx = rotate(inv_rot, transform_vector({1.0f, 0.0f, 0.0f}));
    const Vector3 cy = rotate(inv_rot, transform_vector({0.0f, 1.0f, 0.0f}));
    const Vector3 cz = rotate(inv_rot, transform_vector({0.0f, 0.0f, 1.0f}));
    return {cx.x, cy.y, cz.z};
}

void Transform::set_parent(Transform* new_parent, bool world_position_stays) {
    if (new_parent == this || parent == new_parent) return;
    if (new_parent && new_parent->is_child_of(this)) return;  // prevent cycle
    Vector3 world_pos{};
    Quaternion world_rot{0.0f, 0.0f, 0.0f, 1.0f};
    Vector3 world_x{}, world_y{}, world_z{};
    if (world_position_stays) {
        world_pos = position();
        world_rot = rotation();
        world_x = transform_vector({1.0f, 0.0f, 0.0f});
        world_y = transform_vector({0.0f, 1.0f, 0.0f});
        world_z = transform_vector({0.0f, 0.0f, 1.0f});
    }
    if (parent) {
        auto& kids = parent->children;
        kids.erase(std::remove(kids.begin(), kids.end(), this), kids.end());
    }
    parent = new_parent;
    if (parent) {
        parent->children.push_back(this);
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
    if (world_position_stays) {
        set_position(world_pos);
        set_rotation(world_rot);
        // Extract local scale along the new local axes from parent^-1 * childWorldRotScale, matching Unity.
        const Quaternion inv_local_rot = quat_inverse(local_rotation);
        const Vector3 lx = rotate(inv_local_rot, parent ? parent->inverse_transform_vector(world_x) : world_x);
        const Vector3 ly = rotate(inv_local_rot, parent ? parent->inverse_transform_vector(world_y) : world_y);
        const Vector3 lz = rotate(inv_local_rot, parent ? parent->inverse_transform_vector(world_z) : world_z);
        local_scale = {lx.x, ly.y, lz.z};
    }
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
    if (const auto* prt = dynamic_cast<const RectTransform*>(parent)) {
        Rect pr = prt->rect();
        width += (anchor_max.x - anchor_min.x) * pr.width;
        height += (anchor_max.y - anchor_min.y) * pr.height;
    }
    return {-pivot.x * width, -pivot.y * height, width, height};
}

Vector2 RectTransform::anchor_pivot_in_parent() const {
    if (const auto* prt = dynamic_cast<const RectTransform*>(parent)) {
        Rect pr = prt->rect();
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
    local_position = lp;
    Vector2 ap = anchor_pivot_in_parent();
    anchored_position = {lp.x - ap.x, lp.y - ap.y};
}

int32_t instance_id_offset() {
    // Object is not standard-layout (it has a vtable), but GCC and Clang define offsetof for
    // it the obvious way, and every native object starts with the Object base.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
    return static_cast<int32_t>(offsetof(Object, instance_id));
#pragma GCC diagnostic pop
}

ObjectSnapshot::ObjectSnapshot(std::vector<Object*>&& objects, bool active) noexcept
    : objects_(std::move(objects)), owner_(std::this_thread::get_id()), active_(active) {}

ObjectSnapshot::~ObjectSnapshot() {
    if (!active_) return;
    assert(owner_ == std::this_thread::get_id() && "ObjectSnapshot must be destroyed on the thread that created it");
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    t_snapshot_depth--;
    g_active_snapshots--;
    if (g_destroy_waiters > 0) g_snapshot_cv.notify_all();
}

ObjectSnapshot all_objects() {
    std::vector<Object*> out;
    {
        std::lock_guard<std::mutex> lock(g_objects_mutex);
        out.reserve(g_live_count);
        for (Object* o : g_slots)
            if (o) out.push_back(o);
        // Increment only after allocations succeed so bad_alloc cannot leak g_active_snapshots.
        g_active_snapshots++;
        t_snapshot_depth++;
    }
    return ObjectSnapshot(std::move(out), true);
}

size_t live_object_count() {
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    return g_live_count;
}

ObjectSnapshot objects_of_class_raw(ClassID id) {
    std::vector<Object*> out;
    {
        std::lock_guard<std::mutex> lock(g_objects_mutex);
        auto it = g_classes.find(int32_t(id));
        if (it != g_classes.end()) out = it->second;
        // Increment only after allocations succeed so bad_alloc cannot leak g_active_snapshots.
        g_active_snapshots++;
        t_snapshot_depth++;
    }
    return ObjectSnapshot(std::move(out), true);
}

HeapBytes object_table_bytes() {
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    HeapBytes h;
    h.add(g_slots.capacity() * sizeof(Object*));
    h.add(g_free_slots.capacity() * sizeof(uint32_t));
    h.add(g_live.slots.capacity() * sizeof(Object*));
    for (auto& c : g_classes) h.add(c.second.capacity() * sizeof(Object*));
    // libstdc++'s unordered_map: one node per entry (next pointer and the pair; the hash of an
    // int isn't cached) and one bucket array.
    for (size_t i = 0; i < g_moved.size(); i++) h.add(sizeof(void*) + sizeof(std::pair<const int32_t, Object*>));
    h.add(g_moved.bucket_count() * sizeof(void*));
    return h;
}

Object* find_object(int32_t instance_id) {
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    return find_object_locked(instance_id);
}

bool set_instance_id(Object* o, int32_t instance_id) {
    if (!o) return false;
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    if (o->instance_id == instance_id) return true;
    if (Object* existing = find_object_locked(instance_id); existing && existing != o) {
        RWARN("object", "set_instance_id(%d): id already in use by %s", instance_id,
              class_id_name(existing->class_id));
        return false;
    }
    if (o->instance_id != slot_id(o->slot)) {
        auto it = g_moved.find(o->instance_id);
        if (it != g_moved.end() && it->second == o) g_moved.erase(it);
    }
    o->instance_id = instance_id;
    if (instance_id != slot_id(o->slot)) g_moved[instance_id] = o;
    return true;
}

Object* object_from_ptr(intptr_t ptr) {
    if (!ptr) return nullptr;
    Object* o = reinterpret_cast<Object*>(ptr);
    const uint64_t ep = g_destroy_epoch.load(std::memory_order_acquire);
    if (t_live_cache.epoch == ep &&
        (t_live_cache.ptrs[0] == o || t_live_cache.ptrs[1] == o || t_live_cache.ptrs[2] == o ||
         t_live_cache.ptrs[3] == o))
        return o;
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    if (!g_live.contains(o)) return nullptr;
    cache_live_object(o, g_destroy_epoch.load(std::memory_order_relaxed));
    return o;
}

const std::vector<RuntimeAnimatorController::Layer>& RuntimeAnimatorController::effective_layers() const {
    if (base_controller && object_from_ptr(reinterpret_cast<intptr_t>(base_controller)))
        return base_controller->effective_layers();
    return layers;
}

AnimationClip* RuntimeAnimatorController::resolve_clip(uint32_t clip_index) const {
    AnimationClip* clip = nullptr;
    if (base_controller && object_from_ptr(reinterpret_cast<intptr_t>(base_controller))) {
        clip = base_controller->resolve_clip(clip_index);
    } else if (clip_index < clips.size()) {
        clip = clips[clip_index];
    }
    if (clip) {
        for (const auto& ov : overrides) {
            if (ov.first == clip && ov.second) {
                clip = ov.second;
                break;
            }
        }
    }
    return (clip && object_from_ptr(reinterpret_cast<intptr_t>(clip))) ? clip : nullptr;
}

void Animator::ensure_initialized() {
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return;
    const auto& ls = controller->effective_layers();
    if (layer_states.size() < ls.size()) {
        size_t old = layer_states.size();
        layer_states.resize(ls.size());
        for (size_t i = old; i < ls.size(); i++) {
            if (!ls[i].states.empty()) {
                uint32_t def = ls[i].default_state_index < ls[i].states.size() ? ls[i].default_state_index : 0;
                layer_states[i].state_index = int32_t(def);
                layer_states[i].state_hash = ls[i].states[def].name_hash;
                layer_states[i].normalized_time = 0.0f;
            }
        }
    }
}

bool Animator::has_state(int32_t layer, int32_t state_hash) const {
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return false;
    const auto& ls = controller->effective_layers();
    if (layer < 0 || size_t(layer) >= ls.size()) return false;
    const uint32_t h = uint32_t(state_hash);
    for (const auto& st : ls[size_t(layer)].states) {
        if (st.name_hash == h || st.path_hash == h || st.full_path_hash == h) return true;
    }
    return false;
}

void Animator::play(int32_t state_hash, int32_t layer, float normalized_time) {
    ensure_initialized();
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return;
    const auto& ls = controller->effective_layers();
    if (ls.empty()) return;
    const uint32_t h = uint32_t(state_hash);
    int32_t target_layer = layer;
    int32_t found_state = -1;
    auto search_layer = [&](int32_t li) -> int32_t {
        if (li < 0 || size_t(li) >= ls.size()) return -1;
        const auto& states = ls[size_t(li)].states;
        for (size_t i = 0; i < states.size(); i++) {
            if (states[i].name_hash == h || states[i].path_hash == h || states[i].full_path_hash == h)
                return int32_t(i);
        }
        return -1;
    };
    if (target_layer < 0) {
        for (size_t li = 0; li < ls.size(); li++) {
            found_state = search_layer(int32_t(li));
            if (found_state >= 0) {
                target_layer = int32_t(li);
                break;
            }
        }
        if (target_layer < 0) target_layer = 0;
    } else if (size_t(target_layer) < ls.size()) {
        found_state = search_layer(target_layer);
    }
    if (target_layer < 0 || size_t(target_layer) >= layer_states.size()) return;
    auto& st = layer_states[size_t(target_layer)];
    const bool finite_nt = std::isfinite(normalized_time);
    st.transition_duration = 0.0f;
    st.transition_time = 0.0f;
    st.next_state_index = -1;
    st.next_state_hash = 0;
    st.next_normalized_time = 0.0f;
    if (found_state >= 0) {
        if (st.state_index != found_state || finite_nt) {
            st.state_index = found_state;
            st.state_hash = h;
            st.normalized_time = finite_nt ? normalized_time : 0.0f;
        }
    } else if (h != 0) {
        st.state_hash = h;
        if (finite_nt) st.normalized_time = normalized_time;
    }
}

void Animator::cross_fade_in_fixed_time(int32_t state_hash, float fixed_transition_duration, int32_t layer,
                                        float fixed_time_offset, float normalized_transition_time) {
    ensure_initialized();
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return;
    const auto& ls = controller->effective_layers();
    if (ls.empty()) return;
    const uint32_t h = uint32_t(state_hash);
    int32_t target_layer = layer;
    int32_t found_state = -1;
    auto search_layer = [&](int32_t li) -> int32_t {
        if (li < 0 || size_t(li) >= ls.size()) return -1;
        const auto& states = ls[size_t(li)].states;
        for (size_t i = 0; i < states.size(); i++) {
            if (states[i].name_hash == h || states[i].path_hash == h || states[i].full_path_hash == h)
                return int32_t(i);
        }
        return -1;
    };
    if (target_layer < 0) {
        for (size_t li = 0; li < ls.size(); li++) {
            found_state = search_layer(int32_t(li));
            if (found_state >= 0) {
                target_layer = int32_t(li);
                break;
            }
        }
        if (target_layer < 0) target_layer = 0;
    } else if (size_t(target_layer) < ls.size()) {
        found_state = search_layer(target_layer);
    }
    if (target_layer < 0 || size_t(target_layer) >= layer_states.size()) return;
    auto& st = layer_states[size_t(target_layer)];

    float norm_offset = 0.0f;
    if (std::isfinite(fixed_time_offset) && fixed_time_offset != 0.0f) {
        float clip_len = 1.0f;
        if (found_state >= 0 && size_t(found_state) < ls[size_t(target_layer)].states.size()) {
            const auto& dst = ls[size_t(target_layer)].states[size_t(found_state)];
            if (AnimationClip* clip = controller->resolve_clip(dst.clip_index); clip && clip->length > 0.0f)
                clip_len = clip->length;
        }
        norm_offset = fixed_time_offset / clip_len;
    }

    const float dur =
        (std::isfinite(fixed_transition_duration) && fixed_transition_duration > 0.0f) ? fixed_transition_duration : 0.0f;
    const float prog =
        std::isfinite(normalized_transition_time) ? std::clamp(normalized_transition_time, 0.0f, 1.0f) : 0.0f;

    if (dur > 0.0f && prog < 1.0f && found_state >= 0) {
        st.next_state_index = found_state;
        st.next_state_hash = h;
        st.next_normalized_time = norm_offset;
        st.transition_duration = dur;
        st.transition_time = dur * prog;
    } else {
        st.transition_duration = 0.0f;
        st.transition_time = 0.0f;
        st.next_state_index = -1;
        st.next_state_hash = 0;
        st.next_normalized_time = 0.0f;
        if (found_state >= 0) {
            st.state_index = found_state;
            st.state_hash = h;
            st.normalized_time = norm_offset;
        } else if (h != 0) {
            st.state_hash = h;
            st.normalized_time = norm_offset;
        }
    }
}

void Animator::advance(float dt, float unscaled_dt) {
    ensure_initialized();
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return;
    const auto& ls = controller->effective_layers();
    const float step = (update_mode == 2) ? unscaled_dt : dt;
    if (step <= 0.0f || speed == 0.0f) return;
    for (size_t li = 0; li < layer_states.size() && li < ls.size(); li++) {
        auto& lst = layer_states[li];
        auto advance_state = [&](int32_t idx, float& norm_time) {
            if (idx < 0 || size_t(idx) >= ls[li].states.size()) return;
            const auto& st = ls[li].states[size_t(idx)];
            AnimationClip* clip = controller->resolve_clip(st.clip_index);
            const float len = (clip && clip->length > 0.0f) ? clip->length : 1.0f;
            const float eff_speed = speed * (st.speed != 0.0f ? std::fabs(st.speed) : 1.0f);
            norm_time += (step * eff_speed) / len;
        };
        advance_state(lst.state_index, lst.normalized_time);
        if (lst.transition_duration > 0.0f) {
            advance_state(lst.next_state_index, lst.next_normalized_time);
            lst.transition_time += step * std::fabs(speed);
            if (lst.transition_time >= lst.transition_duration) {
                lst.state_index = lst.next_state_index;
                lst.state_hash = lst.next_state_hash;
                lst.normalized_time = lst.next_normalized_time;
                lst.next_state_index = -1;
                lst.next_state_hash = 0;
                lst.next_normalized_time = 0.0f;
                lst.transition_duration = 0.0f;
                lst.transition_time = 0.0f;
            }
        }
    }
}

bool Animator::is_in_transition(int32_t layer) const {
    if (layer < 0 || size_t(layer) >= layer_states.size()) return false;
    return layer_states[size_t(layer)].transition_duration > 0.0f;
}

float Animator::transition_progress(int32_t layer) const {
    if (layer < 0 || size_t(layer) >= layer_states.size()) return 0.0f;
    const auto& lst = layer_states[size_t(layer)];
    if (lst.transition_duration <= 0.0f) return 0.0f;
    return std::clamp(lst.transition_time / lst.transition_duration, 0.0f, 1.0f);
}

const RuntimeAnimatorController::State* Animator::current_state(int32_t layer, float* out_norm_time) {
    ensure_initialized();
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return nullptr;
    const auto& ls = controller->effective_layers();
    if (layer < 0 || size_t(layer) >= ls.size() || size_t(layer) >= layer_states.size()) return nullptr;
    const auto& lst = layer_states[size_t(layer)];
    if (out_norm_time) *out_norm_time = lst.normalized_time;
    if (lst.state_index < 0 || size_t(lst.state_index) >= ls[size_t(layer)].states.size()) return nullptr;
    return &ls[size_t(layer)].states[size_t(lst.state_index)];
}

const RuntimeAnimatorController::State* Animator::next_state(int32_t layer, float* out_norm_time) {
    ensure_initialized();
    if (!controller || !object_from_ptr(reinterpret_cast<intptr_t>(controller))) return nullptr;
    const auto& ls = controller->effective_layers();
    if (layer < 0 || size_t(layer) >= ls.size() || size_t(layer) >= layer_states.size()) return nullptr;
    const auto& lst = layer_states[size_t(layer)];
    if (lst.transition_duration <= 0.0f || lst.next_state_index < 0 ||
        size_t(lst.next_state_index) >= ls[size_t(layer)].states.size())
        return nullptr;
    if (out_norm_time) *out_norm_time = lst.next_normalized_time;
    return &ls[size_t(layer)].states[size_t(lst.next_state_index)];
}

AnimationClip* Animator::current_clip(int32_t layer, float* out_weight) {
    const auto* st = current_state(layer);
    if (!st || !controller) {
        if (out_weight) *out_weight = 0.0f;
        return nullptr;
    }
    AnimationClip* clip = controller->resolve_clip(st->clip_index);
    if (out_weight) *out_weight = clip ? (is_in_transition(layer) ? (1.0f - transition_progress(layer)) : 1.0f) : 0.0f;
    return clip;
}

AnimationClip* Animator::next_clip(int32_t layer, float* out_weight) {
    const auto* st = next_state(layer);
    if (!st || !controller) {
        if (out_weight) *out_weight = 0.0f;
        return nullptr;
    }
    AnimationClip* clip = controller->resolve_clip(st->clip_index);
    if (out_weight) *out_weight = clip ? transition_progress(layer) : 0.0f;
    return clip;
}

namespace {

std::mutex g_native_types_mutex;
std::unordered_set<NativeRectOffset*> g_rect_offsets;
std::unordered_map<NativeAnimationCurve*, std::shared_ptr<NativeAnimationCurve>> g_anim_curves;

}  // namespace

NativeRectOffset* create_rect_offset(int32_t left, int32_t right, int32_t top, int32_t bottom) {
    auto* ro = new NativeRectOffset{left, right, top, bottom};
    std::lock_guard<std::mutex> lock(g_native_types_mutex);
    g_rect_offsets.insert(ro);
    return ro;
}

NativeRectOffset* rect_offset_from_ptr(intptr_t ptr) {
    if (!ptr) return nullptr;
    auto* ro = reinterpret_cast<NativeRectOffset*>(ptr);
    std::lock_guard<std::mutex> lock(g_native_types_mutex);
    return g_rect_offsets.count(ro) ? ro : nullptr;
}

void destroy_rect_offset(intptr_t ptr) {
    if (!ptr) return;
    auto* ro = reinterpret_cast<NativeRectOffset*>(ptr);
    {
        std::lock_guard<std::mutex> lock(g_native_types_mutex);
        if (!g_rect_offsets.erase(ro)) return;
    }
    delete ro;
}

float NativeAnimationCurve::evaluate(float time) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (keys.empty()) return 0.0f;
    if (keys.size() == 1) return keys[0].value;
    const float t0 = keys.front().time;
    const float t1 = keys.back().time;
    const float span = t1 - t0;
    if (span <= 0.0f) return keys.front().value;

    auto wrap_time = [&](float t, int32_t mode) -> float {
        if (mode == 2) {  // WrapMode.Loop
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
        if (pre_wrap_mode != 2 && pre_wrap_mode != 4) return keys.front().value;
        time = wrap_time(time, pre_wrap_mode);
    } else if (time > t1) {
        if (post_wrap_mode != 2 && post_wrap_mode != 4) return keys.back().value;
        time = wrap_time(time, post_wrap_mode);
    }

    if (time <= t0) return keys.front().value;
    if (time >= t1) return keys.back().value;

    // Select [k0, k1] with k0.time <= time < k1.time so stepped segments switch at the exact next key time.
    size_t idx = 0;
    while (idx + 1 < keys.size() && keys[idx + 1].time <= time) idx++;
    if (idx + 1 >= keys.size()) return keys.back().value;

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
    std::lock_guard<std::mutex> lock(mutex);
    return add_key_locked(key);
}

NativeAnimationCurve* create_animation_curve(const NativeKeyframe* keys, size_t count, int32_t pre_wrap,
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
    NativeAnimationCurve* raw = curve.get();
    std::lock_guard<std::mutex> lock(g_native_types_mutex);
    g_anim_curves.emplace(raw, std::move(curve));
    return raw;
}

std::shared_ptr<NativeAnimationCurve> acquire_animation_curve(intptr_t ptr) {
    if (!ptr) return nullptr;
    auto* curve = reinterpret_cast<NativeAnimationCurve*>(ptr);
    std::lock_guard<std::mutex> lock(g_native_types_mutex);
    auto it = g_anim_curves.find(curve);
    return it == g_anim_curves.end() ? nullptr : it->second;
}

NativeAnimationCurve* animation_curve_from_ptr(intptr_t ptr) {
    if (!ptr) return nullptr;
    auto* curve = reinterpret_cast<NativeAnimationCurve*>(ptr);
    std::lock_guard<std::mutex> lock(g_native_types_mutex);
    return g_anim_curves.count(curve) ? curve : nullptr;
}

void destroy_animation_curve(intptr_t ptr) {
    if (!ptr) return;
    auto* curve = reinterpret_cast<NativeAnimationCurve*>(ptr);
    std::shared_ptr<NativeAnimationCurve> doomed;
    {
        std::lock_guard<std::mutex> lock(g_native_types_mutex);
        auto it = g_anim_curves.find(curve);
        if (it == g_anim_curves.end()) return;
        doomed = std::move(it->second);
        g_anim_curves.erase(it);
    }
    // Release outside g_native_types_mutex.
}

}  // namespace radical

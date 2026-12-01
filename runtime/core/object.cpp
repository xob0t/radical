#include "core/object.h"

#include <algorithm>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <unordered_map>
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
        case ClassID::MonoBehaviour: return "MonoBehaviour";
        case ClassID::AudioListener: return "AudioListener";
        case ClassID::AudioSource: return "AudioSource";
        case ClassID::TextAsset: return "TextAsset";
        case ClassID::AudioClip: return "AudioClip";
        case ClassID::MonoScript: return "MonoScript";
        case ClassID::Material: return "Material";
        case ClassID::Texture: return "Texture";
        case ClassID::Texture2D: return "Texture2D";
        case ClassID::Mesh: return "Mesh";
        case ClassID::Shader: return "Shader";
        case ClassID::RenderTexture: return "RenderTexture";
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
            return true;
        case ClassID::Placeholder:
            return static_cast<const Placeholder*>(this)->component;
        case ClassID::Object:
        case ClassID::GameObject:
        case ClassID::TextAsset:
        case ClassID::AudioClip:
        case ClassID::MonoScript:
        case ClassID::Material:
        case ClassID::Texture:
        case ClassID::Texture2D:
        case ClassID::Mesh:
        case ClassID::Shader:
        case ClassID::RenderTexture:
            return false;
    }
    return false;
}

Component::~Component() {
    begin_destroy();
    if (game_object) {
        auto& comps = game_object->components;
        comps.erase(std::remove(comps.begin(), comps.end(), this), comps.end());
        game_object = nullptr;
    }
}

Transform::~Transform() {
    begin_destroy();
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

GameObject::~GameObject() {
    begin_destroy();
    // Unlink without deleting components: components may be owned independently (e.g. AssetDatabase cache).
    for (Component* c : components) {
        if (c && c->game_object == this) c->game_object = nullptr;
    }
    components.clear();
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
    Vector3 p = local_position;
    for (const Transform* t = parent; t; t = t->parent) {
        p = {p.x * t->local_scale.x, p.y * t->local_scale.y, p.z * t->local_scale.z};
        p = rotate(t->local_rotation, p);
        p = {p.x + t->local_position.x, p.y + t->local_position.y, p.z + t->local_position.z};
    }
    return p;
}

Quaternion Transform::rotation() const {
    Quaternion q = local_rotation;
    for (const Transform* t = parent; t; t = t->parent) q = t->local_rotation * q;
    return q;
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

}  // namespace radical

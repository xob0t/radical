#include "core/object.h"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "core/log.h"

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
size_t g_destroy_waiters = 0;
thread_local size_t t_snapshot_depth = 0;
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
            std::vector<const Object*> old;
            old.swap(slots);
            slots.assign(old.empty() ? 1024 : old.size() * 2, nullptr);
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

Object::Object(ClassID id, DeferRegister) : class_id(id) {}

Object::Object(ClassID id) : class_id(id) { register_object(); }

void Object::register_object() {
    if (registered_.exchange(true, std::memory_order_acq_rel)) return;
    // Unity hands out positive ids to objects loaded from files and negative ones to objects
    // made at run time. Ours are all made at run time.
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    creation = g_next_creation++;
    if (!g_free_slots.empty()) {
        slot = g_free_slots.back();
        g_free_slots.pop_back();
        g_slots[slot] = this;
        // A recycled slot gets a fresh negative id so a stale id from the previous occupant never resolves here.
        do {
            instance_id = g_next_recycled_id--;
        } while (find_object_locked(instance_id) != nullptr);
        g_moved[instance_id] = this;
    } else {
        slot = uint32_t(g_slots.size());
        g_slots.push_back(this);
        instance_id = slot_id(slot);
        // If set_instance_id previously placed another object at this id, give this one a unique recycled id.
        if (g_moved.count(instance_id)) {
            do {
                instance_id = g_next_recycled_id--;
            } while (find_object_locked(instance_id) != nullptr);
            g_moved[instance_id] = this;
        }
    }
    g_live_count++;
    g_live.insert(this);
    std::vector<Object*>& cv = g_classes[int32_t(class_id)];
    class_index = uint32_t(cv.size());
    cv.push_back(this);
}

void set_object_destroy_hook(ObjectDestroyHook hook) { g_destroy_hook.store(hook, std::memory_order_release); }

void Object::begin_destroy() {
    if (!registered_.exchange(false, std::memory_order_acq_rel)) return;
    {
        std::unique_lock<std::mutex> lock(g_objects_mutex);
        if (slot < g_slots.size() && g_slots[slot] == this) {
            g_slots[slot] = nullptr;
            g_free_slots.push_back(slot);
        }
        g_live_count--;
        if (instance_id != slot_id(slot)) {
            auto it = g_moved.find(instance_id);
            if (it != g_moved.end() && it->second == this) g_moved.erase(it);
        }
        g_live.erase(this);
        std::vector<Object*>& c = g_classes[int32_t(class_id)];
        const uint32_t idx = class_index;
        if (idx < c.size() && c[idx] == this) {
            Object* last = c.back();
            c[idx] = last;
            last->class_index = idx;
            c.pop_back();
        }
        // Defer member teardown and wrapper release while any other thread holds an ObjectSnapshot.
        if (g_active_snapshots > t_snapshot_depth) {
            g_destroy_waiters++;
            while (g_active_snapshots > t_snapshot_depth) g_snapshot_cv.wait(lock);
            g_destroy_waiters--;
        }
    }
    // Run the destroy hook outside g_objects_mutex so it never nests with managed.cpp's bind lock.
    if (ObjectDestroyHook hook = g_destroy_hook.load(std::memory_order_acquire)) hook(this);
}

Object::~Object() { begin_destroy(); }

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

ObjectSnapshot::ObjectSnapshot(std::vector<Object*> objects, bool active)
    : objects_(std::move(objects)), active_(active) {}

ObjectSnapshot::ObjectSnapshot(ObjectSnapshot&& other) noexcept
    : objects_(std::move(other.objects_)), active_(other.active_) {
    other.active_ = false;
}

ObjectSnapshot& ObjectSnapshot::operator=(ObjectSnapshot&& other) noexcept {
    if (this == &other) return *this;
    if (active_) {
        std::lock_guard<std::mutex> lock(g_objects_mutex);
        t_snapshot_depth--;
        g_active_snapshots--;
        if (g_destroy_waiters > 0) g_snapshot_cv.notify_all();
    }
    objects_ = std::move(other.objects_);
    active_ = other.active_;
    other.active_ = false;
    return *this;
}

ObjectSnapshot::~ObjectSnapshot() {
    if (!active_) return;
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    t_snapshot_depth--;
    g_active_snapshots--;
    if (g_destroy_waiters > 0) g_snapshot_cv.notify_all();
}

ObjectSnapshot all_objects() {
    std::vector<Object*> out;
    {
        std::lock_guard<std::mutex> lock(g_objects_mutex);
        g_active_snapshots++;
        t_snapshot_depth++;
        out.reserve(g_live_count);
        for (Object* o : g_slots)
            if (o) out.push_back(o);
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
        g_active_snapshots++;
        t_snapshot_depth++;
        auto it = g_classes.find(int32_t(id));
        if (it != g_classes.end()) out = it->second;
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
    std::lock_guard<std::mutex> lock(g_objects_mutex);
    Object* o = reinterpret_cast<Object*>(ptr);
    return g_live.contains(o) ? o : nullptr;
}

}  // namespace radical

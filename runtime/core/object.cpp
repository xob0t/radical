#include "core/object.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>

namespace radical {

namespace {

// The object tables. Every object gets a creation number; g_slots holds the live ones by it
// (null once destroyed), which is creation order, and the run-time instance id -(n + 1) finds
// slot n directly. Ids an object gets later (set_instance_id) go in g_moved. g_live answers
// "is this pointer a live object" for m_CachedPtr values; g_classes lists each class's live
// objects in creation order, so the player loop's per-frame searches (scripts, cameras) don't
// walk every Mesh.
std::vector<Object*> g_slots;
size_t g_live_count = 0;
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
ObjectDestroyHook g_destroy_hook = nullptr;

int32_t creation_id(const Object* o) { return -int32_t(o->creation) - 1; }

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

Object::Object(ClassID id) : class_id(id) {
    // Unity hands out positive ids to objects loaded from files and negative ones to objects
    // made at run time. Ours are all made at run time.
    creation = uint32_t(g_slots.size());
    instance_id = creation_id(this);
    g_slots.push_back(this);
    g_live_count++;
    g_live.insert(this);
    g_classes[int32_t(id)].push_back(this);
}

void set_object_destroy_hook(ObjectDestroyHook hook) { g_destroy_hook = hook; }

Object::~Object() {
    if (g_destroy_hook) g_destroy_hook(this);
    g_slots[creation] = nullptr;
    g_live_count--;
    if (instance_id != creation_id(this)) g_moved.erase(instance_id);
    g_live.erase(this);
    std::vector<Object*>& c = g_classes[int32_t(class_id)];
    c.erase(std::find(c.begin(), c.end(), this));
}

bool Object::is_component() const {
    if (class_id == ClassID::Placeholder) return static_cast<const Placeholder*>(this)->component;
    return class_id != ClassID::GameObject && class_id != ClassID::Object;
}

Transform* GameObject::transform() const {
    return components.empty() ? nullptr : dynamic_cast<Transform*>(components[0]);
}

void GameObject::add_component(Component* c) {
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

ObjectRange all_objects() { return ObjectRange(g_slots.data(), g_slots.data() + g_slots.size(), g_live_count); }

const std::vector<Object*>& objects_of_class_raw(ClassID id) { return g_classes[int32_t(id)]; }

HeapBytes object_table_bytes() {
    HeapBytes h;
    h.add(g_slots.capacity() * sizeof(Object*));
    h.add(g_live.slots.capacity() * sizeof(Object*));
    for (auto& c : g_classes) h.add(c.second.capacity() * sizeof(Object*));
    // libstdc++'s unordered_map: one node per entry (next pointer and the pair; the hash of an
    // int isn't cached) and one bucket array.
    for (size_t i = 0; i < g_moved.size(); i++) h.add(sizeof(void*) + sizeof(std::pair<const int32_t, Object*>));
    h.add(g_moved.bucket_count() * sizeof(void*));
    return h;
}

Object* find_object(int32_t instance_id) {
    if (instance_id < 0) {
        size_t n = size_t(-int64_t(instance_id) - 1);
        if (n < g_slots.size() && g_slots[n] && g_slots[n]->instance_id == instance_id) return g_slots[n];
    }
    auto it = g_moved.find(instance_id);
    return it == g_moved.end() ? nullptr : it->second;
}

void set_instance_id(Object* o, int32_t instance_id) {
    if (o->instance_id != creation_id(o)) g_moved.erase(o->instance_id);
    o->instance_id = instance_id;
    if (instance_id != creation_id(o)) g_moved[instance_id] = o;
}

Object* object_from_ptr(intptr_t ptr) {
    if (!ptr) return nullptr;
    Object* o = reinterpret_cast<Object*>(ptr);
    return g_live.contains(o) ? o : nullptr;
}

}  // namespace radical

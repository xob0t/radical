#include "core/object.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>

namespace radical {

namespace {
std::vector<Object*> g_objects;
std::unordered_map<int32_t, Object*> g_by_id;
std::unordered_map<const Object*, bool> g_live;
int32_t g_next_id = 0;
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
    instance_id = --g_next_id;
    g_objects.push_back(this);
    g_by_id[instance_id] = this;
    g_live[this] = true;
}

Object::~Object() {
    g_objects.erase(std::remove(g_objects.begin(), g_objects.end(), this), g_objects.end());
    g_by_id.erase(instance_id);
    g_live.erase(this);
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

const std::vector<Object*>& all_objects() { return g_objects; }

HeapBytes object_table_bytes() {
    HeapBytes h;
    h.add(g_objects.capacity() * sizeof(Object*));
    // libstdc++'s unordered_map: one node per entry (next pointer and the pair; the hash of an
    // int or a pointer isn't cached) and one bucket array.
    for (size_t i = 0; i < g_by_id.size(); i++) h.add(sizeof(void*) + sizeof(std::pair<const int32_t, Object*>));
    h.add(g_by_id.bucket_count() * sizeof(void*));
    for (size_t i = 0; i < g_live.size(); i++) h.add(sizeof(void*) + sizeof(std::pair<const Object* const, bool>));
    h.add(g_live.bucket_count() * sizeof(void*));
    return h;
}

Object* find_object(int32_t instance_id) {
    auto it = g_by_id.find(instance_id);
    return it == g_by_id.end() ? nullptr : it->second;
}

void set_instance_id(Object* o, int32_t instance_id) {
    g_by_id.erase(o->instance_id);
    o->instance_id = instance_id;
    g_by_id[instance_id] = o;
}

Object* object_from_ptr(intptr_t ptr) {
    if (!ptr) return nullptr;
    Object* o = reinterpret_cast<Object*>(ptr);
    return g_live.count(o) ? o : nullptr;
}

}  // namespace radical

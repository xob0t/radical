// The native object model: what a managed UnityEngine.Object's m_CachedPtr points at.
//
// Managed code reads exactly one thing from this memory itself: the instance id, at the
// offset our GetOffsetOfInstanceIDInCPlusPlusObject icall reports (instance_id_offset()).
// Everything else goes through icalls, so the layout is otherwise ours.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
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
    MonoBehaviour = 114,
    AudioListener = 81,
    AudioSource = 82,
    // Assets (runtime/assets).
    TextAsset = 49,
    AudioClip = 83,
    MonoScript = 115,
    // Render objects (runtime/render).
    Material = 21,
    Texture = 27,
    Texture2D = 28,
    Mesh = 43,
    Shader = 48,
    RenderTexture = 84,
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

class Object {
public:
    explicit Object(ClassID class_id);
    virtual ~Object();
    Object(const Object&) = delete;
    Object& operator=(const Object&) = delete;

    // Must stay the first data member: managed code reads it at a fixed offset.
    int32_t instance_id;
    ClassID class_id;
    std::string name;
    uint32_t hide_flags = 0;
    // Creation number: the object's place in the object tables (core/object.cpp).
    uint32_t creation = 0;
    // The managed class of the wrapper (UnityEngine.Camera, a script class, ...).
    Il2CppClass* managed_class = nullptr;
    // The managed wrapper's place in the table that keeps wrappers alive (scripting/managed.cpp, "Wrappers"), from 1;
    // 0 until one is bound. Changed only under managed.cpp's lock; read without it.
    std::atomic<uint32_t> wrapper_slot{0};
    // The GC handle icalls return the wrapper as (managed::return_object), or null until one is asked for. It is
    // strong; it also keeps the wrapper alive if the table is full. Changed only under managed.cpp's lock.
    std::atomic<void*> wrapper_handle{nullptr};

    bool is_component() const;
};

class Component : public Object {
public:
    using Object::Object;
    GameObject* game_object = nullptr;
};

class Transform : public Component {
public:
    Transform() : Component(ClassID::Transform) {}
    Vector3 local_position{0, 0, 0};
    Quaternion local_rotation{0, 0, 0, 1};
    Vector3 local_scale{1, 1, 1};
    Transform* parent = nullptr;
    std::vector<Transform*> children;

    Vector3 position() const;  // world position (translation and parent scale/rotation)
    Quaternion rotation() const;
};

class Behaviour : public Component {
public:
    using Component::Component;
    bool enabled = true;
};

class Camera : public Behaviour {
public:
    Camera() : Behaviour(ClassID::Camera) {}
    float depth = 0;
    float orthographic_size = 5;
    bool orthographic = true;
    float near_clip = 0.3f;
    float far_clip = 1000;
    int32_t clear_flags = 1;
    uint32_t culling_mask = 0xffffffffu;
    Color background{0, 0, 0, 0};
    Rect rect{0, 0, 1, 1};
    Object* target_texture = nullptr;
};

class MonoBehaviour : public Behaviour {
public:
    MonoBehaviour() : Behaviour(ClassID::MonoBehaviour) {}
    bool did_awake = false;
    bool did_start = false;
    bool start_pending = false;
};

// A native object of a class we do not model yet. Keeps identity so later icalls on it
// reach a stub with a valid self pointer instead of a NullReferenceException.
class Placeholder : public Component {
public:
    Placeholder() : Component(ClassID::Placeholder) {}
    bool component = false;
    // Unity class id of the serialized object it stands for (0 when made at run time).
    int32_t serialized_class_id = 0;
};

class GameObject : public Object {
public:
    GameObject() : Object(ClassID::GameObject) {}
    std::vector<Component*> components;  // components[0] is the Transform
    bool active = true;
    int32_t layer = 0;
    std::string tag = "Untagged";

    Transform* transform() const;
    void add_component(Component* c);
};

// Offset of Object::instance_id inside every native object.
int32_t instance_id_offset();

// All live native objects, in creation order: for (Object* o : all_objects()) ...
class ObjectRange {
public:
    class iterator {
    public:
        iterator(Object* const* p, Object* const* end) : p_(p), end_(end) { skip(); }
        Object* operator*() const { return *p_; }
        iterator& operator++() {
            ++p_;
            skip();
            return *this;
        }
        bool operator!=(const iterator& o) const { return p_ != o.p_; }

    private:
        void skip() {
            while (p_ != end_ && !*p_) ++p_;
        }
        Object* const* p_;
        Object* const* end_;
    };
    ObjectRange(Object* const* b, Object* const* e, size_t n) : b_(b), e_(e), n_(n) {}
    iterator begin() const { return iterator(b_, e_); }
    iterator end() const { return iterator(e_, e_); }
    size_t size() const { return n_; }

private:
    Object* const* b_;
    Object* const* e_;
    size_t n_;
};
// Don't create or destroy objects while iterating.
ObjectRange all_objects();
// The live objects whose class_id is id, in creation order (a copy: safe to create or destroy
// objects while using it). objects_of_class_raw is the table itself: don't create or destroy
// objects of that class while iterating it.
const std::vector<Object*>& objects_of_class_raw(ClassID id);
template <class T>
std::vector<T*> objects_of_class(ClassID id) {
    const std::vector<Object*>& v = objects_of_class_raw(id);
    std::vector<T*> out;
    out.reserve(v.size());
    for (Object* o : v) out.push_back(static_cast<T*>(o));
    return out;
}
// Heap bytes of the tables behind all_objects(), find_object() and object_from_ptr().
HeapBytes object_table_bytes();
// Heap bytes of a std::string's characters (none while they fit in the string itself).
inline size_t string_heap_bytes(const std::string& s) { return s.capacity() > 15 ? s.capacity() + 1 : 0; }
Object* find_object(int32_t instance_id);
// Gives an object a new instance id (objects loaded from files get positive ones, like Unity's).
void set_instance_id(Object* o, int32_t instance_id);

// Treats a managed m_CachedPtr / _unity_self value as a native object. Returns null for
// zero and for pointers that are not live objects of ours.
Object* object_from_ptr(intptr_t ptr);
template <class T>
T* object_cast(intptr_t ptr) {
    return dynamic_cast<T*>(object_from_ptr(ptr));
}

}  // namespace radical

// The native object model: what a managed UnityEngine.Object's m_CachedPtr points at.
//
// Managed code reads exactly one thing from this memory itself: the instance id, at the
// offset our GetOffsetOfInstanceIDInCPlusPlusObject icall reports (instance_id_offset()).
// Everything else goes through icalls, so the layout is otherwise ours.
#pragma once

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
    // The managed class of the wrapper (UnityEngine.Camera, a script class, ...).
    Il2CppClass* managed_class = nullptr;
    // Strong GC handle to the managed wrapper, or null until one is made.
    void* wrapper_handle = nullptr;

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

// All live native objects, in creation order.
const std::vector<Object*>& all_objects();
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

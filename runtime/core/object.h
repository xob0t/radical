// The native object model: what a managed UnityEngine.Object's m_CachedPtr points at.
//
// Managed code reads exactly one thing from this memory itself: the instance id, at the
// offset our GetOffsetOfInstanceIDInCPlusPlusObject icall reports (instance_id_offset()).
// Everything else goes through icalls, so the layout is otherwise ours.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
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
    std::string name;
    uint32_t hide_flags = 0;
    // Creation number (monotonic) and internal table indices (core/object.cpp).
    uint32_t creation = 0;
    uint32_t slot = 0;
    uint32_t class_index = 0;
    // The managed class of the wrapper (UnityEngine.Camera, a script class, ...).
    // Atomic: written under managed.cpp's bind lock and read lock-free.
    std::atomic<Il2CppClass*> managed_class{nullptr};
    // The managed wrapper's place in the table that keeps wrappers alive (scripting/managed.cpp, "Wrappers"), from 1;
    // 0 until one is bound. Changed only under managed.cpp's lock; read without it.
    std::atomic<uint32_t> wrapper_slot{0};
    // The GC handle icalls return the wrapper as (managed::return_object), or null until one is asked for. It is
    // strong; it also keeps the wrapper alive if the table is full. Changed only under managed.cpp's lock.
    std::atomic<void*> wrapper_handle{nullptr};

    bool is_component() const;

protected:
    struct DeferRegister {};
    Object(ClassID class_id, DeferRegister);
    void register_object();
    void begin_destroy();

private:
    std::atomic<bool> registered_{false};
    bool deferred_register_ = false;
};

class Component : public Object {
public:
    explicit Component(ClassID id) : Object(id, DeferRegister{}) { register_object(); }
    ~Component() override;
    GameObject* game_object = nullptr;

protected:
    Component(ClassID id, DeferRegister) : Object(id, DeferRegister{}) {}
};

class Transform final : public Component {
public:
    Transform() : Component(ClassID::Transform, DeferRegister{}) { register_object(); }
    ~Transform() override;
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

class MonoBehaviour final : public Behaviour {
public:
    MonoBehaviour() : Behaviour(ClassID::MonoBehaviour, DeferRegister{}) { register_object(); }
    ~MonoBehaviour() override { begin_destroy(); }
    bool did_awake = false;
    bool did_start = false;
    bool start_pending = false;
};

// A native object of a class we do not model yet. Keeps identity so later icalls on it
// reach a stub with a valid self pointer instead of a NullReferenceException.
class Placeholder final : public Component {
public:
    Placeholder() : Component(ClassID::Placeholder, DeferRegister{}) { register_object(); }
    ~Placeholder() override { begin_destroy(); }
    bool component = false;
    // Unity class id of the serialized object it stands for (0 when made at run time).
    int32_t serialized_class_id = 0;
};

class GameObject final : public Object {
public:
    GameObject() : Object(ClassID::GameObject, DeferRegister{}) { register_object(); }
    ~GameObject() override;
    std::vector<Component*> components;  // components[0] is the Transform
    bool active = true;
    int32_t layer = 0;
    std::string tag = "Untagged";

    Transform* transform() const;
    void add_component(Component* c);
};

// Offset of Object::instance_id inside every native object.
int32_t instance_id_offset();

// Scoped snapshot of live native objects.
// Guarantee: while an ObjectSnapshot is alive, every Object* in it was fully constructed before publication
// (derived constructors publish via register_object() only once built), and any other thread destroying an
// Object blocks in Object::begin_destroy() (before derived members, vtable, or wrappers are torn down) until
// this snapshot is released. Non-copyable and non-movable (C++17 guaranteed copy elision covers returns).
// Destroy on the same thread that created it; keep snapshots short-lived and do not hold one across managed
// callbacks or object destruction (a thread holding an ObjectSnapshot must not destroy Objects).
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
    friend ObjectSnapshot objects_of_class_raw(ClassID id);
    ObjectSnapshot(std::vector<Object*>&& objects, bool active) noexcept;
    std::vector<Object*> objects_;
    std::thread::id owner_{};
    bool active_ = false;
};

// Scoped snapshot of all live native objects (protects object lifetime while held).
ObjectSnapshot all_objects();
size_t live_object_count();
// Scoped snapshot of live objects whose class_id is id (protects object lifetime while held).
ObjectSnapshot objects_of_class_raw(ClassID id);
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
HeapBytes object_table_bytes();
// Heap bytes of a std::string's characters (none while they fit in the string itself).
inline size_t string_heap_bytes(const std::string& s) { return s.capacity() > 15 ? s.capacity() + 1 : 0; }
Object* find_object(int32_t instance_id);
// Gives an object a new instance id (objects loaded from files get positive ones, like Unity's).
// Returns false without changing the object if another live object already owns instance_id.
bool set_instance_id(Object* o, int32_t instance_id);

// Treats a managed m_CachedPtr / _unity_self value as a native object. Returns null for
// zero and for pointers that are not live objects of ours.
Object* object_from_ptr(intptr_t ptr);
template <class T>
T* object_cast(intptr_t ptr) {
    return dynamic_cast<T*>(object_from_ptr(ptr));
}

// TEST-ONLY (tests/core/object_test.cpp): suppresses the debug assert for destroying an Object while holding
// an ObjectSnapshot so the AB-BA deadlock-avoidance test can run in Debug builds.
void set_allow_destroy_under_snapshot_for_test(bool allow);

}  // namespace radical

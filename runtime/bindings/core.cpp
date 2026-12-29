// Icalls for object identity and the GameObject/Component model, and the bindings allocator.
//
// Unity 6 binding conventions (UnityEngine.CoreModule):
// - instance icalls take `IntPtr _unity_self` = UnityEngine.Object.m_CachedPtr, our Object*;
//   managed wrappers throw NullReferenceException before calling when it is zero;
// - objects come back as a GCHandle in an IntPtr (Unmarshal.UnmarshalUnityObject);
// - strings go in and out as ManagedSpanWrapper (UTF-16); out-strings are freed by managed
//   code through BindingsAllocator.Free.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>

#include "assets/assets.h"
#include "assets/settings.h"
#include "bindings/box_collider.h"
#include "core/animation_curve.h"
#include "core/gradient.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/object.h"
#include "core/rect_offset.h"
#include "core/unity_math.h"
#include "core/profile.h"
#ifdef RADICAL_PHYSICS3D
#include "physics3d/world.h"
#endif
#include "player/active.h"
#include "player/director.h"
#include "player/player.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "scripting/managed.h"
#include "core/property_name.h"

using namespace radical;
using bindings::class_of;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

namespace {

GameObject* game_object_of(intptr_t self) {
    Object* o = object_from_ptr(self);
    if (!o) return nullptr;
    if (o->class_id == ClassID::GameObject) return static_cast<GameObject*>(o);
    if (auto* c = fast_object_cast<Component>(o)) return c->game_object;
    return nullptr;
}

// GetComponent<T>: native code stores the result in CastHelper<T>.t, the pointer-sized
// field just before `one_further`.
void get_component_fast_path(intptr_t self, Il2CppReflectionType* type, intptr_t one_further) {
    Component* c = player::get_component(game_object_of(self), class_of(type));
    Il2CppObject* wrapper = managed::wrapper_of(c);
    *reinterpret_cast<Il2CppObject**>(one_further - sizeof(void*)) = wrapper;
}

// Fill a managed List<T> (`result_list`) with `comps[0..count)`, or allocate and return a new array.
Il2CppArray* return_components(Component* const* comps, size_t count, Il2CppClass* type,
                               bool use_search_type_for_array, Il2CppObject* result_list) {
    constexpr size_t kInlineCap = 32;
    Il2CppObject* stack_wrappers[kInlineCap];
    std::vector<Il2CppObject*> heap_wrappers;
    Il2CppObject** wdata = stack_wrappers;
    size_t wcount = 0;
    if (count <= kInlineCap) {
        for (size_t i = 0; i < count; i++)
            if (Il2CppObject* w = managed::wrapper_of(comps[i])) stack_wrappers[wcount++] = w;
    } else {
        heap_wrappers.reserve(count);
        for (size_t i = 0; i < count; i++)
            if (Il2CppObject* w = managed::wrapper_of(comps[i])) heap_wrappers.push_back(w);
        wdata = heap_wrappers.data();
        wcount = heap_wrappers.size();
    }

    if (result_list) {
        bindings::fill_ref_list(result_list, wdata, wcount, managed::classes.component);
        return nullptr;
    }

    Il2CppClass* elem = use_search_type_for_array && type ? type : managed::classes.component;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, wcount);
    if (!arr) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < wcount; i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wdata[i]);
    return arr;
}

}  // namespace

// --- BindingsAllocator -------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Bindings.BindingsAllocator::Malloc(System.Int32)", void*, bindings_malloc, (int32_t size)) {
    return managed::bindings_malloc(size);
}

RADICAL_ICALL("UnityEngine.Bindings.BindingsAllocator::Free(System.Void*)", void, bindings_free, (void* p)) {
    managed::bindings_free(p);
}

RADICAL_ICALL("UnityEngine.Bindings.BindingsAllocator::FreeNativeOwnedMemory(System.Void*)", void,
              bindings_free_native_owned, (void* p)) {
    managed::bindings_free(p);
}

// --- Unity.Collections.LowLevel.Unsafe.UnsafeUtility -------------------------------------
// Portable aligned allocator backed by std::malloc/std::free so NativeArray / UnsafeUtility
// work identically on Windows, Linux, and PS Vita (newlib) for any valid power-of-2 alignment.
namespace {

constexpr int32_t kMaxUnsafeAlignment = 1 << 20;  // 1 MiB cap prevents alignment-overhead overflow

bool valid_unsafe_size(int64_t size, size_t& out) {
    if (size <= 0 || uint64_t(size) > uint64_t(std::numeric_limits<size_t>::max())) return false;
    out = size_t(size);
    return true;
}

void* unsafe_alloc_aligned(int64_t size, int32_t alignment) {
    if (size < 0) return nullptr;
    // Unity requires alignment to be a positive power of two (e.g. 1, 2, 4, 8, 16, ...).
    if (alignment <= 0 || alignment > kMaxUnsafeAlignment) return nullptr;
    const uint32_t raw_align = uint32_t(alignment);
    if ((raw_align & (raw_align - 1u)) != 0u) return nullptr;
    const size_t align = std::max<size_t>(size_t(raw_align), sizeof(void*));
    // Validate 64-bit size BEFORE narrowing to 32-bit size_t on ARMv7 / Vita.
    const uint64_t payload64 = size > 0 ? uint64_t(size) : uint64_t(1);
    const uint64_t overhead64 = uint64_t(align) + uint64_t(sizeof(void*));
    const uint64_t max_size = uint64_t(std::numeric_limits<size_t>::max());
    if (overhead64 > max_size || payload64 > max_size - overhead64) return nullptr;
    void* raw = std::malloc(size_t(payload64 + overhead64));
    if (!raw) return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw) + sizeof(void*);
    const uintptr_t aligned = (base + (align - 1u)) & ~(align - 1u);
    void* ptr = reinterpret_cast<void*>(aligned);
    std::memcpy(static_cast<uint8_t*>(ptr) - sizeof(void*), &raw, sizeof(void*));
    return ptr;
}

void unsafe_free_aligned(void* memory) {
    if (!memory) return;
    void* raw = nullptr;
    std::memcpy(&raw, static_cast<uint8_t*>(memory) - sizeof(void*), sizeof(void*));
    std::free(raw);
}

}  // namespace

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Malloc(System.Int64,System.Int32,Unity.Collections.Allocator)",
              void*, unsafe_utility_malloc, (int64_t size, int32_t alignment, int32_t /*allocator*/)) {
    return unsafe_alloc_aligned(size, alignment);
}

// Unity 6000.3 added a trailing IntPtr parameter to UnsafeUtility.Malloc.
RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Malloc(System.Int64,System.Int32,Unity.Collections.Allocator,System.IntPtr)",
              void*, unsafe_utility_malloc_4,
              (int64_t size, int32_t alignment, int32_t /*allocator*/, intptr_t /*safety*/)) {
    return unsafe_alloc_aligned(size, alignment);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MallocTracked(System.Int64,System.Int32,Unity.Collections.Allocator,System.Int32)",
              void*, unsafe_utility_malloc_tracked_4,
              (int64_t size, int32_t alignment, int32_t /*allocator*/, int32_t /*callstacks_to_skip*/)) {
    return unsafe_alloc_aligned(size, alignment);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MallocTracked(System.Int64,System.Int32,Unity.Collections.Allocator,System.Int32,System.IntPtr)",
              void*, unsafe_utility_malloc_tracked_5,
              (int64_t size, int32_t alignment, int32_t /*allocator*/, int32_t /*callstacks_to_skip*/, intptr_t /*safety*/)) {
    return unsafe_alloc_aligned(size, alignment);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Free(System.Void*,Unity.Collections.Allocator)", void,
              unsafe_utility_free, (void* memory, int32_t /*allocator*/)) {
    unsafe_free_aligned(memory);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::FreeTracked(System.Void*,Unity.Collections.Allocator)",
              void, unsafe_utility_free_tracked, (void* memory, int32_t /*allocator*/)) {
    unsafe_free_aligned(memory);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpy(System.Void*,System.Void*,System.Int64)", void,
              unsafe_utility_memcpy, (void* destination, void* source, int64_t size)) {
    size_t n = 0;
    if (destination && source && valid_unsafe_size(size, n)) std::memcpy(destination, source, n);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemMove(System.Void*,System.Void*,System.Int64)", void,
              unsafe_utility_memmove, (void* destination, void* source, int64_t size)) {
    size_t n = 0;
    if (destination && source && valid_unsafe_size(size, n)) std::memmove(destination, source, n);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemSet(System.Void*,System.Byte,System.Int64)", void,
              unsafe_utility_memset, (void* destination, uint8_t value, int64_t size)) {
    size_t n = 0;
    if (destination && valid_unsafe_size(size, n)) std::memset(destination, int(value), n);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCmp(System.Void*,System.Void*,System.Int64)",
              int32_t, unsafe_utility_memcmp, (void* ptr1, void* ptr2, int64_t size)) {
    size_t n = 0;
    if (!ptr1 || !ptr2 || !valid_unsafe_size(size, n)) return 0;
    return int32_t(std::memcmp(ptr1, ptr2, n));
}

namespace {

bool is_blittable_class(Il2CppClass* k, int depth);

bool is_blittable_type(const Il2CppType* t, int depth) {
    if (!t || !il2cpp::il2cpp_type_get_type) return false;
    switch (il2cpp::il2cpp_type_get_type(t)) {
        case IL2CPP_TYPE_I1:
        case IL2CPP_TYPE_U1:
        case IL2CPP_TYPE_I2:
        case IL2CPP_TYPE_U2:
        case IL2CPP_TYPE_I4:
        case IL2CPP_TYPE_U4:
        case IL2CPP_TYPE_I8:
        case IL2CPP_TYPE_U8:
        case IL2CPP_TYPE_R4:
        case IL2CPP_TYPE_R8:
        case IL2CPP_TYPE_I:
        case IL2CPP_TYPE_U:
        case IL2CPP_TYPE_PTR:
        case IL2CPP_TYPE_FNPTR:
            return true;
        case IL2CPP_TYPE_VALUETYPE:
        case IL2CPP_TYPE_GENERICINST:
            return il2cpp::il2cpp_class_from_type && is_blittable_class(il2cpp::il2cpp_class_from_type(t), depth + 1);
        default:
            return false;
    }
}

bool is_blittable_class(Il2CppClass* k, int depth) {
    if (!k || depth > 32) return false;
    if (il2cpp::il2cpp_class_is_enum && il2cpp::il2cpp_class_is_enum(k)) return true;
    if (il2cpp::il2cpp_class_get_type && il2cpp::il2cpp_type_get_type) {
        if (const Il2CppType* t = il2cpp::il2cpp_class_get_type(k)) {
            const int et = il2cpp::il2cpp_type_get_type(t);
            if (et != IL2CPP_TYPE_VALUETYPE && et != IL2CPP_TYPE_GENERICINST) return is_blittable_type(t, depth);
        }
    }
    if (!il2cpp::il2cpp_class_is_valuetype || !il2cpp::il2cpp_class_is_valuetype(k)) return false;
    if (il2cpp::il2cpp_class_is_generic && il2cpp::il2cpp_class_is_generic(k)) return false;
    if (!il2cpp::il2cpp_class_get_fields || !il2cpp::il2cpp_field_get_flags || !il2cpp::il2cpp_field_get_type)
        return true;
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        if (!is_blittable_type(il2cpp::il2cpp_field_get_type(f), depth + 1)) return false;
    }
    return true;
}

}  // namespace

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::IsBlittable(System.Type)", bool,
              unsafe_utility_is_blittable, (Il2CppReflectionType* type)) {
    return is_blittable_class(class_of(type), 0);
}

RADICAL_ICALL("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::SizeOf(System.Type)", int32_t, unsafe_utility_size_of,
              (Il2CppReflectionType* type)) {
    Il2CppClass* k = class_of(type);
    if (!k) return 0;
    if (il2cpp::il2cpp_class_is_valuetype && il2cpp::il2cpp_class_is_valuetype(k))
        return il2cpp::il2cpp_class_value_size ? il2cpp::il2cpp_class_value_size(k, nullptr) : 0;
    return int32_t(sizeof(void*));
}

// --- Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility -------------------------------

RADICAL_ICALL(
    "Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::CreateMarker(System.String,System.UInt16,Unity.Profiling.LowLevel.MarkerFlags,System.Int32)",
    intptr_t, profiler_unsafe_create_marker,
    (Il2CppString* /*name*/, uint16_t /*category_id*/, int32_t /*flags*/, int32_t /*metadata_count*/)) {
    return 0;
}

RADICAL_ICALL("Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::BeginSample(System.IntPtr)", void,
              profiler_unsafe_begin_sample, (intptr_t /*marker*/)) {}

RADICAL_ICALL("Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::EndSample(System.IntPtr)", void,
              profiler_unsafe_end_sample, (intptr_t /*marker*/)) {}

// --- Object ------------------------------------------------------------------------------

// Unity 2020 RaycastHit.collider resolves the instance ID directly to a managed wrapper.
RADICAL_ICALL("UnityEngine.Object::FindObjectFromInstanceID(System.Int32)", Il2CppObject*,
              object_find_from_instance_id_direct, (int32_t id)) {
    return id ? managed::wrapper_of(find_object(id)) : nullptr;
}

// Object.FindObjectFromInstanceID: how RaycastHit2D.collider, Collision2D.collider and ContactPoint2D turn the
// EntityIds native code wrote into objects (6000.3 passes the EntityId by reference). Null for destroyed objects.
RADICAL_ICALL("UnityEngine.Object::FindObjectFromInstanceID_Injected(UnityEngine.EntityId&)", intptr_t,
              object_find_from_instance_id, (int32_t* id)) {
    return id && *id ? managed::return_object(find_object(*id)) : 0;
}

// Unity 6000.0 passes the instance id by value.
RADICAL_ICALL("UnityEngine.Object::FindObjectFromInstanceID_Injected(System.Int32)", intptr_t,
              object_find_from_instance_id_6000_0, (int32_t id)) {
    return id ? managed::return_object(find_object(id)) : 0;
}

RADICAL_ICALL("UnityEngine.Object::DoesObjectWithInstanceIDExist(System.Int32)", bool, object_instance_id_exists_6000_0,
              (int32_t id)) {
    return id && find_object(id) != nullptr;
}

RADICAL_ICALL("UnityEngine.Object::FindObjectFromInstanceIDThreadSafe_Injected(UnityEngine.EntityId&)", Il2CppObject*,
              object_find_from_instance_id_thread_safe, (int32_t* id)) {
    return id && *id ? managed::wrapper_of(find_object(*id)) : nullptr;
}

RADICAL_ICALL("UnityEngine.Object::DoesObjectWithInstanceIDExist_Injected(UnityEngine.EntityId&)", bool,
              object_instance_id_exists, (int32_t* id)) {
    return id && *id && find_object(*id) != nullptr;
}

RADICAL_ICALL("UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject()", int32_t, object_instance_id_offset, ()) {
    return instance_id_offset();
}

RADICAL_ICALL("UnityEngine.Object::CurrentThreadIsMainThread()", bool, object_current_thread_is_main, ()) {
    return profile::on_main();
}

RADICAL_ICALL("UnityEngine.Object::GetName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              object_get_name, (intptr_t self, ManagedSpanWrapper* ret)) {
    Object* o = object_from_ptr(self);
    managed::set_out_string(ret, o ? o->effective_name().view() : std::string_view{});
}

RADICAL_ICALL("UnityEngine.Object::SetName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              object_set_name, (intptr_t self, ManagedSpanWrapper* name)) {
    if (Object* o = object_from_ptr(self)) o->set_effective_name(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Object::get_hideFlags_Injected(System.IntPtr)", int32_t, object_get_hide_flags, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o ? int32_t(o->hide_flags) : 0;
}

RADICAL_ICALL("UnityEngine.Object::set_hideFlags_Injected(System.IntPtr,UnityEngine.HideFlags)", void,
              object_set_hide_flags, (intptr_t self, int32_t flags)) {
    if (Object* o = object_from_ptr(self)) o->hide_flags = uint16_t(flags);
}

RADICAL_ICALL("UnityEngine.Object::MarkDirty_Injected(System.IntPtr)", void, object_mark_dirty, (intptr_t self)) {}

RADICAL_ICALL("UnityEngine.Object::DontDestroyOnLoad_Injected(System.IntPtr)", void, object_dont_destroy_on_load,
              (intptr_t self)) {
    player::dont_destroy_on_load(object_from_ptr(self));
}

RADICAL_ICALL("UnityEngine.Object::Internal_CloneSingle_Injected(System.IntPtr)", intptr_t, object_clone_single,
              (intptr_t data)) {
    return managed::return_object(player::instantiate(object_from_ptr(data)));
}

RADICAL_ICALL("UnityEngine.Object::Internal_CloneSingleWithParent_Injected(System.IntPtr,System.IntPtr,System.Boolean)",
              intptr_t, object_clone_single_with_parent, (intptr_t data, intptr_t parent, bool world_position_stays)) {
    return managed::return_object(
        player::instantiate(object_from_ptr(data), object_cast<Transform>(parent), world_position_stays));
}

RADICAL_ICALL("UnityEngine.Object::Internal_InstantiateSingle_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              intptr_t, object_instantiate_single, (intptr_t data, Vector3* pos, Quaternion* rot)) {
    return managed::return_object(player::instantiate(object_from_ptr(data), nullptr, false, pos, rot));
}

RADICAL_ICALL("UnityEngine.Object::Internal_InstantiateSingleWithParent_Injected(System.IntPtr,System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              intptr_t, object_instantiate_single_with_parent,
              (intptr_t data, intptr_t parent, Vector3* pos, Quaternion* rot)) {
    return managed::return_object(
        player::instantiate(object_from_ptr(data), object_cast<Transform>(parent), false, pos, rot));
}

RADICAL_ICALL("UnityEngine.Object::Destroy_Injected(System.IntPtr,System.Single)", void, object_destroy,
              (intptr_t obj, float t)) {
    player::destroy(object_from_ptr(obj), t);
}

RADICAL_ICALL("UnityEngine.Object::DestroyImmediate_Injected(System.IntPtr,System.Boolean)", void,
              object_destroy_immediate, (intptr_t obj, bool allow_destroying_assets)) {
    player::destroy_immediate(object_from_ptr(obj), allow_destroying_assets);
}

// --- ScriptableObject --------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.ScriptableObject::CreateScriptableObject(UnityEngine.ScriptableObject)", void,
              scriptable_object_create, (Il2CppObject* self)) {
    // Loaded or cloned ScriptableObjects already have m_CachedPtr bound before .ctor runs.
    if (!self || managed::cached_ptr(self) != 0) return;
    auto* o = new MonoBehaviour();
    managed::bind_wrapper(o, self);
}

RADICAL_ICALL("UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType_Injected(System.Type,System.Boolean)",
              intptr_t, scriptable_object_create_from_type, (Il2CppReflectionType* type, bool apply_defaults)) {
    return managed::return_object(player::create_scriptable_object(class_of(type)));
}

RADICAL_ICALL("UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType(System.Type,System.Boolean)",
              Il2CppObject*, scriptable_object_create_from_type_direct,
              (Il2CppReflectionType* type, bool apply_defaults)) {
    (void)apply_defaults;
    return managed::wrapper_of(player::create_scriptable_object(class_of(type)));
}

RADICAL_ICALL("UnityEngine.ScriptableObject::SetDirty_Injected(System.IntPtr)", void, scriptable_object_set_dirty,
              (intptr_t self)) {}

// --- GameObject --------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.GameObject::Internal_CreateGameObject_Injected(UnityEngine.GameObject,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, game_object_create, (Il2CppObject* self, ManagedSpanWrapper* name)) {
    std::string n = name && name->begin ? managed::to_utf8(name) : std::string("New Game Object");
    GameObject* go = player::create_game_object(n, self);
    RLOG("objects", "new GameObject('%s') -> %d", go->name.c_str(), go->instance_id);
}

static GameObject* create_primitive_object(int32_t primitive_type) {
    static const char* const kNames[6] = {"Sphere", "Capsule", "Cylinder", "Cube", "Plane", "Quad"};
    if (primitive_type < 0 || primitive_type >= 6) return nullptr;
    GameObject* go = player::create_game_object(kNames[primitive_type]);
    render::Mesh* mesh = render::primitive_mesh(primitive_type);

    auto* mf = new render::MeshFilter();
    mf->managed_class = render::render_classes().mesh_filter;
    mf->shared_mesh = mesh;
    go->add_component(mf);

    auto* mr = new render::MeshRenderer();
    mr->managed_class = render::render_classes().mesh_renderer;
    if (render::Material* mat = render::default_primitive_material()) mr->push_shared_material(mat);
    go->add_component(mr);

    switch (primitive_type) {
        case 3: {  // Cube
            auto* bc = new BoxCollider();
            bc->managed_class = assets::engine_class(int32_t(ClassID::BoxCollider));
            go->add_component(bc);
            break;
        }
#ifdef RADICAL_PHYSICS3D
        case 0: {  // Sphere
            auto* sc = new physics3d::SphereCollider();
            sc->managed_class = assets::engine_class(int32_t(ClassID::SphereCollider));
            go->add_component(sc);
            break;
        }
        case 1:  // Capsule
        case 2: {  // Cylinder
            auto* cc = new physics3d::CapsuleCollider();
            cc->managed_class = assets::engine_class(int32_t(ClassID::CapsuleCollider));
            go->add_component(cc);
            break;
        }
        case 4:  // Plane
        case 5: {  // Quad
            auto* mc = new physics3d::MeshCollider();
            mc->managed_class = assets::engine_class(int32_t(ClassID::MeshCollider));
            mc->mesh_id = mesh ? mesh->instance_id : 0;
            go->add_component(mc);
            break;
        }
#endif
        default: break;
    }
    return go;
}

RADICAL_ICALL("UnityEngine.GameObject::CreatePrimitive_Injected(UnityEngine.PrimitiveType)", intptr_t,
              game_object_create_primitive, (int32_t primitive_type)) {
    return managed::return_object(create_primitive_object(primitive_type));
}

RADICAL_ICALL("UnityEngine.GameObject::CreatePrimitive(UnityEngine.PrimitiveType)", Il2CppObject*,
              game_object_create_primitive_direct, (int32_t primitive_type)) {
    return managed::wrapper_of(create_primitive_object(primitive_type));
}

static Component* add_component_with_type(intptr_t self, Il2CppReflectionType* type) {
    GameObject* go = object_cast<GameObject>(self);
    Il2CppClass* klass = class_of(type);
    if (!klass || managed::is_subclass(klass, managed::classes.mono_behaviour))
        RLOG("objects", "AddComponent(%s) on '%s'", klass ? managed::class_full_name(klass).c_str() : "null",
             go ? go->name.c_str() : "?");
    return player::add_component(go, klass);
}

RADICAL_ICALL("UnityEngine.GameObject::Internal_AddComponentWithType_Injected(System.IntPtr,System.Type)", intptr_t,
              game_object_add_component, (intptr_t self, Il2CppReflectionType* type)) {
    return managed::return_object(add_component_with_type(self, type));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentFastPath_Injected(System.IntPtr,System.Type,System.IntPtr)", void,
              game_object_get_component_fast_path, (intptr_t self, Il2CppReflectionType* type, intptr_t one_further)) {
    get_component_fast_path(self, type, one_further);
}

RADICAL_ICALL("UnityEngine.GameObject::TryGetComponentFastPath_Injected(System.IntPtr,System.Type,System.IntPtr)", void,
              game_object_try_get_component_fast_path, (intptr_t self, Il2CppReflectionType* type, intptr_t one_further)) {
    get_component_fast_path(self, type, one_further);
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponent_Injected(System.IntPtr,System.Type)", intptr_t, game_object_get_component,
              (intptr_t self, Il2CppReflectionType* type)) {
    return managed::return_object(player::get_component(game_object_of(self), class_of(type)));
}

RADICAL_ICALL("UnityEngine.GameObject::TryGetComponentInternal_Injected(System.IntPtr,System.Type)", intptr_t,
              game_object_try_get_component_internal, (intptr_t self, Il2CppReflectionType* type)) {
    return managed::return_object(player::get_component(game_object_of(self), class_of(type)));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentByName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, game_object_get_component_by_name, (intptr_t self, ManagedSpanWrapper* name)) {
    return managed::return_object(player::get_component_by_name(game_object_of(self), managed::to_utf8(name)));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentInChildren_Injected(System.IntPtr,System.Type,System.Boolean)",
              intptr_t, game_object_get_component_in_children,
              (intptr_t self, Il2CppReflectionType* type, bool include_inactive)) {
    return managed::return_object(
        player::get_component_in_children(game_object_of(self), class_of(type), include_inactive));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentInParent_Injected(System.IntPtr,System.Type,System.Boolean)",
              intptr_t, game_object_get_component_in_parent,
              (intptr_t self, Il2CppReflectionType* type, bool include_inactive)) {
    return managed::return_object(
        player::get_component_in_parent(game_object_of(self), class_of(type), include_inactive));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentsInternal_Injected(System.IntPtr,System.Type,System.Boolean,System.Boolean,System.Boolean,System.Boolean,System.Object)",
              Il2CppArray*, game_object_get_components_internal,
              (intptr_t self, Il2CppReflectionType* type, bool use_search_type_as_array_return_type, bool recursive,
               bool include_inactive, bool reverse, Il2CppObject* result_list)) {
    Il2CppClass* k = class_of(type);
    player::ComponentBuffer out;
    player::get_components(game_object_of(self), k, recursive, include_inactive, reverse, out);
    return return_components(out.data(), out.size(), k, use_search_type_as_array_return_type, result_list);
}

RADICAL_ICALL("UnityEngine.GameObject::SetActive_Injected(System.IntPtr,System.Boolean)", void, game_object_set_active,
              (intptr_t self, bool value)) {
    GameObject* go = object_cast<GameObject>(self);
    if (!profile::enabled()) return player::set_active(go, value);
    // RADICAL_PROFILE: which activations are slow (the outermost SetActive only).
    static int depth = 0;
    const double t0 = platform::now();
    depth++;
    player::set_active(go, value);
    depth--;
    const double ms = (platform::now() - t0) * 1000.0;
    if (depth == 0 && ms >= 10.0 && go && !go->is_destroyed())
        RLOG("player", "SetActive(%s) on '%s' took %.1f ms", value ? "true" : "false", go->name.c_str(), ms);
}

RADICAL_ICALL("UnityEngine.GameObject::SetActiveRecursively_Injected(System.IntPtr,System.Boolean)", void,
              game_object_set_active_recursively, (intptr_t self, bool state)) {
    player::set_active(object_cast<GameObject>(self), state);
}

RADICAL_ICALL("UnityEngine.GameObject::get_transform_Injected(System.IntPtr)", intptr_t, game_object_get_transform,
              (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return managed::return_object(go ? go->transform() : nullptr);
}

RADICAL_ICALL("UnityEngine.GameObject::get_activeSelf_Injected(System.IntPtr)", bool, game_object_get_active_self,
              (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return go && go->active_self();
}

RADICAL_ICALL("UnityEngine.GameObject::get_activeInHierarchy_Injected(System.IntPtr)", bool,
              game_object_get_active_in_hierarchy, (intptr_t self)) {
    return player::active_in_hierarchy_for_scripts(object_cast<GameObject>(self));
}

// The obsolete GameObject.active: Unity 6.3 answers it with activeInHierarchy, and sets it as SetActive.
RADICAL_ICALL("UnityEngine.GameObject::get_active_Injected(System.IntPtr)", bool, game_object_get_active, (intptr_t self)) {
    return player::active_in_hierarchy_for_scripts(object_cast<GameObject>(self));
}

RADICAL_ICALL("UnityEngine.GameObject::set_active_Injected(System.IntPtr,System.Boolean)", void, game_object_set_active_obsolete,
              (intptr_t self, bool value)) {
    player::set_active(object_cast<GameObject>(self), value);
}

// --- Tags: a GameObject's tag, by name (scenes load it from the TagManager's list) ---------------

RADICAL_ICALL("UnityEngine.GameObject::get_tag_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              game_object_get_tag, (intptr_t self, ManagedSpanWrapper* ret)) {
    GameObject* go = object_cast<GameObject>(self);
    managed::set_out_string(ret, go ? go->tag() : tag_from_id(0));
}

RADICAL_ICALL("UnityEngine.GameObject::set_tag_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              game_object_set_tag, (intptr_t self, ManagedSpanWrapper* value)) {
    if (GameObject* go = object_cast<GameObject>(self)) go->set_tag(managed::SpanUtf8(value).view());
}

RADICAL_ICALL("UnityEngine.GameObject::CompareTag_Internal_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, game_object_compare_tag, (intptr_t self, ManagedSpanWrapper* tag)) {
    GameObject* go = object_cast<GameObject>(self);
    return go && tag_matches(go->tag_id(), managed::SpanUtf8(tag).view());
}

// TagHandle (Unity 6's CompareTag(TagHandle)): non-inserting lookup; unknown tags map to ~0u (never matches).
RADICAL_ICALL("UnityEngine.TagHandle::ExtractTagThrowing_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", uint32_t,
              tag_handle_extract, (ManagedSpanWrapper* tag)) {
    const int32_t id = find_tag_id(managed::SpanUtf8(tag).view());
    return id >= 0 ? uint32_t(id) : ~uint32_t(0);
}

RADICAL_ICALL("UnityEngine.GameObject::CompareTagHandle_Internal_Injected(System.IntPtr,UnityEngine.TagHandle&)", bool,
              game_object_compare_tag_handle, (intptr_t self, uint32_t* handle)) {
    GameObject* go = object_cast<GameObject>(self);
    return go && handle && uint32_t(go->tag_id()) == *handle;
}

// --- LayerMask: the TagManager's 32 layer names ------------------------------------------------

RADICAL_ICALL("UnityEngine.LayerMask::NameToLayer_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              layer_mask_name_to_layer, (ManagedSpanWrapper * name)) {
    return assets::name_to_layer(assets::settings(), managed::SpanUtf8(name).view());
}

RADICAL_ICALL("UnityEngine.LayerMask::LayerToName_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              layer_mask_layer_to_name, (int32_t layer, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, assets::layer_to_name(assets::settings(), layer));
}

// GameObject.SendMessage(methodName, value, options) (player::send_message). Rubinite's SpriteSlicer2D tells sliced
// sprites so; I2 Localization's EventCallback calls its targets with it.
RADICAL_ICALL("UnityEngine.GameObject::SendMessage_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)",
              void, game_object_send_message, (intptr_t self, ManagedSpanWrapper* name, Il2CppObject* value, int32_t options)) {
    player::send_message(game_object_of(self), managed::to_utf8(name), value, options);
}

namespace {
// BroadcastMessage: the GameObject and every descendant; SendMessageUpwards: it and every ancestor. A receiver
// anywhere satisfies RequireReceiver, which is checked once over the whole walk, as Unity does.
bool broadcast_message(GameObject* go, const std::string& name, Il2CppObject* value) {
    if (!go) return false;
    bool received = player::send_message(go, name, value, 1);
    if (Transform* t = go->transform()) {
        std::vector<int32_t> children;
        for (Transform* c : t->children)
            if (c && c->game_object) children.push_back(c->game_object->instance_id);
        for (int32_t id : children)
            received |= broadcast_message(fast_object_cast<GameObject>(find_object(id)), name, value);
    }
    return received;
}

void message_walk(GameObject* go, const std::string& name, Il2CppObject* value, int32_t options, bool upwards) {
    if (go && go->persistent_asset) return;  // an asset: no one gets it, and no error (player::send_message)
    bool received = false;
    if (upwards) {
        std::vector<int32_t> ancestors;
        for (GameObject* g = go; g;) {
            ancestors.push_back(g->instance_id);
            Transform* t = g->transform();
            g = t && t->parent ? t->parent->game_object : nullptr;
        }
        for (int32_t id : ancestors)
            if (auto* g = fast_object_cast<GameObject>(find_object(id)))
                received |= player::send_message(g, name, value, 1);
    } else {
        received = broadcast_message(go, name, value);
    }
    if (!received && options == 0) player::log_no_receiver(name);
}

GameObject* component_game_object(intptr_t self) {
    Component* c = object_cast<Component>(self);
    return c ? c->game_object : nullptr;
}
}  // namespace

RADICAL_ICALL("UnityEngine.GameObject::BroadcastMessage_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)",
              void, game_object_broadcast_message, (intptr_t self, ManagedSpanWrapper* name, Il2CppObject* value, int32_t options)) {
    message_walk(game_object_of(self), managed::to_utf8(name), value, options, false);
}

RADICAL_ICALL("UnityEngine.GameObject::SendMessageUpwards_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)",
              void, game_object_send_message_upwards, (intptr_t self, ManagedSpanWrapper* name, Il2CppObject* value, int32_t options)) {
    message_walk(game_object_of(self), managed::to_utf8(name), value, options, true);
}

RADICAL_ICALL("UnityEngine.Component::SendMessage_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)",
              void, component_send_message, (intptr_t self, ManagedSpanWrapper* name, Il2CppObject* value, int32_t options)) {
    player::send_message(component_game_object(self), managed::to_utf8(name), value, options);
}

RADICAL_ICALL("UnityEngine.Component::BroadcastMessage_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)",
              void, component_broadcast_message, (intptr_t self, ManagedSpanWrapper* name, Il2CppObject* value, int32_t options)) {
    message_walk(component_game_object(self), managed::to_utf8(name), value, options, false);
}

RADICAL_ICALL("UnityEngine.Component::SendMessageUpwards_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)",
              void, component_send_message_upwards, (intptr_t self, ManagedSpanWrapper* name, Il2CppObject* value, int32_t options)) {
    message_walk(component_game_object(self), managed::to_utf8(name), value, options, true);
}

RADICAL_ICALL("UnityEngine.GameObject::get_layer_Injected(System.IntPtr)", int32_t, game_object_get_layer, (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return go ? go->layer : 0;
}

RADICAL_ICALL("UnityEngine.GameObject::set_layer_Injected(System.IntPtr,System.Int32)", void, game_object_set_layer,
              (intptr_t self, int32_t layer)) {
    if (GameObject* go = object_cast<GameObject>(self)) {
        if (go->layer != layer) {
            go->layer = layer;
            bump_layer_generation_for(go);
        }
    }
}

RADICAL_ICALL("UnityEngine.GameObject::get_scene_Injected(System.IntPtr,UnityEngine.SceneManagement.Scene&)", void,
              game_object_get_scene, (intptr_t self, int32_t* ret)) {
    if (!ret) return;
    GameObject* go = object_cast<GameObject>(self);
    *ret = go ? go->scene_handle : 0;
}

RADICAL_ICALL("UnityEngine.GameObject::get_isStatic_Injected(System.IntPtr)", bool, game_object_get_is_static,
              (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return go && go->is_static;
}

RADICAL_ICALL("UnityEngine.GameObject::set_isStatic_Injected(System.IntPtr,System.Boolean)", void,
              game_object_set_is_static, (intptr_t self, bool value)) {
    if (GameObject* go = object_cast<GameObject>(self)) go->is_static = value;
}

// --- Component, Behaviour, MonoBehaviour -------------------------------------------------

RADICAL_ICALL("UnityEngine.Component::get_gameObject_Injected(System.IntPtr)", intptr_t, component_get_game_object,
              (intptr_t self)) {
    Component* c = object_cast<Component>(self);
    return managed::return_object(c ? c->game_object : nullptr);
}

RADICAL_ICALL("UnityEngine.Component::get_transform_Injected(System.IntPtr)", intptr_t, component_get_transform,
              (intptr_t self)) {
    Component* c = object_cast<Component>(self);
    return managed::return_object(c && c->game_object ? c->game_object->transform() : nullptr);
}

RADICAL_ICALL("UnityEngine.Component::GetComponentFastPath_Injected(System.IntPtr,System.Type,System.IntPtr)", void,
              component_get_component_fast_path, (intptr_t self, Il2CppReflectionType* type, intptr_t one_further)) {
    get_component_fast_path(self, type, one_further);
}

RADICAL_ICALL("UnityEngine.Component::GetComponent_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, component_get_component_by_name, (intptr_t self, ManagedSpanWrapper* type_name)) {
    return managed::return_object(player::get_component_by_name(game_object_of(self), managed::to_utf8(type_name)));
}

RADICAL_ICALL("UnityEngine.Component::GetComponentsForListInternal_Injected(System.IntPtr,System.Type,System.Object)",
              void, component_get_components_for_list,
              (intptr_t self, Il2CppReflectionType* search_type, Il2CppObject* result_list)) {
    Il2CppClass* k = class_of(search_type);
    player::ComponentBuffer out;
    player::get_components(game_object_of(self), k, false, true, false, out);
    return_components(out.data(), out.size(), k, false, result_list);
}

// A Behaviour's enabled state: Behaviour::enabled, or for an engine Behaviour Radical doesn't model, its Placeholder's
// (Placeholder::enabled, -1 for a placeholder that isn't a Behaviour). One object lookup and class_id tests, no RTTI:
// these run for every enabled / isActiveAndEnabled read a script makes.
struct BehaviourEnabled {
    Component* component = nullptr;  // null: not a Behaviour (or a destroyed one)
    int8_t* placeholder_enabled = nullptr;
    bool* enabled = nullptr;
    bool get() const { return placeholder_enabled ? *placeholder_enabled != 0 : *enabled; }
};

static BehaviourEnabled behaviour_enabled(intptr_t self) {
    BehaviourEnabled out;
    Object* o = object_from_ptr(self);
    if (Placeholder* p = fast_object_cast<Placeholder>(o)) {
        if (p->enabled >= 0) out.component = p, out.placeholder_enabled = &p->enabled;
    } else if (Behaviour* b = fast_object_cast<Behaviour>(o)) {
        out.component = b, out.enabled = &b->enabled;
    }
    return out;
}

RADICAL_ICALL("UnityEngine.Behaviour::get_enabled_Injected(System.IntPtr)", bool, behaviour_get_enabled, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    if (!o) return false;
    if (__builtin_expect(class_is_behaviour_base(o->class_id), 1)) return static_cast<Behaviour*>(o)->enabled;
    if (o->class_id == ClassID::Placeholder) return static_cast<Placeholder*>(o)->enabled > 0;
    return false;
}

RADICAL_ICALL("UnityEngine.Behaviour::set_enabled_Injected(System.IntPtr,System.Boolean)", void, behaviour_set_enabled,
              (intptr_t self, bool enabled)) {
    const BehaviourEnabled e = behaviour_enabled(self);
    if (e.placeholder_enabled) {
        *e.placeholder_enabled = enabled ? 1 : 0;
        return;
    }
    player::set_behaviour_enabled(static_cast<Behaviour*>(e.component), enabled);
}

RADICAL_ICALL("UnityEngine.Behaviour::get_isActiveAndEnabled_Injected(System.IntPtr)", bool,
              behaviour_get_is_active_and_enabled, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    if (!o) return false;
    if (__builtin_expect(class_is_behaviour_base(o->class_id), 1)) {
        auto* b = static_cast<Behaviour*>(o);
        return b->enabled && player::active_in_hierarchy_for_scripts(b->game_object);
    }
    if (o->class_id == ClassID::Placeholder) {
        auto* p = static_cast<Placeholder*>(o);
        return p->enabled > 0 && player::active_in_hierarchy_for_scripts(p->game_object);
    }
    return false;
}

// Earlier Unity bindings pass managed objects directly. Return the wrapper itself, never Unity 6's GCHandle.
static Il2CppObject* instantiate_direct(Il2CppObject* original, Il2CppObject* parent, bool world_position_stays,
                                       Vector3* pos = nullptr, Quaternion* rot = nullptr) {
    return managed::wrapper_of(player::instantiate(object_from_ptr(managed::cached_ptr(original)),
                                                   object_cast<Transform>(managed::cached_ptr(parent)),
                                                   world_position_stays, pos, rot));
}

RADICAL_ICALL("UnityEngine.Object::Internal_CloneSingle(UnityEngine.Object)", Il2CppObject*, object_clone_single_direct,
              (Il2CppObject* original)) {
    return instantiate_direct(original, nullptr, false);
}

RADICAL_ICALL("UnityEngine.Object::Internal_CloneSingleWithParent(UnityEngine.Object,UnityEngine.Transform,System.Boolean)",
              Il2CppObject*, object_clone_single_with_parent_direct,
              (Il2CppObject* original, Il2CppObject* parent, bool world_position_stays)) {
    return instantiate_direct(original, parent, world_position_stays);
}

RADICAL_ICALL("UnityEngine.Object::Internal_InstantiateSingle_Injected(UnityEngine.Object,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              Il2CppObject*, object_instantiate_single_direct, (Il2CppObject* original, Vector3* pos, Quaternion* rot)) {
    return instantiate_direct(original, nullptr, false, pos, rot);
}

RADICAL_ICALL("UnityEngine.Object::Internal_InstantiateSingleWithParent_Injected(UnityEngine.Object,UnityEngine.Transform,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              Il2CppObject*, object_instantiate_single_with_parent_direct,
              (Il2CppObject* original, Il2CppObject* parent, Vector3* pos, Quaternion* rot)) {
    return instantiate_direct(original, parent, false, pos, rot);
}

static ManagedSpanWrapper name_span(Il2CppString* name) {
    if (!name) return {};
    return {il2cpp::il2cpp_string_chars(name), il2cpp::il2cpp_string_length(name)};
}

RADICAL_ICALL("UnityEngine.Object::GetName(UnityEngine.Object)", Il2CppString*, object_get_name_direct,
              (Il2CppObject* self)) {
    Object* o = object_from_ptr(managed::cached_ptr(self));
    const auto name = o ? o->effective_name().view() : std::string_view{};
    return il2cpp::il2cpp_string_new_len(name.empty() ? "" : name.data(), uint32_t(name.size()));
}

RADICAL_ICALL("UnityEngine.Object::SetName(UnityEngine.Object,System.String)", void, object_set_name_direct,
              (Il2CppObject* self, Il2CppString* name)) {
    auto span = name_span(name);
    object_set_name(managed::cached_ptr(self), &span);
}

RADICAL_DIRECT_PROP("UnityEngine.Object", hideFlags, int32_t, "UnityEngine.HideFlags", object_get_hide_flags,
                    object_set_hide_flags)
RADICAL_DIRECT_VOID1("UnityEngine.Object::Destroy(UnityEngine.Object,System.Single)", object_destroy_direct,
                     object_destroy, float)
RADICAL_DIRECT_VOID1("UnityEngine.Object::DestroyImmediate(UnityEngine.Object,System.Boolean)",
                     object_destroy_immediate_direct, object_destroy_immediate, bool)
RADICAL_DIRECT_VOID0("UnityEngine.Object::DontDestroyOnLoad(UnityEngine.Object)", object_keep_direct,
                     object_dont_destroy_on_load)

RADICAL_ICALL("UnityEngine.GameObject::get_tag()", Il2CppString*, game_object_tag_direct, (Il2CppObject* self)) {
    auto* go = object_cast<GameObject>(managed::cached_ptr(self));
    return il2cpp::il2cpp_string_new((go ? go->tag() : tag_from_id(0)).c_str());
}

RADICAL_ICALL("UnityEngine.GameObject::set_tag(System.String)", void, game_object_set_tag_direct,
              (Il2CppObject* self, Il2CppString* tag)) {
    auto span = name_span(tag);
    game_object_set_tag(managed::cached_ptr(self), &span);
}

RADICAL_ICALL("UnityEngine.GameObject::CompareTag(System.String)", bool, game_object_compare_tag_direct,
              (Il2CppObject* self, Il2CppString* tag)) {
    auto span = name_span(tag);
    return game_object_compare_tag(managed::cached_ptr(self), &span);
}

RADICAL_DIRECT_PROP("UnityEngine.GameObject", layer, int32_t, "System.Int32", game_object_get_layer,
                    game_object_set_layer)

RADICAL_ICALL("UnityEngine.LayerMask::NameToLayer(System.String)", int32_t, layer_mask_name_to_layer_direct,
              (Il2CppString* name)) {
    auto span = name_span(name);
    return layer_mask_name_to_layer(&span);
}

RADICAL_ICALL("UnityEngine.LayerMask::LayerToName(System.Int32)", Il2CppString*, layer_mask_layer_to_name_direct,
              (int32_t layer)) {
    return il2cpp::il2cpp_string_new(assets::layer_to_name(assets::settings(), layer).c_str());
}

RADICAL_ICALL("UnityEngine.GameObject::Internal_CreateGameObject(UnityEngine.GameObject,System.String)", void,
              game_object_create_direct, (Il2CppObject* self, Il2CppString* name)) {
    // The constructor supplies the unbound wrapper. A null name requests the default, an empty one does not.
    if (!self || managed::cached_ptr(self)) return;
    auto span = name_span(name);
    game_object_create(self, &span);
}

RADICAL_DIRECT_CALL1_OBJ("UnityEngine.GameObject::Internal_AddComponentWithType(System.Type)",
                         game_object_add_component_direct, add_component_with_type, Il2CppReflectionType*)
RADICAL_DIRECT_VOID1("UnityEngine.GameObject::SetActive(System.Boolean)", game_object_set_active_direct,
                     game_object_set_active, bool)
RADICAL_DIRECT_VOID1("UnityEngine.GameObject::SetActiveRecursively(System.Boolean)",
                     game_object_set_active_recursively_direct, game_object_set_active_recursively, bool)
RADICAL_DIRECT_GET("UnityEngine.GameObject::get_activeSelf()", bool, game_object_active_self_direct,
                   game_object_get_active_self)
RADICAL_DIRECT_GET("UnityEngine.GameObject::get_activeInHierarchy()", bool, game_object_active_hierarchy_direct,
                   game_object_get_active_in_hierarchy)
RADICAL_DIRECT_PROP("UnityEngine.GameObject", active, bool, "System.Boolean", game_object_get_active,
                    game_object_set_active_obsolete)
RADICAL_DIRECT_PROP("UnityEngine.GameObject", isStatic, bool, "System.Boolean", game_object_get_is_static,
                    game_object_set_is_static)
RADICAL_DIRECT_GET("UnityEngine.GameObject::get_isStaticBatchable()", bool, game_object_get_is_static_batchable_direct,
                   game_object_get_is_static)
RADICAL_DIRECT_VOID1("UnityEngine.GameObject::get_scene_Injected(UnityEngine.SceneManagement.Scene&)",
                     game_object_get_scene_direct, game_object_get_scene, int32_t*)
RADICAL_ICALL("UnityEngine.Component::get_gameObject()", Il2CppObject*, component_game_object_direct,
              (Il2CppObject* self)) {
    Component* c = object_cast<Component>(managed::cached_ptr(self));
    return managed::wrapper_of(c ? c->game_object : nullptr);
}

RADICAL_ICALL("UnityEngine.Component::get_transform()", Il2CppObject*, component_transform_direct,
              (Il2CppObject* self)) {
    Component* c = object_cast<Component>(managed::cached_ptr(self));
    GameObject* go = c ? c->game_object : nullptr;
    return managed::wrapper_of(go ? go->transform() : nullptr);
}

RADICAL_ICALL("UnityEngine.GameObject::get_transform()", Il2CppObject*, game_object_transform_direct,
              (Il2CppObject* self)) {
    GameObject* go = object_cast<GameObject>(managed::cached_ptr(self));
    return managed::wrapper_of(go ? go->transform() : nullptr);
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponent(System.Type)", Il2CppObject*, game_object_component_direct,
              (Il2CppObject* self, Il2CppReflectionType* type)) {
    return managed::wrapper_of(player::get_component(game_object_of(managed::cached_ptr(self)), class_of(type)));
}

RADICAL_ICALL("UnityEngine.GameObject::TryGetComponentInternal(System.Type)", Il2CppObject*,
              game_object_try_get_component_direct, (Il2CppObject* self, Il2CppReflectionType* type)) {
    return managed::wrapper_of(player::get_component(game_object_of(managed::cached_ptr(self)), class_of(type)));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentByName(System.String)", Il2CppObject*,
              game_object_get_component_by_name_direct, (Il2CppObject* self, Il2CppString* type)) {
    return managed::wrapper_of(player::get_component_by_name(game_object_of(managed::cached_ptr(self)),
                                                             managed::to_utf8(type)));
}

RADICAL_ICALL("UnityEngine.Component::GetComponent(System.String)", Il2CppObject*, component_get_component_by_name_direct,
              (Il2CppObject* self, Il2CppString* type)) {
    return managed::wrapper_of(player::get_component_by_name(game_object_of(managed::cached_ptr(self)),
                                                             managed::to_utf8(type)));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentInChildren(System.Type,System.Boolean)", Il2CppObject*,
              game_object_component_in_children_direct, (Il2CppObject* self, Il2CppReflectionType* type, bool inactive)) {
    return managed::wrapper_of(
        player::get_component_in_children(game_object_of(managed::cached_ptr(self)), class_of(type), inactive));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentInParent(System.Type,System.Boolean)", Il2CppObject*,
              game_object_component_in_parent_direct, (Il2CppObject* self, Il2CppReflectionType* type, bool inactive)) {
    return managed::wrapper_of(
        player::get_component_in_parent(game_object_of(managed::cached_ptr(self)), class_of(type), inactive));
}

RADICAL_ICALL("UnityEngine.GameObject::GetComponentInParent(System.Type)", Il2CppObject*,
              game_object_component_in_parent_legacy, (Il2CppObject* self, Il2CppReflectionType* type)) {
    return game_object_component_in_parent_direct(self, type, false);
}

RADICAL_DIRECT_VOID2("UnityEngine.Component::GetComponentFastPath(System.Type,System.IntPtr)",
                     component_get_fast_direct, get_component_fast_path, Il2CppReflectionType*, intptr_t)
RADICAL_DIRECT_VOID2("UnityEngine.Component::GetComponentsForListInternal(System.Type,System.Object)",
                     component_list_direct, component_get_components_for_list, Il2CppReflectionType*, Il2CppObject*)
RADICAL_DIRECT_VOID2("UnityEngine.GameObject::GetComponentFastPath(System.Type,System.IntPtr)",
                     game_object_get_fast_direct, get_component_fast_path, Il2CppReflectionType*, intptr_t)
RADICAL_DIRECT_VOID2("UnityEngine.GameObject::TryGetComponentFastPath(System.Type,System.IntPtr)",
                     game_object_try_get_fast_direct, get_component_fast_path, Il2CppReflectionType*, intptr_t)

RADICAL_ICALL("UnityEngine.GameObject::GetComponentsInternal(System.Type,System.Boolean,System.Boolean,System.Boolean,System.Boolean,System.Object)",
              Il2CppArray*, game_object_get_components_direct,
              (Il2CppObject* self, Il2CppReflectionType* type, bool typed, bool recursive, bool inactive,
               bool reverse, Il2CppObject* result)) {
    return game_object_get_components_internal(managed::cached_ptr(self), type, typed, recursive, inactive, reverse, result);
}

// game_object_of accepts both receiver types. Only the receiver has to be unwrapped.
RADICAL_ICALL("UnityEngine.GameObject::SendMessage(System.String,System.Object,UnityEngine.SendMessageOptions)",
              void, game_object_send_message_direct, (Il2CppObject* self, Il2CppString* name, Il2CppObject* value, int32_t options)) {
    player::send_message(game_object_of(managed::cached_ptr(self)), managed::to_utf8(name), value, options);
}

RADICAL_ICALL("UnityEngine.GameObject::SendMessageUpwards(System.String,System.Object,UnityEngine.SendMessageOptions)",
              void, game_object_send_message_upwards_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppObject* value, int32_t options)) {
    message_walk(game_object_of(managed::cached_ptr(self)), managed::to_utf8(name), value, options, true);
}

RADICAL_ICALL("UnityEngine.GameObject::BroadcastMessage(System.String,System.Object,UnityEngine.SendMessageOptions)",
              void, game_object_broadcast_message_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppObject* value, int32_t options)) {
    message_walk(game_object_of(managed::cached_ptr(self)), managed::to_utf8(name), value, options, false);
}

RADICAL_ICALL("UnityEngine.Component::SendMessage(System.String,System.Object,UnityEngine.SendMessageOptions)",
              void, component_send_message_direct, (Il2CppObject* self, Il2CppString* name, Il2CppObject* value, int32_t options)) {
    game_object_send_message_direct(self, name, value, options);
}

RADICAL_ICALL("UnityEngine.Component::SendMessageUpwards(System.String,System.Object,UnityEngine.SendMessageOptions)",
              void, component_send_message_upwards_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppObject* value, int32_t options)) {
    game_object_send_message_upwards_direct(self, name, value, options);
}

RADICAL_ICALL("UnityEngine.Component::BroadcastMessage(System.String,System.Object,UnityEngine.SendMessageOptions)",
              void, component_broadcast_message_direct,
              (Il2CppObject* self, Il2CppString* name, Il2CppObject* value, int32_t options)) {
    game_object_broadcast_message_direct(self, name, value, options);
}

RADICAL_DIRECT_GET("UnityEngine.Behaviour::get_enabled()", bool, behaviour_enabled_direct, behaviour_get_enabled)
RADICAL_DIRECT_SET("UnityEngine.Behaviour::set_enabled(System.Boolean)", behaviour_set_enabled_direct,
                   behaviour_set_enabled, bool)
RADICAL_DIRECT_GET("UnityEngine.Behaviour::get_isActiveAndEnabled()", bool, behaviour_active_direct,
                   behaviour_get_is_active_and_enabled)

RADICAL_ICALL("UnityEngine.MonoBehaviour::IsObjectMonoBehaviour_Injected(System.IntPtr)", bool, mono_behaviour_is,
              (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o && o->class_id == ClassID::MonoBehaviour;
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::get_didAwake_Injected(System.IntPtr)", bool, mono_behaviour_did_awake,
              (intptr_t self)) {
    auto* mb = object_cast<MonoBehaviour>(self);
    return mb && mb->did_awake;
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::get_didStart_Injected(System.IntPtr)", bool, mono_behaviour_did_start,
              (intptr_t self)) {
    auto* mb = object_cast<MonoBehaviour>(self);
    return mb && mb->did_start;
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::set_useGUILayout(System.Boolean)", void, mono_behaviour_set_use_gui_layout,
              (Il2CppObject* /*self*/, bool /*value*/)) {}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StartCoroutineManaged2_Injected(System.IntPtr,System.Collections.IEnumerator)",
              Il2CppObject*, mono_behaviour_start_coroutine2, (intptr_t self, Il2CppObject* enumerator)) {
    return player::start_coroutine(object_cast<MonoBehaviour>(self), enumerator);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StartCoroutineManaged_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object)",
              Il2CppObject*, mono_behaviour_start_coroutine_name,
              (intptr_t self, ManagedSpanWrapper* method_name, Il2CppObject* value)) {
    return player::start_coroutine_by_name(object_cast<MonoBehaviour>(self), managed::to_utf8(method_name), value);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StopCoroutineManaged_Injected(System.IntPtr,System.IntPtr)", void,
              mono_behaviour_stop_coroutine_ptr, (intptr_t self, intptr_t coroutine_ptr)) {
    player::stop_coroutine_ptr(object_cast<MonoBehaviour>(self), coroutine_ptr);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged_Injected(System.IntPtr,System.Collections.IEnumerator)",
              void, mono_behaviour_stop_coroutine_enum, (intptr_t self, Il2CppObject* enumerator)) {
    player::stop_coroutine_enumerator(object_cast<MonoBehaviour>(self), enumerator);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StopCoroutine_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, mono_behaviour_stop_coroutine_name, (intptr_t self, ManagedSpanWrapper* method_name)) {
    player::stop_coroutine_name(object_cast<MonoBehaviour>(self), managed::to_utf8(method_name));
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StopAllCoroutines_Injected(System.IntPtr)", void,
              mono_behaviour_stop_all_coroutines, (intptr_t self)) {
    player::stop_all_coroutines(object_cast<MonoBehaviour>(self));
}

RADICAL_ICALL("UnityEngine.Coroutine::ReleaseCoroutine(System.IntPtr)", void, coroutine_release, (intptr_t ptr)) {
    player::release_coroutine_ptr(ptr);
}

// Unity 2020 passes managed wrappers and strings directly. Only the owner is a UnityEngine.Object.
RADICAL_DIRECT_CALL0("UnityEngine.MonoBehaviour::IsObjectMonoBehaviour(UnityEngine.Object)", bool,
                     mono_behaviour_is_direct, mono_behaviour_is)
RADICAL_DIRECT_CALL1("UnityEngine.MonoBehaviour::StartCoroutineManaged2(System.Collections.IEnumerator)", Il2CppObject*,
                     mono_behaviour_start_coroutine2_direct, mono_behaviour_start_coroutine2, Il2CppObject*)

RADICAL_ICALL("UnityEngine.MonoBehaviour::StartCoroutineManaged(System.String,System.Object)", Il2CppObject*,
              mono_behaviour_start_coroutine_name_direct,
              (Il2CppObject* self, Il2CppString* method_name, Il2CppObject* value)) {
    return player::start_coroutine_by_name(object_cast<MonoBehaviour>(managed::cached_ptr(self)),
                                           managed::to_utf8(method_name), value);
}

// A null owner is a wildcard for the scheduler's targeted stops. A dead wrapper must never select another owner.
RADICAL_ICALL("UnityEngine.MonoBehaviour::StopCoroutineManaged(UnityEngine.Coroutine)", void,
              mono_behaviour_stop_coroutine_direct, (Il2CppObject* self, Il2CppObject* coroutine)) {
    auto* owner = object_cast<MonoBehaviour>(managed::cached_ptr(self));
    if (!owner || !coroutine) return;
    auto* cls = il2cpp::il2cpp_object_get_class(coroutine);
    if (auto* field = il2cpp::il2cpp_class_get_field_from_name(cls, "m_Ptr")) {
        intptr_t id = 0;
        il2cpp::il2cpp_field_get_value(coroutine, field, &id);
        player::stop_coroutine_ptr(owner, id);
    }
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged(System.Collections.IEnumerator)", void,
              mono_behaviour_stop_coroutine_enum_direct, (Il2CppObject* self, Il2CppObject* enumerator)) {
    if (auto* owner = object_cast<MonoBehaviour>(managed::cached_ptr(self)))
        player::stop_coroutine_enumerator(owner, enumerator);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::StopCoroutine(System.String)", void,
              mono_behaviour_stop_coroutine_name_direct, (Il2CppObject* self, Il2CppString* method_name)) {
    if (auto* owner = object_cast<MonoBehaviour>(managed::cached_ptr(self)))
        player::stop_coroutine_name(owner, managed::to_utf8(method_name));
}

RADICAL_DIRECT_VOID0("UnityEngine.MonoBehaviour::StopAllCoroutines()", mono_behaviour_stop_all_coroutines_direct,
                     mono_behaviour_stop_all_coroutines)

RADICAL_ICALL("UnityEngine.MonoBehaviour::InvokeDelayed_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Single)",
              void, mono_behaviour_invoke_delayed,
              (intptr_t self, ManagedSpanWrapper* method_name, float time, float repeat_rate)) {
    player::invoke_delayed(object_cast<MonoBehaviour>(self), managed::to_utf8(method_name), time, repeat_rate);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::CancelInvoke_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, mono_behaviour_cancel_invoke, (intptr_t self, ManagedSpanWrapper* method_name)) {
    player::cancel_invoke(object_cast<MonoBehaviour>(self), managed::to_utf8(method_name));
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::Internal_CancelInvokeAll_Injected(System.IntPtr)", void,
              mono_behaviour_cancel_invoke_all, (intptr_t self)) {
    player::cancel_invoke(object_cast<MonoBehaviour>(self));
}

// MonoBehaviour.destroyCancellationToken made its CancellationTokenSource: cancel it when the script is destroyed
// (player.cpp, MonoBehaviour.RaiseCancellation). UniTask's GetCancellationTokenOnDestroy stops its loops through it.
RADICAL_ICALL("UnityEngine.MonoBehaviour::OnCancellationTokenCreated_Injected(System.IntPtr)", void,
              mono_behaviour_on_cancellation_token_created, (intptr_t self)) {
    player::note_cancellation_token_created(object_cast<MonoBehaviour>(self));
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::IsInvoking_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, mono_behaviour_is_invoking, (intptr_t self, ManagedSpanWrapper* method_name)) {
    return player::is_invoking(object_cast<MonoBehaviour>(self), managed::to_utf8(method_name));
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::Internal_IsInvokingAll_Injected(System.IntPtr)", bool,
              mono_behaviour_is_invoking_all, (intptr_t self)) {
    return player::is_invoking(object_cast<MonoBehaviour>(self));
}

// Unity 2020 passes the script wrapper explicitly to these static calls.
RADICAL_ICALL("UnityEngine.MonoBehaviour::InvokeDelayed(UnityEngine.MonoBehaviour,System.String,System.Single,System.Single)",
              void, mono_behaviour_invoke_delayed_direct,
              (Il2CppObject* self, Il2CppString* method_name, float time, float repeat_rate)) {
    player::invoke_delayed(object_cast<MonoBehaviour>(managed::cached_ptr(self)), managed::to_utf8(method_name),
                           time, repeat_rate);
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::CancelInvoke(UnityEngine.MonoBehaviour,System.String)",
              void, mono_behaviour_cancel_invoke_direct, (Il2CppObject* self, Il2CppString* method_name)) {
    player::cancel_invoke(object_cast<MonoBehaviour>(managed::cached_ptr(self)), managed::to_utf8(method_name));
}

RADICAL_DIRECT_VOID0("UnityEngine.MonoBehaviour::Internal_CancelInvokeAll(UnityEngine.MonoBehaviour)",
                     mono_behaviour_cancel_invoke_all_direct, mono_behaviour_cancel_invoke_all)

RADICAL_ICALL("UnityEngine.MonoBehaviour::IsInvoking(UnityEngine.MonoBehaviour,System.String)",
              bool, mono_behaviour_is_invoking_direct, (Il2CppObject* self, Il2CppString* method_name)) {
    return player::is_invoking(object_cast<MonoBehaviour>(managed::cached_ptr(self)), managed::to_utf8(method_name));
}

RADICAL_DIRECT_CALL0("UnityEngine.MonoBehaviour::Internal_IsInvokingAll(UnityEngine.MonoBehaviour)", bool,
                     mono_behaviour_is_invoking_all_direct, mono_behaviour_is_invoking_all)

// --- Transform -----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Transform::get_position_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_position, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->position() : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Transform::set_position_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_set_position, (intptr_t self, Vector3* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->set_position(*value);
}

RADICAL_ICALL("UnityEngine.Transform::get_localPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_local_position, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = !t ? Vector3{} : t->class_id == ClassID::Transform ? t->local_position : t->effective_local_position();
}

RADICAL_ICALL("UnityEngine.Transform::set_localPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_set_local_position, (intptr_t self, Vector3* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->set_local_position(*value);
}

RADICAL_ICALL("UnityEngine.Transform::get_rotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_get_rotation, (intptr_t self, Quaternion* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->rotation() : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Transform::set_rotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_set_rotation, (intptr_t self, Quaternion* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->set_rotation(*value);
}

// Transform.LookAt(worldPosition, worldUp): forward toward the point, up as close to worldUp as it can be (up parallel
// to the direction: the shortest turn from z to it, as Quaternion.LookRotation does). A point at the transform's own
// position leaves the rotation as it was, as Unity's does.
RADICAL_ICALL("UnityEngine.Transform::Internal_LookAt_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, transform_look_at, (intptr_t self, const Vector3* world_position, const Vector3* world_up)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || !world_position || !world_up) return;
    const Vector3 forward = unity_math::sub(*world_position, t->position());
    if (unity_math::length(forward) <= 1e-5f) return;
    t->set_rotation(unity_math::look_rotation(forward, *world_up));
}

RADICAL_ICALL("UnityEngine.Transform::get_localRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_get_local_rotation, (intptr_t self, Quaternion* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->local_rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Transform::set_localRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_set_local_rotation, (intptr_t self, Quaternion* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->set_local_rotation(*value);
}

RADICAL_ICALL("UnityEngine.Transform::get_localScale_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_local_scale, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->local_scale : Vector3{1, 1, 1};
}

RADICAL_ICALL("UnityEngine.Transform::set_localScale_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_set_local_scale, (intptr_t self, Vector3* value)) {
    if (Transform* t = object_cast<Transform>(self)) {
        if (t->local_scale.x == value->x && t->local_scale.y == value->y && t->local_scale.z == value->z) return;
        t->local_scale = *value;
        t->mark_transform_changed();
    }
}

RADICAL_ICALL("UnityEngine.Transform::get_lossyScale_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_lossy_scale, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->lossy_scale() : Vector3{1, 1, 1};
}

RADICAL_ICALL("UnityEngine.Transform::GetParent_Injected(System.IntPtr)", intptr_t, transform_get_parent,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    return managed::return_object(t ? t->parent : nullptr);
}

RADICAL_ICALL("UnityEngine.Transform::SetParent_Injected(System.IntPtr,System.IntPtr,System.Boolean)", void,
              transform_set_parent, (intptr_t self, intptr_t parent, bool world_position_stays)) {
    Transform* t = object_cast<Transform>(self);
    if (!t) return;
    player::set_parent(t, object_cast<Transform>(parent), world_position_stays);
}

RADICAL_ICALL("UnityEngine.Transform::DetachChildren_Injected(System.IntPtr)", void, transform_detach_children,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || t->children.empty()) return;
    const int32_t parent_id = t->instance_id;
    const size_t max_steps = std::max<size_t>(t->children.size() * 4 + 64, 256);
    size_t idx = 0;
    size_t steps = 0;
    for (;;) {
        Transform* parent = fast_object_cast<Transform>(find_object(parent_id));
        if (!parent || parent->is_destroyed() ||
            (parent->game_object && parent->game_object->destroy_reparent_locked))
            break;
        if (idx >= parent->children.size()) break;
        Transform* child = parent->children[idx];
        if (!child || child->is_destroyed() || child->parent != parent) {
            ++idx;
            continue;
        }
        // Re-resolve live head after any successful reparent so reordered, appended, or one-shot reattached children
        // are all detached; only advance idx when set_parent rejects the detach (e.g. destroy_reparent_locked).
        if (player::set_parent(child, nullptr, true)) {
            idx = 0;
            if (++steps >= max_steps) {
                RWARN("objects", "Transform.DetachChildren(%s): stopped after %zu steps (re-entrant reattach loop)",
                      parent->game_object ? parent->game_object->name.c_str() : "", steps);
                break;
            }
        } else {
            ++idx;
        }
    }
}

static Transform* transform_root(intptr_t self) {
    Transform* t = object_cast<Transform>(self);
    while (t && t->parent) t = t->parent;
    return t;
}

RADICAL_ICALL("UnityEngine.Transform::GetRoot_Injected(System.IntPtr)", intptr_t, transform_get_root,
              (intptr_t self)) {
    return managed::return_object(transform_root(self));
}

RADICAL_ICALL("UnityEngine.Transform::get_childCount_Injected(System.IntPtr)", int32_t, transform_get_child_count,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    return t ? int32_t(t->children.size()) : 0;
}

RADICAL_ICALL("UnityEngine.Transform::GetChildCount_Injected(System.IntPtr)", int32_t, transform_get_child_count_fn,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    return t ? int32_t(t->children.size()) : 0;
}

static Transform* child_at(intptr_t self, int32_t index) {
    Transform* t = object_cast<Transform>(self);
    if (!t || index < 0 || size_t(index) >= t->children.size()) return nullptr;
    return t->children[size_t(index)];
}

RADICAL_ICALL("UnityEngine.Transform::GetChild_Injected(System.IntPtr,System.Int32)", intptr_t, transform_get_child,
              (intptr_t self, int32_t index)) {
    return managed::return_object(child_at(self, index));
}

RADICAL_ICALL("UnityEngine.Transform::IsChildOf_Injected(System.IntPtr,System.IntPtr)", bool, transform_is_child_of,
              (intptr_t self, intptr_t parent)) {
    Transform* t = object_cast<Transform>(self);
    Transform* p = object_cast<Transform>(parent);
    return t && p && t->is_child_of(p);
}

RADICAL_ICALL("UnityEngine.Transform::GetSiblingIndex_Injected(System.IntPtr)", int32_t, transform_get_sibling_index,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || !t->parent) return 0;
    const auto& kids = t->parent->children;
    for (size_t i = 0; i < kids.size(); i++)
        if (kids[i] == t) return int32_t(i);
    return 0;
}

RADICAL_ICALL("UnityEngine.Transform::SetSiblingIndex_Injected(System.IntPtr,System.Int32)", void,
              transform_set_sibling_index, (intptr_t self, int32_t index)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || !t->parent) return;
    Transform* parent = t->parent;
    auto& kids = parent->children;
    auto it = std::find(kids.begin(), kids.end(), t);
    if (it == kids.end()) return;
    const size_t old_idx = size_t(it - kids.begin());
    // Unity treats negative indices (and indices >= childCount) as the last sibling position.
    const size_t new_idx = (index < 0 || size_t(index) >= kids.size()) ? (kids.size() - 1) : size_t(index);
    if (new_idx == old_idx) return;
    kids.erase(it);
    kids.insert(kids.begin() + ptrdiff_t(new_idx), t);
    parent->bump_subtree_structure();
    GameObject* parent_go = parent->game_object;
    if ((parent_go && parent_go->has_activity_observer(GameObject::kObserverUi)) ||
        (t->game_object && t->game_object->has_activity_observer(GameObject::kObserverUi))) {
        notify_ui_structure_changed_for(parent_go ? parent_go : t->game_object);
    }
    player::send_transform_children_changed(parent_go);
}

RADICAL_ICALL("UnityEngine.Transform::SetAsFirstSibling_Injected(System.IntPtr)", void, transform_set_as_first_sibling,
              (intptr_t self)) {
    transform_set_sibling_index(self, 0);
}

RADICAL_ICALL("UnityEngine.Transform::SetAsLastSibling_Injected(System.IntPtr)", void, transform_set_as_last_sibling,
              (intptr_t self)) {
    transform_set_sibling_index(self, -1);
}

static Transform* find_relative_rec(Transform* cur, std::string_view path, bool is_active_only) {
    if (!cur) return nullptr;
    if (path.empty()) return cur;
    const size_t slash = path.find('/');
    const std::string_view part = (slash == std::string_view::npos) ? path : path.substr(0, slash);
    if (part.empty()) return nullptr;  // rejects empty middle segments like "A//B"
    const std::string_view rest = (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
    for (Transform* ch : cur->children) {
        if (!ch || !ch->game_object) continue;
        if (is_active_only && !ch->game_object->active_self()) continue;
        if (ch->game_object->name != part) continue;
        if (rest.empty()) return ch;
        if (Transform* found = find_relative_rec(ch, rest, is_active_only)) return found;
    }
    return nullptr;
}

static Transform* find_relative(Transform* cur, std::string_view path, bool is_active_only) {
    if (path.empty()) return cur;
    if (path.front() == '/') {
        const std::string_view tail = path.substr(1);
        if (tail.empty()) return nullptr;
        const size_t slash = tail.find('/');
        const std::string_view first = (slash == std::string_view::npos) ? tail : tail.substr(0, slash);
        if (first.empty()) return nullptr;
        const std::string_view rest =
            (slash == std::string_view::npos) ? std::string_view{} : tail.substr(slash + 1);
        // Leading '/' searches scene root Transforms (in creation/scene order), including inactive roots unless
        // is_active_only is set.
        ObjectSnapshot gos = objects_of_class_raw(ClassID::GameObject);
        std::vector<Transform*> roots;
        for (Object* o : gos) {
            auto* go = static_cast<GameObject*>(o);
            if (!go || go->destroyed || go->destroying || go->persistent_asset) continue;
            if (is_active_only && !go->active_self()) continue;
            Transform* tr = go->transform();
            if (!tr || tr->parent != nullptr) continue;
            if (go->name == first) roots.push_back(tr);
        }
        std::sort(roots.begin(), roots.end(), [](const Transform* a, const Transform* b) {
            return a->game_object->creation < b->game_object->creation;
        });
        for (Transform* r : roots) {
            if (rest.empty()) return r;
            if (Transform* found = find_relative_rec(r, rest, is_active_only)) return found;
        }
        return nullptr;
    }
    return find_relative_rec(cur, path, is_active_only);
}

RADICAL_ICALL("UnityEngine.Transform::FindRelativeTransformWithPath_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean)",
              intptr_t, transform_find_relative, (intptr_t self, ManagedSpanWrapper* path_span, bool is_active_only)) {
    return managed::return_object(find_relative(object_cast<Transform>(self), managed::SpanUtf8(path_span).view(),
                                                is_active_only));
}

RADICAL_ICALL("UnityEngine.Transform::FindRelativeTransformWithPath(UnityEngine.Transform,System.String,System.Boolean)",
              Il2CppObject*, transform_find_relative_direct, (Il2CppObject* self, Il2CppString* path, bool active_only)) {
    return managed::wrapper_of(find_relative(object_cast<Transform>(managed::cached_ptr(self)), managed::to_utf8(path),
                                             active_only));
}

RADICAL_ICALL("UnityEngine.Transform::GetParent()", Il2CppObject*, transform_parent_direct, (Il2CppObject* self)) {
    auto* t = object_cast<Transform>(managed::cached_ptr(self));
    return managed::wrapper_of(t ? t->parent : nullptr);
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.Transform::GetRoot()", transform_root_direct, transform_root)
RADICAL_DIRECT_VOID_OBJ1("UnityEngine.Transform::SetParent(UnityEngine.Transform,System.Boolean)",
                         transform_set_parent_direct, transform_set_parent, bool)
RADICAL_DIRECT_VOID0("UnityEngine.Transform::DetachChildren()", transform_detach_children_direct,
                     transform_detach_children)
RADICAL_DIRECT_GET("UnityEngine.Transform::get_childCount()", int32_t, transform_child_count_direct,
                   transform_get_child_count)
RADICAL_DIRECT_GET("UnityEngine.Transform::GetChildCount()", int32_t, transform_get_child_count_fn_direct,
                   transform_get_child_count_fn)
RADICAL_DIRECT_CALL1_OBJ("UnityEngine.Transform::GetChild(System.Int32)", transform_get_child_direct, child_at, int32_t)
RADICAL_ICALL("UnityEngine.Transform::IsChildOf(UnityEngine.Transform)", bool, transform_is_child_of_direct,
              (Il2CppObject* self, Il2CppObject* parent)) {
    return transform_is_child_of(managed::cached_ptr(self), managed::cached_ptr(parent));
}
RADICAL_DIRECT_GET("UnityEngine.Transform::GetSiblingIndex()", int32_t, transform_get_sibling_index_direct,
                   transform_get_sibling_index)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::SetSiblingIndex(System.Int32)", transform_set_sibling_index_direct,
                     transform_set_sibling_index, int32_t)
RADICAL_DIRECT_VOID0("UnityEngine.Transform::SetAsFirstSibling()", transform_set_as_first_sibling_direct,
                     transform_set_as_first_sibling)
RADICAL_DIRECT_VOID0("UnityEngine.Transform::SetAsLastSibling()", transform_set_as_last_sibling_direct,
                     transform_set_as_last_sibling)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_position_Injected(UnityEngine.Vector3&)",
                     transform_get_position_direct, transform_get_position, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::set_position_Injected(UnityEngine.Vector3&)",
                     transform_set_position_direct, transform_set_position, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_rotation_Injected(UnityEngine.Quaternion&)",
                     transform_get_rotation_direct, transform_get_rotation, Quaternion*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::set_rotation_Injected(UnityEngine.Quaternion&)",
                     transform_set_rotation_direct, transform_set_rotation, Quaternion*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_localPosition_Injected(UnityEngine.Vector3&)",
                     transform_get_local_position_direct, transform_get_local_position, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::set_localPosition_Injected(UnityEngine.Vector3&)",
                     transform_set_local_position_direct, transform_set_local_position, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_localRotation_Injected(UnityEngine.Quaternion&)",
                     transform_get_local_rotation_direct, transform_get_local_rotation, Quaternion*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::set_localRotation_Injected(UnityEngine.Quaternion&)",
                     transform_set_local_rotation_direct, transform_set_local_rotation, Quaternion*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_localScale_Injected(UnityEngine.Vector3&)", transform_get_scale_direct,
                     transform_get_local_scale, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::set_localScale_Injected(UnityEngine.Vector3&)", transform_set_scale_direct,
                     transform_set_local_scale, Vector3*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_lossyScale_Injected(UnityEngine.Vector3&)",
                     transform_get_lossy_scale_direct, transform_get_lossy_scale, Vector3*)

RADICAL_ICALL("UnityEngine.Transform::get_localToWorldMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              transform_get_l2w, (intptr_t self, render::Matrix4* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret) *ret = render::transform_local_to_world(t);
}

RADICAL_ICALL("UnityEngine.Transform::get_worldToLocalMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              transform_get_w2l, (intptr_t self, render::Matrix4* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret) *ret = render::transform_world_to_local(t);
}

RADICAL_ICALL("UnityEngine.Transform::TransformPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              transform_transform_point, (intptr_t self, const Vector3* p, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret && p) *ret = t ? t->transform_point(*p) : *p;
}

RADICAL_ICALL("UnityEngine.Transform::InverseTransformPoint_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, transform_inverse_transform_point, (intptr_t self, const Vector3* p, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret && p) *ret = t ? t->inverse_transform_point(*p) : *p;
}

RADICAL_ICALL("UnityEngine.Transform::TransformDirection_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, transform_transform_direction, (intptr_t self, const Vector3* d, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret && d) *ret = t ? t->transform_direction(*d) : *d;
}

RADICAL_ICALL("UnityEngine.Transform::InverseTransformDirection_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, transform_inverse_transform_direction, (intptr_t self, const Vector3* d, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret && d) *ret = t ? t->inverse_transform_direction(*d) : *d;
}

RADICAL_ICALL("UnityEngine.Transform::TransformVector_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)", void,
              transform_transform_vector, (intptr_t self, const Vector3* v, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (!ret || !v) return;
    if (!t) { *ret = *v; return; }
    Vector3 w0 = t->transform_point({0, 0, 0});
    Vector3 w1 = t->transform_point(*v);
    *ret = {w1.x - w0.x, w1.y - w0.y, w1.z - w0.z};
}

RADICAL_ICALL("UnityEngine.Transform::InverseTransformVector_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Vector3&)",
              void, transform_inverse_transform_vector, (intptr_t self, const Vector3* v, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret && v) *ret = t ? t->inverse_transform_vector(*v) : *v;
}

RADICAL_ICALL("UnityEngine.Transform::SetPositionAndRotation_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, transform_set_pos_rot, (intptr_t self, const Vector3* p, const Quaternion* r)) {
    if (Transform* t = object_cast<Transform>(self)) {
        if (p) t->set_position(*p);
        if (r) t->set_rotation(*r);
    }
}

// Rotate(axis, degrees, space) supplies a world axis and radians. RotateAround(point, axis, degrees)
// has already moved the position in managed code before calling this same rotation step.
static void transform_rotate_around_internal(intptr_t self, const Vector3* axis, float radians) {
    Transform* t = object_cast<Transform>(self);
    if (!t || !axis) return;
    t->set_rotation(unity_math::qnormalize(unity_math::axis_angle(*axis, radians) * t->rotation()));
}

RADICAL_ICALL("UnityEngine.Transform::RotateAroundInternal_Injected(System.IntPtr,UnityEngine.Vector3&,System.Single)",
              void, transform_rotate_around_internal_injected, (intptr_t self, const Vector3* axis, float radians)) {
    transform_rotate_around_internal(self, axis, radians);
}

RADICAL_ICALL("UnityEngine.Transform::RotateAround_Injected(System.IntPtr,UnityEngine.Vector3&,System.Single)",
              void, transform_rotate_around, (intptr_t self, const Vector3* axis, float radians)) {
    transform_rotate_around_internal(self, axis, radians);
}

RADICAL_ICALL("UnityEngine.Transform::RotateAroundLocal_Injected(System.IntPtr,UnityEngine.Vector3&,System.Single)",
              void, transform_rotate_around_local, (intptr_t self, const Vector3* axis, float radians)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || !axis) return;
    // The obsolete RotateAroundLocal uses parent-space axes, unlike Rotate(..., Space.Self).
    Quaternion q = unity_math::qnormalize(unity_math::axis_angle(*axis, radians) * t->local_rotation);
    transform_set_local_rotation(self, &q);
}

// Unity 2020 instance calls pass the managed Transform as the implicit receiver.
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_localToWorldMatrix_Injected(UnityEngine.Matrix4x4&)",
                     transform_get_l2w_direct, transform_get_l2w, render::Matrix4*)
RADICAL_DIRECT_VOID1("UnityEngine.Transform::get_worldToLocalMatrix_Injected(UnityEngine.Matrix4x4&)",
                     transform_get_w2l_direct, transform_get_w2l, render::Matrix4*)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::TransformPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
                     transform_transform_point_direct, transform_transform_point, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::InverseTransformPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
    transform_inverse_transform_point_direct, transform_inverse_transform_point, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::TransformDirection_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
                     transform_transform_direction_direct, transform_transform_direction, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::InverseTransformDirection_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
    transform_inverse_transform_direction_direct, transform_inverse_transform_direction, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::TransformVector_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
                     transform_transform_vector_direct, transform_transform_vector, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::InverseTransformVector_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
    transform_inverse_transform_vector_direct, transform_inverse_transform_vector, const Vector3*, Vector3*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::SetPositionAndRotation_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&)",
    transform_set_pos_rot_direct, transform_set_pos_rot, const Vector3*, const Quaternion*)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::Internal_LookAt_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)",
                     transform_look_at_direct, transform_look_at, const Vector3*, const Vector3*)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::RotateAroundInternal_Injected(UnityEngine.Vector3&,System.Single)",
                     transform_rotate_around_internal_direct, transform_rotate_around_internal, const Vector3*, float)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::RotateAround_Injected(UnityEngine.Vector3&,System.Single)",
                     transform_rotate_around_direct, transform_rotate_around, const Vector3*, float)
RADICAL_DIRECT_VOID2("UnityEngine.Transform::RotateAroundLocal_Injected(UnityEngine.Vector3&,System.Single)",
                     transform_rotate_around_local_direct, transform_rotate_around_local, const Vector3*, float)

RADICAL_ICALL("UnityEngine.Transform::GetPositionAndRotation_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, transform_get_pos_rot, (intptr_t self, Vector3* p, Quaternion* r)) {
    Transform* t = object_cast<Transform>(self);
    if (p) *p = t ? t->position() : Vector3{0, 0, 0};
    if (r) *r = t ? t->rotation() : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Transform::SetLocalPositionAndRotation_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, transform_set_local_pos_rot, (intptr_t self, const Vector3* p, const Quaternion* r)) {
    if (Transform* t = object_cast<Transform>(self)) {
        if (p) t->set_local_position(*p);
        if (r) t->set_local_rotation(*r);
    }
}

RADICAL_ICALL("UnityEngine.Transform::GetLocalPositionAndRotation_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, transform_get_local_pos_rot, (intptr_t self, Vector3* p, Quaternion* r)) {
    Transform* t = object_cast<Transform>(self);
    if (p) *p = t ? t->effective_local_position() : Vector3{0, 0, 0};
    if (r) *r = t ? t->local_rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::GetPositionAndRotation(UnityEngine.Vector3&,UnityEngine.Quaternion&)",
    transform_get_pos_rot_direct, transform_get_pos_rot, Vector3*, Quaternion*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::SetLocalPositionAndRotation_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&)",
    transform_set_local_pos_rot_direct, transform_set_local_pos_rot, const Vector3*, const Quaternion*)
RADICAL_DIRECT_VOID2(
    "UnityEngine.Transform::GetLocalPositionAndRotation(UnityEngine.Vector3&,UnityEngine.Quaternion&)",
    transform_get_local_pos_rot_direct, transform_get_local_pos_rot, Vector3*, Quaternion*)

RADICAL_ICALL("UnityEngine.Transform::get_hasChanged_Injected(System.IntPtr)", bool, transform_get_has_changed, (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    return t && t->has_changed();
}

RADICAL_ICALL("UnityEngine.Transform::set_hasChanged_Injected(System.IntPtr,System.Boolean)", void, transform_set_has_changed,
              (intptr_t self, bool v)) {
    if (Transform* t = object_cast<Transform>(self)) t->set_has_changed(v);
}

RADICAL_DIRECT_PROP("UnityEngine.Transform", hasChanged, bool, "System.Boolean", transform_get_has_changed,
                    transform_set_has_changed)

// Unity 2020's list-based Mesh setters pass the backing array and the used range separately.
// Return the array itself, including spare capacity, without pinning or copying its contents.
RADICAL_ICALL("UnityEngine.NoAllocHelpers::ExtractArrayFromList(System.Object)", Il2CppArray*, extract_array_from_list,
              (Il2CppObject* list)) {
    if (!list) return nullptr;
    auto* klass = il2cpp::il2cpp_object_get_class(list);
    auto* field = il2cpp::il2cpp_class_get_field_from_name(klass, "_items");
    if (!field || (il2cpp::il2cpp_field_get_flags(field) & kFieldStatic) ||
        il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_field_get_type(field)) != IL2CPP_TYPE_SZARRAY ||
        !il2cpp::il2cpp_class_get_field_from_name(klass, "_size")) return nullptr;
    Il2CppArray* items = nullptr;
    il2cpp::il2cpp_field_get_value(list, field, &items);
    return items;
}

namespace {

// Recursively collects byte offsets of managed reference slots inside a value-type struct element so
// NoAllocHelpers.Internal_ResizeList can issue GC write barriers (required under Boehm MANUAL_VDB).
void collect_valuetype_ref_offsets(Il2CppClass* k, size_t base_off, size_t elem_size, std::vector<size_t>& out,
                                   int depth) {
    if (!k || depth > 32 || !il2cpp::il2cpp_class_get_fields || !il2cpp::il2cpp_field_get_flags ||
        !il2cpp::il2cpp_field_get_type || !il2cpp::il2cpp_field_get_offset || !il2cpp::il2cpp_type_get_type)
        return;
    if (il2cpp::il2cpp_class_is_enum && il2cpp::il2cpp_class_is_enum(k)) return;
    const size_t hdr = managed::object_header_size();
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        const size_t raw_off = il2cpp::il2cpp_field_get_offset(f);
        if (raw_off < hdr) continue;
        const size_t rel_off = base_off + (raw_off - hdr);
        const Il2CppType* ft = il2cpp::il2cpp_field_get_type(f);
        if (!ft) continue;
        const int et = il2cpp::il2cpp_type_get_type(ft);
        switch (et) {
            case IL2CPP_TYPE_STRING:
            case IL2CPP_TYPE_CLASS:
            case IL2CPP_TYPE_ARRAY:
            case IL2CPP_TYPE_SZARRAY:
            case IL2CPP_TYPE_OBJECT:
                if (rel_off + sizeof(void*) <= elem_size) out.push_back(rel_off);
                break;
            case IL2CPP_TYPE_VALUETYPE:
            case IL2CPP_TYPE_GENERICINST: {
                Il2CppClass* fk = il2cpp::il2cpp_class_from_type ? il2cpp::il2cpp_class_from_type(ft) : nullptr;
                if (!fk) break;
                if (il2cpp::il2cpp_class_is_valuetype && !il2cpp::il2cpp_class_is_valuetype(fk)) {
                    if (rel_off + sizeof(void*) <= elem_size) out.push_back(rel_off);
                } else {
                    collect_valuetype_ref_offsets(fk, rel_off, elem_size, out, depth + 1);
                }
                break;
            }
            default:
                break;
        }
    }
}

}  // namespace

RADICAL_ICALL("UnityEngine.NoAllocHelpers::Internal_ResizeList(System.Object,System.Int32)", void,
              no_alloc_internal_resize_list, (Il2CppObject* list, int32_t size)) {
    if (!list || size < 0) return;
    const bindings::ListLayout* l = bindings::list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!l) return;
    auto* base = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(base + l->items);
    int32_t old_size = 0;
    std::memcpy(&old_size, base + l->size, sizeof old_size);
    const size_t cap = arr ? il2cpp::il2cpp_array_length(arr) : 0;
    const size_t target = size_t(size);
    const size_t prev = old_size > 0 ? std::min<size_t>(size_t(old_size), cap) : 0;
    const bool is_ref = l->elem && il2cpp::il2cpp_class_is_valuetype && !il2cpp::il2cpp_class_is_valuetype(l->elem);

    if (target > cap) {
        if (!l->elem) return;
        Il2CppArray* fresh = il2cpp::il2cpp_array_new(l->elem, target);
        if (!fresh) return;
        if (arr && prev > 0) {
            void* src_data = managed::array_data(arr);
            void* dst_data = managed::array_data(fresh);
            if (src_data && dst_data) {
                if (is_ref) {
                    auto* holder = reinterpret_cast<Il2CppObject*>(fresh);
                    auto* const* src = static_cast<Il2CppObject* const*>(src_data);
                    auto** dst = static_cast<Il2CppObject**>(dst_data);
                    for (size_t i = 0; i < prev; ++i) managed::store_ref(holder, &dst[i], src[i]);
                } else if (l->elem_size > 0) {
                    const size_t esz = size_t(l->elem_size);
                    std::memcpy(dst_data, src_data, prev * esz);
                    std::vector<size_t> ref_offs;
                    collect_valuetype_ref_offsets(l->elem, 0, esz, ref_offs, 0);
                    if (!ref_offs.empty()) {
                        auto* holder = reinterpret_cast<Il2CppObject*>(fresh);
                        auto* dst_bytes = static_cast<uint8_t*>(dst_data);
                        for (size_t i = 0; i < prev; ++i) {
                            uint8_t* elem_ptr = dst_bytes + i * esz;
                            for (size_t off : ref_offs) {
                                Il2CppObject* val = nullptr;
                                std::memcpy(&val, elem_ptr + off, sizeof val);
                                managed::store_ref(holder, elem_ptr + off, val);
                            }
                        }
                    }
                }
            }
        }
        managed::store_ref(list, base + l->items, reinterpret_cast<Il2CppObject*>(fresh));
        arr = fresh;
    } else if (arr && target < prev) {
        if (void* data = managed::array_data(arr)) {
            if (is_ref) {
                auto* holder = reinterpret_cast<Il2CppObject*>(arr);
                auto** slots = static_cast<Il2CppObject**>(data);
                for (size_t i = target; i < prev; ++i) managed::store_ref(holder, &slots[i], nullptr);
            } else if (l->elem_size > 0) {
                const size_t esz = size_t(l->elem_size);
                std::vector<size_t> ref_offs;
                collect_valuetype_ref_offsets(l->elem, 0, esz, ref_offs, 0);
                std::memset(static_cast<uint8_t*>(data) + target * esz, 0, (prev - target) * esz);
                if (!ref_offs.empty()) {
                    auto* holder = reinterpret_cast<Il2CppObject*>(arr);
                    auto* bytes = static_cast<uint8_t*>(data);
                    for (size_t i = target; i < prev; ++i) {
                        uint8_t* elem_ptr = bytes + i * esz;
                        for (size_t off : ref_offs) managed::store_ref(holder, elem_ptr + off, nullptr);
                    }
                }
            }
        }
    }
    std::memcpy(base + l->size, &size, sizeof size);
    bindings::detail::bump_list_version(base, l);
}

// --- RectTransform -------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RectTransform::get_rect_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              rect_transform_get_rect, (intptr_t self, Rect* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->rect() : Rect{0, 0, 0, 0};
}

RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::get_rect_Injected(UnityEngine.Rect&)",
                     rect_transform_get_rect_direct, rect_transform_get_rect, Rect*)

RADICAL_ICALL("UnityEngine.RectTransform::get_anchorMin_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_anchor_min, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->anchor_min : Vector2{0.5f, 0.5f};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_anchorMin_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_anchor_min, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) {
        if (rt->anchor_min.x == value->x && rt->anchor_min.y == value->y) return;
        const Rect before = rt->rect();
        rt->anchor_min = *value;
        rt->mark_transform_changed();
        render::rect_transform_resized(rt, before);
    }
}

RADICAL_ICALL("UnityEngine.RectTransform::get_anchorMax_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_anchor_max, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->anchor_max : Vector2{0.5f, 0.5f};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_anchorMax_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_anchor_max, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) {
        if (rt->anchor_max.x == value->x && rt->anchor_max.y == value->y) return;
        const Rect before = rt->rect();
        rt->anchor_max = *value;
        rt->mark_transform_changed();
        render::rect_transform_resized(rt, before);
    }
}

RADICAL_ICALL("UnityEngine.RectTransform::get_anchoredPosition_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_anchored_pos, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->anchored_position : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_anchoredPosition_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_anchored_pos, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) {
        if (rt->anchored_position.x == value->x && rt->anchored_position.y == value->y) return;
        rt->anchored_position = *value;
        rt->mark_transform_changed();
    }
}

RADICAL_ICALL("UnityEngine.RectTransform::get_sizeDelta_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_size_delta, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->size_delta : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_sizeDelta_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_size_delta, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) {
        if (rt->size_delta.x == value->x && rt->size_delta.y == value->y) return;
        const Rect before = rt->rect();
        rt->size_delta = *value;
        rt->mark_transform_changed();
        render::rect_transform_resized(rt, before);
    }
}

RADICAL_ICALL("UnityEngine.RectTransform::get_pivot_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_pivot, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->pivot : Vector2{0.5f, 0.5f};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_pivot_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_pivot, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) {
        if (rt->pivot.x == value->x && rt->pivot.y == value->y) return;
        rt->pivot = *value;
        rt->mark_transform_changed();
    }
}

RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::get_anchorMin_Injected(UnityEngine.Vector2&)",
                     rect_transform_get_anchor_min_direct, rect_transform_get_anchor_min, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::set_anchorMin_Injected(UnityEngine.Vector2&)",
                     rect_transform_set_anchor_min_direct, rect_transform_set_anchor_min, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::get_anchorMax_Injected(UnityEngine.Vector2&)",
                     rect_transform_get_anchor_max_direct, rect_transform_get_anchor_max, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::set_anchorMax_Injected(UnityEngine.Vector2&)",
                     rect_transform_set_anchor_max_direct, rect_transform_set_anchor_max, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::get_anchoredPosition_Injected(UnityEngine.Vector2&)",
                     rect_transform_get_anchored_pos_direct, rect_transform_get_anchored_pos, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::set_anchoredPosition_Injected(UnityEngine.Vector2&)",
                     rect_transform_set_anchored_pos_direct, rect_transform_set_anchored_pos, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::get_sizeDelta_Injected(UnityEngine.Vector2&)",
                     rect_transform_get_size_delta_direct, rect_transform_get_size_delta, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::set_sizeDelta_Injected(UnityEngine.Vector2&)",
                     rect_transform_set_size_delta_direct, rect_transform_set_size_delta, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::get_pivot_Injected(UnityEngine.Vector2&)",
                     rect_transform_get_pivot_direct, rect_transform_get_pivot, Vector2*)
RADICAL_DIRECT_VOID1("UnityEngine.RectTransform::set_pivot_Injected(UnityEngine.Vector2&)",
                     rect_transform_set_pivot_direct, rect_transform_set_pivot, Vector2*)

RADICAL_ICALL("UnityEngine.RectTransform::ForceUpdateRectTransforms_Injected(System.IntPtr)", void,
              rect_transform_force_update, (intptr_t self)) {}

RADICAL_DIRECT_VOID0("UnityEngine.RectTransform::ForceUpdateRectTransforms()", rect_transform_force_update_direct,
                     rect_transform_force_update)

RADICAL_ICALL("UnityEngine.RectTransform::get_sendChildDimensionsChange_Injected(System.IntPtr)", bool,
              rect_transform_get_send_child_dim, (intptr_t self)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    return rt && rt->send_child_dimensions_change;
}

// On, a direct child's size change sends OnChildRectTransformDimensionsChange to this one's behaviours (render/ui.h).
RADICAL_ICALL("UnityEngine.RectTransform::set_sendChildDimensionsChange_Injected(System.IntPtr,System.Boolean)", void,
              rect_transform_set_send_child_dim, (intptr_t self, bool v)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) rt->send_child_dimensions_change = v;
}

// --- PlayableDirector ----------------------------------------------------------------------

static Object* director_playable_asset_obj(intptr_t self) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd ? pd->playable_asset() : nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Internal_GetPlayableAsset_Injected(System.IntPtr)", intptr_t,
              director_get_playable_asset, (intptr_t self)) {
    return managed::return_object(director_playable_asset_obj(self));
}

RADICAL_DIRECT_GET_OBJ("UnityEngine.Playables.PlayableDirector::Internal_GetPlayableAsset()",
                       director_get_playable_asset_direct, director_playable_asset_obj)

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::SetPlayableAsset_Injected(System.IntPtr,System.IntPtr)", void,
              director_set_playable_asset, (intptr_t self, intptr_t asset)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) {
        pd->set_playable_asset(object_from_ptr(asset));
        pd->tracks_parsed = false;
    }
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Play_Injected(System.IntPtr)", void, director_icall_play,
              (intptr_t self)) {
    player::director_play(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Stop_Injected(System.IntPtr)", void, director_icall_stop,
              (intptr_t self)) {
    player::director_stop(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Pause_Injected(System.IntPtr)", void, director_icall_pause,
              (intptr_t self)) {
    player::director_pause(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Resume_Injected(System.IntPtr)", void, director_icall_resume,
              (intptr_t self)) {
    player::director_resume(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Evaluate_Injected(System.IntPtr)", void, director_icall_eval,
              (intptr_t self)) {
    player::director_evaluate(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetPlayState_Injected(System.IntPtr)", int32_t,
              director_get_play_state, (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return (pd && pd->play_state == 1 && !(pd->eval_done && pd->wrap_mode == 2)) ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::get_time_Injected(System.IntPtr)", double, director_get_time,
              (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd ? pd->time : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::set_time_Injected(System.IntPtr,System.Double)", void,
              director_set_time, (intptr_t self, double value)) {
    player::director_set_time(object_cast<PlayableDirector>(self), value);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::get_duration_Injected(System.IntPtr)", double,
              director_icall_duration, (intptr_t self)) {
    return player::director_duration(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::get_initialTime_Injected(System.IntPtr)", double,
              director_get_initial_time, (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd ? pd->initial_time : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::set_initialTime_Injected(System.IntPtr,System.Double)", void,
              director_set_initial_time, (intptr_t self, double value)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->initial_time = value;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetWrapMode_Injected(System.IntPtr)", int32_t,
              director_get_wrap_mode, (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd ? pd->wrap_mode : 2;
}

RADICAL_DIRECT_CALL0("UnityEngine.Playables.PlayableDirector::GetWrapMode()", int32_t, director_get_wrap_mode_direct,
                     director_get_wrap_mode)

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::SetWrapMode_Injected(System.IntPtr,UnityEngine.Playables.DirectorWrapMode)",
              void, director_set_wrap_mode, (intptr_t self, int32_t mode)) {
    player::director_set_wrap_mode(object_cast<PlayableDirector>(self), mode);
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::get_timeUpdateMode_Injected(System.IntPtr)", int32_t,
              director_get_update_mode, (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd ? pd->update_mode : 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::set_timeUpdateMode_Injected(System.IntPtr,UnityEngine.Playables.DirectorUpdateMode)",
              void, director_set_update_mode, (intptr_t self, int32_t mode)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->update_mode = mode;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetPlayOnAwake_Injected(System.IntPtr)", bool,
              director_get_play_on_awake, (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd && pd->initial_state == 1;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::SetPlayOnAwake_Injected(System.IntPtr,System.Boolean)", void,
              director_set_play_on_awake, (intptr_t self, bool on)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->initial_state = on ? 1 : 0;
}

// Bindings hold instance ids, so a destroyed key or value no longer resolves and never dangles.
static Object* director_generic_binding_obj(intptr_t self, intptr_t key) {
    auto* pd = object_cast<PlayableDirector>(self);
    Object* k = object_from_ptr(key);
    if (!pd || !k) return nullptr;
    for (const auto& b : pd->scene_bindings)
        if (b.key_id == k->instance_id) return b.value_id ? find_object(b.value_id) : nullptr;
    return nullptr;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGenericBinding_Injected(System.IntPtr,System.IntPtr)",
              intptr_t, director_get_generic_binding, (intptr_t self, intptr_t key)) {
    return managed::return_object(director_generic_binding_obj(self, key));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGenericBinding(UnityEngine.Object)", Il2CppObject*,
              director_get_generic_binding_direct, (Il2CppObject* self, Il2CppObject* key)) {
    return managed::wrapper_of(director_generic_binding_obj(managed::cached_ptr(self), managed::cached_ptr(key)));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Internal_SetGenericBinding_Injected(System.IntPtr,System.IntPtr,System.IntPtr)",
              void, director_set_generic_binding, (intptr_t self, intptr_t key, intptr_t value)) {
    player::director_set_generic_binding(object_cast<PlayableDirector>(self), object_from_ptr(key),
                                         object_from_ptr(value));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::HasGenericBinding_Injected(System.IntPtr,System.IntPtr)", bool,
              director_has_generic_binding, (intptr_t self, intptr_t key)) {
    auto* pd = object_cast<PlayableDirector>(self);
    Object* k = object_from_ptr(key);
    if (!pd || !k) return false;
    for (const auto& b : pd->scene_bindings)
        if (b.key_id == k->instance_id && b.value_id && find_object(b.value_id)) return true;
    return false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::ClearGenericBinding_Injected(System.IntPtr,System.IntPtr)", void,
              director_clear_generic_binding, (intptr_t self, intptr_t key)) {
    player::director_clear_generic_binding(object_cast<PlayableDirector>(self), object_from_ptr(key));
}

// The exposed-reference table: ExposedReference<T>.Resolve(director) asks it for the object a name stands for.
// Values are instance ids: a name whose object was destroyed (or never loaded) reports idValid false, so Resolve
// falls back to the reference's default value.
RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetReferenceValue_Injected(System.IntPtr,UnityEngine.PropertyName&,System.Boolean&)",
              intptr_t, director_get_reference_value, (intptr_t self, const int32_t* name, bool* valid)) {
    if (valid) *valid = false;
    auto* pd = object_cast<PlayableDirector>(self);
    if (!pd || !name) return 0;
    for (const auto& e : pd->exposed_references) {
        if (e.name_id != *name) continue;
        Object* o = e.value_id ? find_object(e.value_id) : nullptr;
        if (!o || o->destroying) return 0;
        if (valid) *valid = true;
        return managed::return_object(o);
    }
    return 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::SetReferenceValue_Injected(System.IntPtr,UnityEngine.PropertyName&,System.IntPtr)",
              void, director_set_reference_value, (intptr_t self, const int32_t* name, intptr_t value)) {
    auto* pd = object_cast<PlayableDirector>(self);
    if (!pd || !name) return;
    Object* v = object_from_ptr(value);
    const int32_t value_id = v ? v->instance_id : 0;
    for (auto& e : pd->exposed_references) {
        if (e.name_id == *name) {
            e.value_id = value_id;
            return;
        }
    }
    pd->exposed_references.push_back({*name, value_id});
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::ClearReferenceValue_Injected(System.IntPtr,UnityEngine.PropertyName&)",
              void, director_clear_reference_value, (intptr_t self, const int32_t* name)) {
    auto* pd = object_cast<PlayableDirector>(self);
    if (!pd || !name) return;
    auto& refs = pd->exposed_references;
    refs.erase(std::remove_if(refs.begin(), refs.end(), [&](const auto& e) { return e.name_id == *name; }), refs.end());
}

// new PropertyName(string): a name, hashed (core/property_name.h).
RADICAL_ICALL("UnityEngine.PropertyNameUtils::PropertyNameFromString_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.PropertyName&)",
              void, property_name_from_string, (const managed::ManagedSpanWrapper* name, int32_t* ret)) {
    if (ret) *ret = property_name_hash(managed::SpanUtf8(name).view());
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::RebuildGraph_Injected(System.IntPtr)", void,
              director_rebuild_graph, (intptr_t self)) {
    player::director_rebuild_graph(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::RebindPlayableGraphOutputs_Injected(System.IntPtr)", void,
              director_rebind_outputs, (intptr_t self)) {
    player::director_rebind_outputs(object_cast<PlayableDirector>(self));
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::ProcessPendingGraphChanges_Injected(System.IntPtr)", void,
              director_process_pending, (intptr_t self)) {}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::ResetFrameTiming()", void, director_reset_frame_timing, ()) {}

// --- RectOffset ----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RectOffset::InternalCreate()", intptr_t, rect_offset_create, ()) {
    return create_rect_offset();
}

RADICAL_ICALL("UnityEngine.RectOffset::InternalDestroy(System.IntPtr)", void, rect_offset_destroy, (intptr_t ptr)) {
    destroy_rect_offset(ptr);
}

RADICAL_ICALL("UnityEngine.RectOffset::get_left_Injected(System.IntPtr)", int32_t, rect_offset_get_left,
              (intptr_t self)) {
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    return ro ? ro->left : 0;
}

RADICAL_ICALL("UnityEngine.RectOffset::set_left_Injected(System.IntPtr,System.Int32)", void, rect_offset_set_left,
              (intptr_t self, int32_t v)) {
    if (NativeRectOffset* ro = rect_offset_from_ptr(self)) ro->left = v;
}

RADICAL_ICALL("UnityEngine.RectOffset::get_right_Injected(System.IntPtr)", int32_t, rect_offset_get_right,
              (intptr_t self)) {
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    return ro ? ro->right : 0;
}

RADICAL_ICALL("UnityEngine.RectOffset::set_right_Injected(System.IntPtr,System.Int32)", void, rect_offset_set_right,
              (intptr_t self, int32_t v)) {
    if (NativeRectOffset* ro = rect_offset_from_ptr(self)) ro->right = v;
}

RADICAL_ICALL("UnityEngine.RectOffset::get_top_Injected(System.IntPtr)", int32_t, rect_offset_get_top,
              (intptr_t self)) {
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    return ro ? ro->top : 0;
}

RADICAL_ICALL("UnityEngine.RectOffset::set_top_Injected(System.IntPtr,System.Int32)", void, rect_offset_set_top,
              (intptr_t self, int32_t v)) {
    if (NativeRectOffset* ro = rect_offset_from_ptr(self)) ro->top = v;
}

RADICAL_ICALL("UnityEngine.RectOffset::get_bottom_Injected(System.IntPtr)", int32_t, rect_offset_get_bottom,
              (intptr_t self)) {
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    return ro ? ro->bottom : 0;
}

RADICAL_ICALL("UnityEngine.RectOffset::set_bottom_Injected(System.IntPtr,System.Int32)", void, rect_offset_set_bottom,
              (intptr_t self, int32_t v)) {
    if (NativeRectOffset* ro = rect_offset_from_ptr(self)) ro->bottom = v;
}

RADICAL_ICALL("UnityEngine.RectOffset::get_horizontal_Injected(System.IntPtr)", int32_t, rect_offset_get_horizontal,
              (intptr_t self)) {
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    return ro ? ro->left + ro->right : 0;
}

RADICAL_ICALL("UnityEngine.RectOffset::get_vertical_Injected(System.IntPtr)", int32_t, rect_offset_get_vertical,
              (intptr_t self)) {
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    return ro ? ro->top + ro->bottom : 0;
}

RADICAL_ICALL("UnityEngine.RectOffset::Add_Injected(System.IntPtr,UnityEngine.Rect&,UnityEngine.Rect&)", void,
              rect_offset_add, (intptr_t self, const Rect* rect, Rect* ret)) {
    if (!rect || !ret) return;
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    if (!ro) {
        *ret = *rect;
        return;
    }
    *ret = {rect->x - float(ro->left), rect->y - float(ro->top), rect->width + float(ro->left + ro->right),
            rect->height + float(ro->top + ro->bottom)};
}

RADICAL_ICALL("UnityEngine.RectOffset::Remove_Injected(System.IntPtr,UnityEngine.Rect&,UnityEngine.Rect&)", void,
              rect_offset_remove, (intptr_t self, const Rect* rect, Rect* ret)) {
    if (!rect || !ret) return;
    NativeRectOffset* ro = rect_offset_from_ptr(self);
    if (!ro) {
        *ret = *rect;
        return;
    }
    *ret = {rect->x + float(ro->left), rect->y + float(ro->top), rect->width - float(ro->left + ro->right),
            rect->height - float(ro->top + ro->bottom)};
}

// Plain System.Object wrappers (RectOffset, AnimationCurve, Gradient) store their native handle
// in an instance IntPtr field named `m_Ptr`. Cache its byte offset once per wrapper type on the
// main thread so Unity 2020 direct icalls (e.g. AnimationCurve.Evaluate) avoid per-call reflection
// lookups (il2cpp_object_get_class + il2cpp_class_get_field_from_name strcmp walk + field_get_value).
struct DirectMPtrField {
    decltype(il2cpp::il2cpp_object_get_class) get_class = nullptr;
    decltype(il2cpp::il2cpp_class_get_field_from_name) get_field = nullptr;
    decltype(il2cpp::il2cpp_field_get_offset) get_offset = nullptr;
    size_t offset = 0;

    intptr_t read(Il2CppObject* self) {
        if (!self) return 0;
        const bool on_main = profile::on_main();
        if (__builtin_expect(on_main && offset != 0 && get_class == il2cpp::il2cpp_object_get_class &&
                                 get_field == il2cpp::il2cpp_class_get_field_from_name &&
                                 get_offset == il2cpp::il2cpp_field_get_offset,
                             1)) {
            intptr_t ptr = 0;
            std::memcpy(&ptr, reinterpret_cast<const char*>(self) + offset, sizeof(ptr));
            return ptr;
        }
        return read_slow(self, on_main);
    }

    [[gnu::noinline]] intptr_t read_slow(Il2CppObject* self, bool on_main) {
        if (on_main && il2cpp::il2cpp_object_get_class && il2cpp::il2cpp_class_get_field_from_name &&
            il2cpp::il2cpp_field_get_offset) {
            if (Il2CppClass* klass = il2cpp::il2cpp_object_get_class(self)) {
                if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr")) {
                    const size_t off = il2cpp::il2cpp_field_get_offset(f);
                    if (off >= sizeof(void*)) {
                        get_class = il2cpp::il2cpp_object_get_class;
                        get_field = il2cpp::il2cpp_class_get_field_from_name;
                        get_offset = il2cpp::il2cpp_field_get_offset;
                        offset = off;
                        intptr_t ptr = 0;
                        std::memcpy(&ptr, reinterpret_cast<const char*>(self) + off, sizeof(ptr));
                        return ptr;
                    }
                }
            }
        }
        intptr_t ptr = 0;
        managed::instance_field(self, "m_Ptr", &ptr);
        return ptr;
    }
};

static intptr_t direct_m_ptr(Il2CppObject* self) {
    static DirectMPtrField field;
    return field.read(self);
}

RADICAL_ICALL("UnityEngine.RectOffset::get_left()", int32_t, rect_offset_get_left_direct, (Il2CppObject* self)) {
    return rect_offset_get_left(direct_m_ptr(self));
}
RADICAL_ICALL("UnityEngine.RectOffset::set_left(System.Int32)", void, rect_offset_set_left_direct,
              (Il2CppObject* self, int32_t v)) {
    rect_offset_set_left(direct_m_ptr(self), v);
}
RADICAL_ICALL("UnityEngine.RectOffset::get_right()", int32_t, rect_offset_get_right_direct, (Il2CppObject* self)) {
    return rect_offset_get_right(direct_m_ptr(self));
}
RADICAL_ICALL("UnityEngine.RectOffset::set_right(System.Int32)", void, rect_offset_set_right_direct,
              (Il2CppObject* self, int32_t v)) {
    rect_offset_set_right(direct_m_ptr(self), v);
}
RADICAL_ICALL("UnityEngine.RectOffset::get_top()", int32_t, rect_offset_get_top_direct, (Il2CppObject* self)) {
    return rect_offset_get_top(direct_m_ptr(self));
}
RADICAL_ICALL("UnityEngine.RectOffset::set_top(System.Int32)", void, rect_offset_set_top_direct,
              (Il2CppObject* self, int32_t v)) {
    rect_offset_set_top(direct_m_ptr(self), v);
}
RADICAL_ICALL("UnityEngine.RectOffset::get_bottom()", int32_t, rect_offset_get_bottom_direct, (Il2CppObject* self)) {
    return rect_offset_get_bottom(direct_m_ptr(self));
}
RADICAL_ICALL("UnityEngine.RectOffset::set_bottom(System.Int32)", void, rect_offset_set_bottom_direct,
              (Il2CppObject* self, int32_t v)) {
    rect_offset_set_bottom(direct_m_ptr(self), v);
}
RADICAL_ICALL("UnityEngine.RectOffset::get_horizontal()", int32_t, rect_offset_get_horizontal_direct,
              (Il2CppObject* self)) {
    return rect_offset_get_horizontal(direct_m_ptr(self));
}
RADICAL_ICALL("UnityEngine.RectOffset::get_vertical()", int32_t, rect_offset_get_vertical_direct,
              (Il2CppObject* self)) {
    return rect_offset_get_vertical(direct_m_ptr(self));
}
RADICAL_ICALL("UnityEngine.RectOffset::Add_Injected(UnityEngine.Rect&,UnityEngine.Rect&)", void,
              rect_offset_add_direct, (Il2CppObject* self, const Rect* rect, Rect* ret)) {
    rect_offset_add(direct_m_ptr(self), rect, ret);
}
RADICAL_ICALL("UnityEngine.RectOffset::Remove_Injected(UnityEngine.Rect&,UnityEngine.Rect&)", void,
              rect_offset_remove_direct, (Il2CppObject* self, const Rect* rect, Rect* ret)) {
    rect_offset_remove(direct_m_ptr(self), rect, ret);
}

// --- AnimationCurve ------------------------------------------------------------------------
//
// Unity marks these bindings thread-safe. Every icall holds the curve (acquire_animation_curve keeps
// it alive past a concurrent Internal_Destroy) and its mutex while it reads or writes the keys, and
// nothing outside the icall ever points into the key vector: `keys` hands managed code a copy it
// owns (BlittableArrayWrapper.UpdateFlags.DataIsNativeOwnedMemory), which the 6000.0 and 6000.3
// BlittableArrayWrapper.Unmarshal copy into the Keyframe[] and then give back through
// BindingsAllocator.FreeNativeOwnedMemory.

namespace {

void anim_curve_get_keys_impl(intptr_t self, BlittableArrayWrapper* ret) {
    if (!ret) return;
    bindings::fill_blittable_array(ret, nullptr, 0, 0);
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    bindings::fill_blittable_array(ret, c->keys);
}

void anim_curve_set_keys_impl(intptr_t self, ManagedSpanWrapper* span) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::vector<NativeKeyframe> keys;
    if (span && span->begin && span->length > 0) {
        const auto* src = static_cast<const NativeKeyframe*>(span->begin);
        keys.assign(src, src + span->length);
        std::stable_sort(keys.begin(), keys.end(),
                         [](const NativeKeyframe& a, const NativeKeyframe& b) { return a.time < b.time; });
    }
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    c->keys = std::move(keys);
}

}  // namespace

RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, anim_curve_create, (ManagedSpanWrapper* keys)) {
    const NativeKeyframe* data = (keys && keys->begin && keys->length > 0)
                                     ? static_cast<const NativeKeyframe*>(keys->begin)
                                     : nullptr;
    const size_t count = data ? size_t(keys->length) : 0;
    return create_animation_curve(data, count);
}

// Unity 2020 passes a Keyframe[] (null for the default constructor). The wrapper stores
// the returned handle in m_Ptr and releases it through the same Internal_Destroy as Unity 6.
RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_Create(UnityEngine.Keyframe[])", intptr_t,
              anim_curve_create_direct, (Il2CppArray* keys)) {
    const size_t count = keys ? il2cpp::il2cpp_array_length(keys) : 0;
    const auto* data = count ? static_cast<const NativeKeyframe*>(managed::array_data(keys)) : nullptr;
    return create_animation_curve(data, count);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_Destroy(System.IntPtr)", void, anim_curve_destroy, (intptr_t ptr)) {
    destroy_animation_curve(ptr);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_Equals_Injected(System.IntPtr,System.IntPtr)", bool,
              anim_curve_equals, (intptr_t self, intptr_t other)) {
    if (self == other) return true;
    std::shared_ptr<NativeAnimationCurve> a = acquire_animation_curve(self);
    std::shared_ptr<NativeAnimationCurve> b = acquire_animation_curve(other);
    if (!a || !b) return false;
    std::scoped_lock lock(a->mutex, b->mutex);
    if (a->pre_wrap_mode != b->pre_wrap_mode || a->post_wrap_mode != b->post_wrap_mode ||
        a->keys.size() != b->keys.size())
        return false;
    return a->keys.empty() || std::memcmp(a->keys.data(), b->keys.data(), a->keys.size() * sizeof(NativeKeyframe)) == 0;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_CopyFrom_Injected(System.IntPtr,System.IntPtr)", void,
              anim_curve_copy_from, (intptr_t self, intptr_t other)) {
    std::shared_ptr<NativeAnimationCurve> dst = acquire_animation_curve(self);
    std::shared_ptr<NativeAnimationCurve> src = acquire_animation_curve(other);
    if (!dst || !src || dst == src) return;
    std::scoped_lock lock(dst->mutex, src->mutex);
    dst->keys = src->keys;
    dst->pre_wrap_mode = src->pre_wrap_mode;
    dst->post_wrap_mode = src->post_wrap_mode;
    dst->rotation_order = src->rotation_order;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::Evaluate_Injected(System.IntPtr,System.Single)", float, anim_curve_evaluate,
              (intptr_t self, float time)) {
    return evaluate_animation_curve(self, time);
}

static intptr_t direct_curve_handle(Il2CppObject* self) {
    static DirectMPtrField field;
    return field.read(self);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::Evaluate(System.Single)", float, anim_curve_evaluate_direct,
              (Il2CppObject* self, float time)) {
    return anim_curve_evaluate(direct_curve_handle(self), time);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_length_Injected(System.IntPtr)", int32_t, anim_curve_get_length,
              (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 0;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    return int32_t(c->keys.size());
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKey_Injected(System.IntPtr,System.Int32,UnityEngine.Keyframe&)", void,
              anim_curve_get_key, (intptr_t self, int32_t index, NativeKeyframe* ret)) {
    if (!ret) return;
    *ret = NativeKeyframe{};
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    if (index >= 0 && size_t(index) < c->keys.size()) *ret = c->keys[size_t(index)];
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_length()", int32_t, anim_curve_get_length_direct,
              (Il2CppObject* self)) {
    return anim_curve_get_length(direct_curve_handle(self));
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKey_Injected(System.Int32,UnityEngine.Keyframe&)", void,
              anim_curve_get_key_direct, (Il2CppObject* self, int32_t index, NativeKeyframe* ret)) {
    anim_curve_get_key(direct_curve_handle(self), index, ret);
}

namespace {

void smooth_curve_tangent_locked(NativeAnimationCurve& c, int32_t index, float weight, bool set_weights) {
    // Match Unity's RecalculateSplineSlope: curves with fewer than 2 keys have no neighbor slopes.
    if (c.keys.size() < 2 || index < 0 || size_t(index) >= c.keys.size()) return;
    constexpr float kDefaultWeight = 1.0f / 3.0f;
    NativeKeyframe& k = c.keys[size_t(index)];
    const bool has_left = index > 0;
    const bool has_right = size_t(index) + 1 < c.keys.size();
    float tangent = 0.0f;
    if (has_left && has_right) {
        const NativeKeyframe& prev = c.keys[size_t(index - 1)];
        const NativeKeyframe& next = c.keys[size_t(index + 1)];
        const float dt_l = k.time - prev.time;
        const float dt_r = next.time - k.time;
        const float sl = dt_l > 0.0f ? (k.value - prev.value) / dt_l : 0.0f;
        const float sr = dt_r > 0.0f ? (next.value - k.value) / dt_r : 0.0f;
        tangent = 0.5f * ((1.0f + weight) * sl + (1.0f - weight) * sr);
        if (set_weights) {
            k.weighted_mode = 0;
            k.in_weight = kDefaultWeight;
            k.out_weight = kDefaultWeight;
        }
    } else if (has_right) {
        const NativeKeyframe& next = c.keys[size_t(index + 1)];
        const float dt_r = next.time - k.time;
        tangent = dt_r > 0.0f ? (next.value - k.value) / dt_r : 0.0f;
        if (set_weights) {
            k.weighted_mode = 0;
            k.out_weight = kDefaultWeight;
        }
    } else if (has_left) {
        const NativeKeyframe& prev = c.keys[size_t(index - 1)];
        const float dt_l = k.time - prev.time;
        tangent = dt_l > 0.0f ? (k.value - prev.value) / dt_l : 0.0f;
        if (set_weights) {
            k.weighted_mode = 0;
            k.in_weight = kDefaultWeight;
        }
    }
    k.in_tangent = tangent;
    k.out_tangent = tangent;
}

}  // namespace

RADICAL_ICALL("UnityEngine.AnimationCurve::AddKey_Injected(System.IntPtr,System.Single,System.Single)", int32_t,
              anim_curve_add_key_tv, (intptr_t self, float time, float value)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return -1;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    NativeKeyframe k;
    k.time = time;
    k.value = value;
    k.in_weight = 1.0f / 3.0f;
    k.out_weight = 1.0f / 3.0f;
    const int32_t idx = c->add_key_locked(k);
    if (idx >= 0) {
        smooth_curve_tangent_locked(*c, idx, 0.0f, false);
        if (idx > 0) smooth_curve_tangent_locked(*c, idx - 1, 0.0f, false);
        if (size_t(idx) + 1 < c->keys.size()) smooth_curve_tangent_locked(*c, idx + 1, 0.0f, false);
    }
    return idx;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::AddKey_Internal_Injected(System.IntPtr,UnityEngine.Keyframe&)", int32_t,
              anim_curve_add_key_kf, (intptr_t self, const NativeKeyframe* key)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    return (c && key) ? c->add_key(*key) : -1;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::MoveKey_Injected(System.IntPtr,System.Int32,UnityEngine.Keyframe&)", int32_t,
              anim_curve_move_key, (intptr_t self, int32_t index, const NativeKeyframe* key)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c || !key) return -1;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    if (index < 0 || size_t(index) >= c->keys.size()) return -1;
    c->keys.erase(c->keys.begin() + index);
    return c->add_key_locked(*key);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::ClearKeys_Injected(System.IntPtr)", void, anim_curve_clear_keys,
              (intptr_t self)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
        c->keys.clear();
    }
}

RADICAL_ICALL("UnityEngine.AnimationCurve::RemoveKey_Injected(System.IntPtr,System.Int32)", void,
              anim_curve_remove_key, (intptr_t self, int32_t index)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    if (index >= 0 && size_t(index) < c->keys.size()) c->keys.erase(c->keys.begin() + index);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKeys()", Il2CppArray*, anim_curve_get_keys_direct,
              (Il2CppObject* self)) {
    // Unity 2020 returns a managed copy. Snapshot before allocating so a GC
    // or finalizer never runs under the curve lock.
    std::vector<NativeKeyframe> keys;
    if (auto curve = acquire_animation_curve(direct_curve_handle(self))) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(curve->mutex);
        keys = curve->keys;
    }
    auto* element = managed::find_class("UnityEngine", "Keyframe");
    if (!element) return nullptr;
    auto* result = il2cpp::il2cpp_array_new(element, keys.size());
    if (result && !keys.empty())
        std::memcpy(managed::array_data(result), keys.data(), keys.size() * sizeof(NativeKeyframe));
    return result;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_keys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, anim_curve_get_keys_6000_3, (intptr_t self, BlittableArrayWrapper* ret)) {
    anim_curve_get_keys_impl(self, ret);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKeys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, anim_curve_get_keys_6000_0, (intptr_t self, BlittableArrayWrapper* ret)) {
    anim_curve_get_keys_impl(self, ret);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKeysArray_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, anim_curve_get_keys_array, (intptr_t self, BlittableArrayWrapper* ret)) {
    anim_curve_get_keys_impl(self, ret);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKeysWithSpan_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, anim_curve_get_keys_span, (intptr_t self, ManagedSpanWrapper* dst)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c || !dst || !dst->begin || dst->length <= 0) return;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    size_t n = std::min(c->keys.size(), size_t(dst->length));
    if (n > 0) std::memcpy(dst->begin, c->keys.data(), n * sizeof(NativeKeyframe));
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_keys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, anim_curve_set_keys_6000_3, (intptr_t self, ManagedSpanWrapper* keys)) {
    anim_curve_set_keys_impl(self, keys);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::SetKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, anim_curve_set_keys_common, (intptr_t self, ManagedSpanWrapper* keys)) {
    anim_curve_set_keys_impl(self, keys);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetHashCode_Injected(System.IntPtr)", int32_t, anim_curve_hash,
              (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 0;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    uint32_t h = 2166136261u;
    auto mix = [&](uint32_t v) {
        h ^= v;
        h *= 16777619u;
    };
    mix(uint32_t(c->pre_wrap_mode));
    mix(uint32_t(c->post_wrap_mode));
    for (const NativeKeyframe& k : c->keys) {
        uint32_t t = 0, v = 0;
        std::memcpy(&t, &k.time, 4);
        std::memcpy(&v, &k.value, 4);
        mix(t);
        mix(v);
    }
    return int32_t(h);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::SmoothTangents_Injected(System.IntPtr,System.Int32,System.Single)", void,
              anim_curve_smooth_tangents, (intptr_t self, int32_t index, float weight)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
        smooth_curve_tangent_locked(*c, index, weight, true);
    }
}

RADICAL_ICALL("UnityEngine.AnimationCurve::SmoothTangents(System.Int32,System.Single)", void,
              anim_curve_smooth_tangents_direct, (Il2CppObject* self, int32_t index, float weight)) {
    anim_curve_smooth_tangents(direct_curve_handle(self), index, weight);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_preWrapMode_Injected(System.IntPtr)", int32_t,
              anim_curve_get_pre_wrap, (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 8;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    return c->pre_wrap_mode;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_preWrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)", void,
              anim_curve_set_pre_wrap, (intptr_t self, int32_t mode)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
        c->pre_wrap_mode = mode;
    }
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_postWrapMode_Injected(System.IntPtr)", int32_t,
              anim_curve_get_post_wrap, (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 8;
    std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
    return c->post_wrap_mode;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_postWrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)", void,
              anim_curve_set_post_wrap, (intptr_t self, int32_t mode)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(c->mutex);
        c->post_wrap_mode = mode;
    }
}

RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_Equals(System.IntPtr)", bool, anim_curve_equals_direct,
              (Il2CppObject* self, intptr_t other)) {
    return anim_curve_equals(direct_curve_handle(self), other);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::SetKeys(UnityEngine.Keyframe[])", void, anim_curve_set_keys_direct,
              (Il2CppObject* self, Il2CppArray* keys)) {
    ManagedSpanWrapper span =
        keys ? ManagedSpanWrapper{managed::array_data(keys), int32_t(il2cpp::il2cpp_array_length(keys))}
             : ManagedSpanWrapper{nullptr, 0};
    anim_curve_set_keys_impl(direct_curve_handle(self), &span);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_preWrapMode()", int32_t, anim_curve_get_pre_wrap_direct,
              (Il2CppObject* self)) {
    return anim_curve_get_pre_wrap(direct_curve_handle(self));
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_preWrapMode(UnityEngine.WrapMode)", void,
              anim_curve_set_pre_wrap_direct, (Il2CppObject* self, int32_t mode)) {
    anim_curve_set_pre_wrap(direct_curve_handle(self), mode);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_postWrapMode()", int32_t, anim_curve_get_post_wrap_direct,
              (Il2CppObject* self)) {
    return anim_curve_get_post_wrap(direct_curve_handle(self));
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_postWrapMode(UnityEngine.WrapMode)", void,
              anim_curve_set_post_wrap_direct, (Il2CppObject* self, int32_t mode)) {
    anim_curve_set_post_wrap(direct_curve_handle(self), mode);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::AddKey(System.Single,System.Single)", int32_t, anim_curve_add_key_tv_direct,
              (Il2CppObject* self, float time, float value)) {
    return anim_curve_add_key_tv(direct_curve_handle(self), time, value);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::AddKey_Internal_Injected(UnityEngine.Keyframe&)", int32_t,
              anim_curve_add_key_kf_direct, (Il2CppObject* self, const NativeKeyframe* key)) {
    return anim_curve_add_key_kf(direct_curve_handle(self), key);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::MoveKey_Injected(System.Int32,UnityEngine.Keyframe&)", int32_t,
              anim_curve_move_key_direct, (Il2CppObject* self, int32_t index, const NativeKeyframe* key)) {
    return anim_curve_move_key(direct_curve_handle(self), index, key);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::RemoveKey(System.Int32)", void, anim_curve_remove_key_direct,
              (Il2CppObject* self, int32_t index)) {
    anim_curve_remove_key(direct_curve_handle(self), index);
}

// --- Gradient ------------------------------------------------------------------------------

namespace {

intptr_t direct_gradient_handle(Il2CppObject* self) {
    static DirectMPtrField field;
    return field.read(self);
}

}  // namespace

RADICAL_ICALL("UnityEngine.Gradient::Init()", intptr_t, gradient_init, ()) { return create_gradient(); }

RADICAL_ICALL("UnityEngine.Gradient::Cleanup_Injected(System.IntPtr)", void, gradient_cleanup, (intptr_t self)) {
    destroy_gradient(self);
}

RADICAL_ICALL("UnityEngine.Gradient::Cleanup()", void, gradient_cleanup_direct, (Il2CppObject* self)) {
    destroy_gradient(direct_gradient_handle(self));
}

RADICAL_ICALL("UnityEngine.Gradient::Evaluate_Injected(System.IntPtr,System.Single,UnityEngine.Color&)", void,
              gradient_evaluate, (intptr_t self, float time, Color* ret)) {
    if (!ret) return;
    *ret = evaluate_gradient(self, time);
}

RADICAL_ICALL("UnityEngine.Gradient::Evaluate_Injected(System.Single,UnityEngine.Color&)", void,
              gradient_evaluate_direct, (Il2CppObject* self, float time, Color* ret)) {
    gradient_evaluate(direct_gradient_handle(self), time, ret);
}

RADICAL_ICALL("UnityEngine.Gradient::Internal_Equals_Injected(System.IntPtr,System.IntPtr)", bool,
              gradient_internal_equals, (intptr_t self, intptr_t other)) {
    return gradients_equal(self, other);
}

RADICAL_ICALL("UnityEngine.Gradient::Internal_Equals(System.IntPtr)", bool, gradient_internal_equals_direct,
              (Il2CppObject* self, intptr_t other)) {
    return gradients_equal(direct_gradient_handle(self), other);
}

RADICAL_ICALL("UnityEngine.Gradient::get_colorKeys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, gradient_get_color_keys, (intptr_t self, BlittableArrayWrapper* ret)) {
    if (!ret) return;
    bindings::fill_blittable_array(ret, nullptr, 0, 0);
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    std::vector<GradientColorKey> keys;
    g.get_color_keys(keys);
    bindings::fill_blittable_array(ret, keys);
}

RADICAL_ICALL("UnityEngine.Gradient::get_colorKeys()", Il2CppArray*, gradient_get_color_keys_direct,
              (Il2CppObject* self)) {
    NativeGradient g;
    std::vector<GradientColorKey> keys;
    if (copy_gradient(direct_gradient_handle(self), g)) g.get_color_keys(keys);
    Il2CppClass* elem = managed::find_class("UnityEngine", "GradientColorKey");
    if (!elem) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, keys.size());
    if (arr && !keys.empty())
        std::memcpy(managed::array_data(arr), keys.data(), keys.size() * sizeof(GradientColorKey));
    return arr;
}

RADICAL_ICALL("UnityEngine.Gradient::set_colorKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_set_color_keys, (intptr_t self, ManagedSpanWrapper* span)) {
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    const auto* keys = (span && span->begin && span->length > 0)
                           ? static_cast<const GradientColorKey*>(span->begin)
                           : nullptr;
    g.set_color_keys(keys, keys ? size_t(span->length) : 0u);
    update_gradient(self, g);
}

RADICAL_ICALL("UnityEngine.Gradient::set_colorKeys(UnityEngine.GradientColorKey[])", void,
              gradient_set_color_keys_direct, (Il2CppObject* self, Il2CppArray* arr)) {
    const intptr_t h = direct_gradient_handle(self);
    NativeGradient g;
    if (!copy_gradient(h, g)) return;
    const size_t n = arr ? il2cpp::il2cpp_array_length(arr) : 0u;
    const auto* keys = n ? static_cast<const GradientColorKey*>(managed::array_data(arr)) : nullptr;
    g.set_color_keys(keys, n);
    update_gradient(h, g);
}

RADICAL_ICALL("UnityEngine.Gradient::get_alphaKeys_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              void, gradient_get_alpha_keys, (intptr_t self, BlittableArrayWrapper* ret)) {
    if (!ret) return;
    bindings::fill_blittable_array(ret, nullptr, 0, 0);
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    std::vector<GradientAlphaKey> keys;
    g.get_alpha_keys(keys);
    bindings::fill_blittable_array(ret, keys);
}

RADICAL_ICALL("UnityEngine.Gradient::get_alphaKeys()", Il2CppArray*, gradient_get_alpha_keys_direct,
              (Il2CppObject* self)) {
    NativeGradient g;
    std::vector<GradientAlphaKey> keys;
    if (copy_gradient(direct_gradient_handle(self), g)) g.get_alpha_keys(keys);
    Il2CppClass* elem = managed::find_class("UnityEngine", "GradientAlphaKey");
    if (!elem) return nullptr;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, keys.size());
    if (arr && !keys.empty())
        std::memcpy(managed::array_data(arr), keys.data(), keys.size() * sizeof(GradientAlphaKey));
    return arr;
}

RADICAL_ICALL("UnityEngine.Gradient::set_alphaKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_set_alpha_keys, (intptr_t self, ManagedSpanWrapper* span)) {
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    const auto* keys = (span && span->begin && span->length > 0)
                           ? static_cast<const GradientAlphaKey*>(span->begin)
                           : nullptr;
    g.set_alpha_keys(keys, keys ? size_t(span->length) : 0u);
    update_gradient(self, g);
}

RADICAL_ICALL("UnityEngine.Gradient::set_alphaKeys(UnityEngine.GradientAlphaKey[])", void,
              gradient_set_alpha_keys_direct, (Il2CppObject* self, Il2CppArray* arr)) {
    const intptr_t h = direct_gradient_handle(self);
    NativeGradient g;
    if (!copy_gradient(h, g)) return;
    const size_t n = arr ? il2cpp::il2cpp_array_length(arr) : 0u;
    const auto* keys = n ? static_cast<const GradientAlphaKey*>(managed::array_data(arr)) : nullptr;
    g.set_alpha_keys(keys, n);
    update_gradient(h, g);
}

RADICAL_ICALL("UnityEngine.Gradient::get_colorKeyCount_Injected(System.IntPtr)", int32_t,
              gradient_get_color_key_count, (intptr_t self)) {
    NativeGradient g;
    return copy_gradient(self, g) ? std::clamp<int32_t>(g.color_count, 1, 8) : 0;
}

RADICAL_ICALL("UnityEngine.Gradient::get_alphaKeyCount_Injected(System.IntPtr)", int32_t,
              gradient_get_alpha_key_count, (intptr_t self)) {
    NativeGradient g;
    return copy_gradient(self, g) ? std::clamp<int32_t>(g.alpha_count, 1, 8) : 0;
}

RADICAL_ICALL("UnityEngine.Gradient::GetColorKeysWithSpan_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_get_color_keys_span, (intptr_t self, ManagedSpanWrapper* dst)) {
    if (!dst || !dst->begin || dst->length <= 0) return;
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    std::vector<GradientColorKey> keys;
    g.get_color_keys(keys);
    const size_t n = std::min(keys.size(), size_t(dst->length));
    if (n > 0) std::memcpy(dst->begin, keys.data(), n * sizeof(GradientColorKey));
}

RADICAL_ICALL("UnityEngine.Gradient::GetAlphaKeysWithSpan_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_get_alpha_keys_span, (intptr_t self, ManagedSpanWrapper* dst)) {
    if (!dst || !dst->begin || dst->length <= 0) return;
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    std::vector<GradientAlphaKey> keys;
    g.get_alpha_keys(keys);
    const size_t n = std::min(keys.size(), size_t(dst->length));
    if (n > 0) std::memcpy(dst->begin, keys.data(), n * sizeof(GradientAlphaKey));
}

RADICAL_ICALL("UnityEngine.Gradient::SetColorKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_set_color_keys_fn, (intptr_t self, ManagedSpanWrapper* span)) {
    gradient_set_color_keys(self, span);
}

RADICAL_ICALL("UnityEngine.Gradient::SetAlphaKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_set_alpha_keys_fn, (intptr_t self, ManagedSpanWrapper* span)) {
    gradient_set_alpha_keys(self, span);
}

RADICAL_ICALL("UnityEngine.Gradient::get_mode_Injected(System.IntPtr)", int32_t, gradient_get_mode, (intptr_t self)) {
    NativeGradient g;
    return copy_gradient(self, g) ? g.mode : 0;
}

RADICAL_ICALL("UnityEngine.Gradient::set_mode_Injected(System.IntPtr,UnityEngine.GradientMode)", void,
              gradient_set_mode, (intptr_t self, int32_t mode)) {
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    g.mode = mode;
    update_gradient(self, g);
}

RADICAL_ICALL("UnityEngine.Gradient::get_mode()", int32_t, gradient_get_mode_direct, (Il2CppObject* self)) {
    return gradient_get_mode(direct_gradient_handle(self));
}

RADICAL_ICALL("UnityEngine.Gradient::set_mode(UnityEngine.GradientMode)", void, gradient_set_mode_direct,
              (Il2CppObject* self, int32_t mode)) {
    gradient_set_mode(direct_gradient_handle(self), mode);
}

RADICAL_ICALL("UnityEngine.Gradient::get_colorSpace_Injected(System.IntPtr)", int32_t, gradient_get_color_space,
              (intptr_t self)) {
    NativeGradient g;
    return copy_gradient(self, g) ? g.color_space : -1;
}

RADICAL_ICALL("UnityEngine.Gradient::set_colorSpace_Injected(System.IntPtr,UnityEngine.ColorSpace)", void,
              gradient_set_color_space, (intptr_t self, int32_t space)) {
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    g.color_space = space;
    update_gradient(self, g);
}

RADICAL_ICALL("UnityEngine.Gradient::SetKeys_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, gradient_set_keys,
              (intptr_t self, ManagedSpanWrapper* color_keys, ManagedSpanWrapper* alpha_keys)) {
    NativeGradient g;
    if (!copy_gradient(self, g)) return;
    const auto* ck = (color_keys && color_keys->begin && color_keys->length > 0)
                         ? static_cast<const GradientColorKey*>(color_keys->begin)
                         : nullptr;
    const auto* ak = (alpha_keys && alpha_keys->begin && alpha_keys->length > 0)
                         ? static_cast<const GradientAlphaKey*>(alpha_keys->begin)
                         : nullptr;
    g.set_color_keys(ck, ck ? size_t(color_keys->length) : 0u);
    g.set_alpha_keys(ak, ak ? size_t(alpha_keys->length) : 0u);
    update_gradient(self, g);
}

RADICAL_ICALL("UnityEngine.Gradient::SetKeys(UnityEngine.GradientColorKey[],UnityEngine.GradientAlphaKey[])", void,
              gradient_set_keys_direct, (Il2CppObject* self, Il2CppArray* color_keys, Il2CppArray* alpha_keys)) {
    const intptr_t h = direct_gradient_handle(self);
    NativeGradient g;
    if (!copy_gradient(h, g)) return;
    const size_t cn = color_keys ? il2cpp::il2cpp_array_length(color_keys) : 0u;
    const size_t an = alpha_keys ? il2cpp::il2cpp_array_length(alpha_keys) : 0u;
    const auto* ck = cn ? static_cast<const GradientColorKey*>(managed::array_data(color_keys)) : nullptr;
    const auto* ak = an ? static_cast<const GradientAlphaKey*>(managed::array_data(alpha_keys)) : nullptr;
    g.set_color_keys(ck, cn);
    g.set_alpha_keys(ak, an);
    update_gradient(h, g);
}

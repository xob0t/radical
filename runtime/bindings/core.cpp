// Icalls for object identity and the GameObject/Component model, and the bindings allocator.
//
// Unity 6 binding conventions (UnityEngine.CoreModule):
// - instance icalls take `IntPtr _unity_self` = UnityEngine.Object.m_CachedPtr, our Object*;
//   managed wrappers throw NullReferenceException before calling when it is zero;
// - objects come back as a GCHandle in an IntPtr (Unmarshal.UnmarshalUnityObject);
// - strings go in and out as ManagedSpanWrapper (UTF-16); out-strings are freed by managed
//   code through BindingsAllocator.Free.
#include <cstdlib>

#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

Il2CppClass* class_of(Il2CppReflectionType* type) {
    return type ? il2cpp::il2cpp_class_from_system_type(type) : nullptr;
}

GameObject* game_object_of(intptr_t self) {
    Object* o = object_from_ptr(self);
    if (!o) return nullptr;
    if (o->class_id == ClassID::GameObject) return static_cast<GameObject*>(o);
    if (auto* c = dynamic_cast<Component*>(o)) return c->game_object;
    return nullptr;
}

// GetComponent<T>: native code stores the result in CastHelper<T>.t, the pointer-sized
// field just before `one_further`.
void get_component_fast_path(intptr_t self, Il2CppReflectionType* type, intptr_t one_further) {
    Component* c = player::get_component(game_object_of(self), class_of(type));
    Il2CppObject* wrapper = managed::wrapper_of(c);
    *reinterpret_cast<Il2CppObject**>(one_further - sizeof(void*)) = wrapper;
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

// --- Object ------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject()", int32_t, object_instance_id_offset, ()) {
    return instance_id_offset();
}

RADICAL_ICALL("UnityEngine.Object::CurrentThreadIsMainThread()", bool, object_current_thread_is_main, ()) {
    return profile::on_main();
}

RADICAL_ICALL("UnityEngine.Object::GetName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              object_get_name, (intptr_t self, ManagedSpanWrapper* ret)) {
    Object* o = object_from_ptr(self);
    managed::set_out_string(ret, o ? o->name : std::string());
}

RADICAL_ICALL("UnityEngine.Object::SetName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              object_set_name, (intptr_t self, ManagedSpanWrapper* name)) {
    if (Object* o = object_from_ptr(self)) o->name = managed::to_utf8(name);
}

RADICAL_ICALL("UnityEngine.Object::get_hideFlags_Injected(System.IntPtr)", int32_t, object_get_hide_flags, (intptr_t self)) {
    Object* o = object_from_ptr(self);
    return o ? int32_t(o->hide_flags) : 0;
}

RADICAL_ICALL("UnityEngine.Object::set_hideFlags_Injected(System.IntPtr,UnityEngine.HideFlags)", void,
              object_set_hide_flags, (intptr_t self, int32_t flags)) {
    if (Object* o = object_from_ptr(self)) o->hide_flags = uint32_t(flags);
}

RADICAL_ICALL("UnityEngine.Object::DontDestroyOnLoad_Injected(System.IntPtr)", void, object_dont_destroy_on_load,
              (intptr_t self)) {
    // One scene, never unloaded: nothing to do.
}

// --- GameObject --------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.GameObject::Internal_CreateGameObject_Injected(UnityEngine.GameObject,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, game_object_create, (Il2CppObject* self, ManagedSpanWrapper* name)) {
    std::string n = name && name->begin ? managed::to_utf8(name) : std::string("New Game Object");
    GameObject* go = player::create_game_object(n, self);
    RLOG("objects", "new GameObject('%s') -> %d", go->name.c_str(), go->instance_id);
}

RADICAL_ICALL("UnityEngine.GameObject::Internal_AddComponentWithType_Injected(System.IntPtr,System.Type)", intptr_t,
              game_object_add_component, (intptr_t self, Il2CppReflectionType* type)) {
    GameObject* go = object_cast<GameObject>(self);
    Il2CppClass* klass = class_of(type);
    if (!klass || managed::is_subclass(klass, managed::classes.mono_behaviour))
        RLOG("objects", "AddComponent(%s) on '%s'", klass ? managed::class_full_name(klass).c_str() : "null",
             go ? go->name.c_str() : "?");
    return managed::return_object(player::add_component(go, klass));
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

RADICAL_ICALL("UnityEngine.GameObject::get_transform_Injected(System.IntPtr)", intptr_t, game_object_get_transform,
              (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return managed::return_object(go ? go->transform() : nullptr);
}

RADICAL_ICALL("UnityEngine.GameObject::get_activeSelf_Injected(System.IntPtr)", bool, game_object_get_active_self,
              (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return go && go->active;
}

RADICAL_ICALL("UnityEngine.GameObject::get_activeInHierarchy_Injected(System.IntPtr)", bool,
              game_object_get_active_in_hierarchy, (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    if (!go) return false;
    for (Transform* t = go->transform(); t; t = t->parent)
        if (!t->game_object->active) return false;
    return true;
}

RADICAL_ICALL("UnityEngine.GameObject::get_layer_Injected(System.IntPtr)", int32_t, game_object_get_layer, (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return go ? go->layer : 0;
}

RADICAL_ICALL("UnityEngine.GameObject::set_layer_Injected(System.IntPtr,System.Int32)", void, game_object_set_layer,
              (intptr_t self, int32_t layer)) {
    if (GameObject* go = object_cast<GameObject>(self)) go->layer = layer;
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

RADICAL_ICALL("UnityEngine.Behaviour::get_enabled_Injected(System.IntPtr)", bool, behaviour_get_enabled, (intptr_t self)) {
    Behaviour* b = object_cast<Behaviour>(self);
    return b && b->enabled;
}

RADICAL_ICALL("UnityEngine.Behaviour::set_enabled_Injected(System.IntPtr,System.Boolean)", void, behaviour_set_enabled,
              (intptr_t self, bool enabled)) {
    // No OnEnable/OnDisable dispatch yet: logged so a run shows when it would matter.
    Behaviour* b = object_cast<Behaviour>(self);
    if (!b) return;
    if (b->enabled != enabled && b->class_id == ClassID::MonoBehaviour)
        RWARN("objects", "enabled=%d on script %s: OnEnable/OnDisable not sent", enabled,
              managed::class_full_name(b->managed_class).c_str());
    b->enabled = enabled;
}

RADICAL_ICALL("UnityEngine.Behaviour::get_isActiveAndEnabled_Injected(System.IntPtr)", bool,
              behaviour_get_is_active_and_enabled, (intptr_t self)) {
    Behaviour* b = object_cast<Behaviour>(self);
    return b && b->enabled && b->game_object && b->game_object->active;
}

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

// --- Transform -----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Transform::get_position_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_position, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->position() : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Transform::get_localPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_local_position, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->local_position : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Transform::set_localPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_set_local_position, (intptr_t self, Vector3* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->local_position = *value;
}

RADICAL_ICALL("UnityEngine.Transform::get_rotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_get_rotation, (intptr_t self, Quaternion* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->rotation() : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Transform::set_localScale_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_set_local_scale, (intptr_t self, Vector3* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->local_scale = *value;
}

RADICAL_ICALL("UnityEngine.Transform::get_childCount_Injected(System.IntPtr)", int32_t, transform_get_child_count,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    return t ? int32_t(t->children.size()) : 0;
}

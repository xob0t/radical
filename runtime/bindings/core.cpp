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
#include <memory>
#include <mutex>

#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "player/player.h"
#include "render/matrix.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::BlittableArrayWrapper;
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

// Fill a managed List<T> (`result_list`) with `comps`, or allocate and return a new array.
Il2CppArray* return_components(const std::vector<Component*>& comps, Il2CppClass* type, bool use_search_type_for_array,
                               Il2CppObject* result_list) {
    std::vector<Il2CppObject*> wrappers;
    wrappers.reserve(comps.size());
    for (Component* c : comps)
        if (Il2CppObject* w = managed::wrapper_of(c)) wrappers.push_back(w);

    if (result_list) {
        Il2CppClass* list_class = il2cpp::il2cpp_object_get_class(result_list);
        FieldInfo* items_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_items");
        FieldInfo* size_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_size");
        FieldInfo* version_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_version");
        if (!items_f || !size_f) return nullptr;
        auto* lb = reinterpret_cast<uint8_t*>(result_list);
        size_t items_off = il2cpp::il2cpp_field_get_offset(items_f);
        size_t size_off = il2cpp::il2cpp_field_get_offset(size_f);
        Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(lb + items_off);
        int32_t old_size = 0;
        std::memcpy(&old_size, lb + size_off, sizeof old_size);
        Il2CppClass* arr_class = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items_f));
        Il2CppClass* elem = arr_class ? il2cpp::il2cpp_class_get_element_class(arr_class) : managed::classes.component;
        if (!arr || il2cpp::il2cpp_array_length(arr) < wrappers.size()) {
            arr = il2cpp::il2cpp_array_new(elem, wrappers.size());
            managed::store_ref(result_list, lb + items_off, reinterpret_cast<Il2CppObject*>(arr));
        }
        auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
        for (size_t i = 0; i < wrappers.size(); i++)
            managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wrappers[i]);
        uintptr_t arr_len = il2cpp::il2cpp_array_length(arr);
        for (size_t i = wrappers.size(); i < size_t(old_size) && i < arr_len; i++)
            managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], nullptr);
        int32_t new_size = int32_t(wrappers.size());
        std::memcpy(lb + size_off, &new_size, sizeof new_size);
        if (version_f) {
            size_t voff = il2cpp::il2cpp_field_get_offset(version_f);
            int32_t v = 0;
            std::memcpy(&v, lb + voff, sizeof v);
            v++;
            std::memcpy(lb + voff, &v, sizeof v);
        }
        return nullptr;
    }

    Il2CppClass* elem = use_search_type_for_array && type ? type : managed::classes.component;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, wrappers.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < wrappers.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wrappers[i]);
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
    player::destroy_immediate(object_from_ptr(obj));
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

RADICAL_ICALL("UnityEngine.ScriptableObject::SetDirty_Injected(System.IntPtr)", void, scriptable_object_set_dirty,
              (intptr_t self)) {}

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
    std::vector<Component*> out;
    player::get_components(game_object_of(self), k, recursive, include_inactive, reverse, out);
    return return_components(out, k, use_search_type_as_array_return_type, result_list);
}

RADICAL_ICALL("UnityEngine.GameObject::SetActive_Injected(System.IntPtr,System.Boolean)", void, game_object_set_active,
              (intptr_t self, bool value)) {
    player::set_active(object_cast<GameObject>(self), value);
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
    return go && go->active;
}

RADICAL_ICALL("UnityEngine.GameObject::get_activeInHierarchy_Injected(System.IntPtr)", bool,
              game_object_get_active_in_hierarchy, (intptr_t self)) {
    return player::active_in_hierarchy(object_cast<GameObject>(self));
}

RADICAL_ICALL("UnityEngine.GameObject::get_layer_Injected(System.IntPtr)", int32_t, game_object_get_layer, (intptr_t self)) {
    GameObject* go = object_cast<GameObject>(self);
    return go ? go->layer : 0;
}

RADICAL_ICALL("UnityEngine.GameObject::set_layer_Injected(System.IntPtr,System.Int32)", void, game_object_set_layer,
              (intptr_t self, int32_t layer)) {
    if (GameObject* go = object_cast<GameObject>(self)) go->layer = layer;
}

RADICAL_ICALL("UnityEngine.GameObject::get_scene_Injected(System.IntPtr,UnityEngine.SceneManagement.Scene&)", void,
              game_object_get_scene, (intptr_t self, int32_t* ret)) {
    GameObject* go = object_cast<GameObject>(self);
    *ret = go ? go->scene_handle : 0;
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
    std::vector<Component*> out;
    player::get_components(game_object_of(self), k, false, true, false, out);
    return_components(out, k, false, result_list);
}

RADICAL_ICALL("UnityEngine.Behaviour::get_enabled_Injected(System.IntPtr)", bool, behaviour_get_enabled, (intptr_t self)) {
    Behaviour* b = object_cast<Behaviour>(self);
    return b && b->enabled;
}

RADICAL_ICALL("UnityEngine.Behaviour::set_enabled_Injected(System.IntPtr,System.Boolean)", void, behaviour_set_enabled,
              (intptr_t self, bool enabled)) {
    player::set_behaviour_enabled(object_cast<Behaviour>(self), enabled);
}

RADICAL_ICALL("UnityEngine.Behaviour::get_isActiveAndEnabled_Injected(System.IntPtr)", bool,
              behaviour_get_is_active_and_enabled, (intptr_t self)) {
    Behaviour* b = object_cast<Behaviour>(self);
    return b && b->enabled && b->game_object && player::active_in_hierarchy(b->game_object);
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

RADICAL_ICALL("UnityEngine.MonoBehaviour::IsInvoking_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, mono_behaviour_is_invoking, (intptr_t self, ManagedSpanWrapper* method_name)) {
    return player::is_invoking(object_cast<MonoBehaviour>(self), managed::to_utf8(method_name));
}

RADICAL_ICALL("UnityEngine.MonoBehaviour::Internal_IsInvokingAll_Injected(System.IntPtr)", bool,
              mono_behaviour_is_invoking_all, (intptr_t self)) {
    return player::is_invoking(object_cast<MonoBehaviour>(self));
}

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
    *ret = t ? t->effective_local_position() : Vector3{0, 0, 0};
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

RADICAL_ICALL("UnityEngine.Transform::get_localRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_get_local_rotation, (intptr_t self, Quaternion* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->local_rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Transform::set_localRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              transform_set_local_rotation, (intptr_t self, Quaternion* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->local_rotation = *value;
}

RADICAL_ICALL("UnityEngine.Transform::get_localScale_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_get_local_scale, (intptr_t self, Vector3* ret)) {
    Transform* t = object_cast<Transform>(self);
    *ret = t ? t->local_scale : Vector3{1, 1, 1};
}

RADICAL_ICALL("UnityEngine.Transform::set_localScale_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              transform_set_local_scale, (intptr_t self, Vector3* value)) {
    if (Transform* t = object_cast<Transform>(self)) t->local_scale = *value;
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

RADICAL_ICALL("UnityEngine.Transform::GetRoot_Injected(System.IntPtr)", intptr_t, transform_get_root,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    if (!t) return 0;
    while (t->parent) t = t->parent;
    return managed::return_object(t);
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

RADICAL_ICALL("UnityEngine.Transform::GetChild_Injected(System.IntPtr,System.Int32)", intptr_t, transform_get_child,
              (intptr_t self, int32_t index)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || index < 0 || size_t(index) >= t->children.size()) return 0;
    return managed::return_object(t->children[size_t(index)]);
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
    auto& kids = t->parent->children;
    auto it = std::find(kids.begin(), kids.end(), t);
    if (it == kids.end()) return;
    kids.erase(it);
    if (index < 0) index = 0;
    if (size_t(index) > kids.size()) index = int32_t(kids.size());
    kids.insert(kids.begin() + index, t);
}

RADICAL_ICALL("UnityEngine.Transform::SetAsFirstSibling_Injected(System.IntPtr)", void, transform_set_as_first_sibling,
              (intptr_t self)) {
    transform_set_sibling_index(self, 0);
}

RADICAL_ICALL("UnityEngine.Transform::SetAsLastSibling_Injected(System.IntPtr)", void, transform_set_as_last_sibling,
              (intptr_t self)) {
    Transform* t = object_cast<Transform>(self);
    if (!t || !t->parent) return;
    transform_set_sibling_index(self, int32_t(t->parent->children.size()));
}

RADICAL_ICALL("UnityEngine.Transform::FindRelativeTransformWithPath_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean)",
              intptr_t, transform_find_relative, (intptr_t self, ManagedSpanWrapper* path_span, bool is_active_only)) {
    Transform* cur = object_cast<Transform>(self);
    if (!cur) return 0;
    std::string path = managed::to_utf8(path_span);
    if (path.empty()) return managed::return_object(cur);
    size_t pos = 0;
    while (pos < path.size() && cur) {
        size_t slash = path.find('/', pos);
        std::string part = slash == std::string::npos ? path.substr(pos) : path.substr(pos, slash - pos);
        pos = slash == std::string::npos ? path.size() : slash + 1;
        if (part.empty()) continue;
        Transform* next = nullptr;
        for (Transform* ch : cur->children) {
            if (!ch || !ch->game_object) continue;
            if (is_active_only && !ch->game_object->active) continue;
            if (ch->game_object->name == part) {
                next = ch;
                break;
            }
        }
        cur = next;
    }
    return managed::return_object(cur);
}

static render::Matrix4 compute_local_to_world(const Transform* t) {
    if (!t) return render::Matrix4::identity();
    const Transform* chain[64];
    int n = 0;
    for (const Transform* cur = t; cur && n < 64; cur = cur->parent) chain[n++] = cur;
    render::Matrix4 m = render::Matrix4::identity();
    for (int i = n - 1; i >= 0; i--) {
        const Transform* c = chain[i];
        m = m * render::Matrix4::trs(c->effective_local_position(), c->local_rotation, c->local_scale);
    }
    return m;
}

RADICAL_ICALL("UnityEngine.Transform::get_localToWorldMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              transform_get_l2w, (intptr_t self, render::Matrix4* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret) *ret = compute_local_to_world(t);
}

RADICAL_ICALL("UnityEngine.Transform::get_worldToLocalMatrix_Injected(System.IntPtr,UnityEngine.Matrix4x4&)", void,
              transform_get_w2l, (intptr_t self, render::Matrix4* ret)) {
    Transform* t = object_cast<Transform>(self);
    if (ret) *ret = compute_local_to_world(t).inverse();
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
        if (r) t->local_rotation = *r;
    }
}

RADICAL_ICALL("UnityEngine.Transform::GetLocalPositionAndRotation_Injected(System.IntPtr,UnityEngine.Vector3&,UnityEngine.Quaternion&)",
              void, transform_get_local_pos_rot, (intptr_t self, Vector3* p, Quaternion* r)) {
    Transform* t = object_cast<Transform>(self);
    if (p) *p = t ? t->effective_local_position() : Vector3{0, 0, 0};
    if (r) *r = t ? t->local_rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Transform::get_hasChanged_Injected(System.IntPtr)", bool, transform_get_has_changed, (intptr_t self)) {
    return true;
}

RADICAL_ICALL("UnityEngine.Transform::set_hasChanged_Injected(System.IntPtr,System.Boolean)", void, transform_set_has_changed,
              (intptr_t self, bool v)) {}

// --- RectTransform -------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RectTransform::get_rect_Injected(System.IntPtr,UnityEngine.Rect&)", void,
              rect_transform_get_rect, (intptr_t self, Rect* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->rect() : Rect{0, 0, 0, 0};
}

RADICAL_ICALL("UnityEngine.RectTransform::get_anchorMin_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_anchor_min, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->anchor_min : Vector2{0.5f, 0.5f};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_anchorMin_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_anchor_min, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) rt->anchor_min = *value;
}

RADICAL_ICALL("UnityEngine.RectTransform::get_anchorMax_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_anchor_max, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->anchor_max : Vector2{0.5f, 0.5f};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_anchorMax_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_anchor_max, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) rt->anchor_max = *value;
}

RADICAL_ICALL("UnityEngine.RectTransform::get_anchoredPosition_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_anchored_pos, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->anchored_position : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_anchoredPosition_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_anchored_pos, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) rt->anchored_position = *value;
}

RADICAL_ICALL("UnityEngine.RectTransform::get_sizeDelta_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_size_delta, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->size_delta : Vector2{0, 0};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_sizeDelta_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_size_delta, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) rt->size_delta = *value;
}

RADICAL_ICALL("UnityEngine.RectTransform::get_pivot_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_get_pivot, (intptr_t self, Vector2* ret)) {
    RectTransform* rt = object_cast<RectTransform>(self);
    *ret = rt ? rt->pivot : Vector2{0.5f, 0.5f};
}

RADICAL_ICALL("UnityEngine.RectTransform::set_pivot_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              rect_transform_set_pivot, (intptr_t self, Vector2* value)) {
    if (RectTransform* rt = object_cast<RectTransform>(self)) rt->pivot = *value;
}

RADICAL_ICALL("UnityEngine.RectTransform::ForceUpdateRectTransforms_Injected(System.IntPtr)", void,
              rect_transform_force_update, (intptr_t self)) {}

RADICAL_ICALL("UnityEngine.RectTransform::get_sendChildDimensionsChange_Injected(System.IntPtr)", bool,
              rect_transform_get_send_child_dim, (intptr_t self)) {
    return false;
}

RADICAL_ICALL("UnityEngine.RectTransform::set_sendChildDimensionsChange_Injected(System.IntPtr,System.Boolean)", void,
              rect_transform_set_send_child_dim, (intptr_t self, bool v)) {}

// --- PlayableDirector ----------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Internal_GetPlayableAsset_Injected(System.IntPtr)", intptr_t,
              director_get_playable_asset, (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return managed::return_object(pd ? pd->playable_asset() : nullptr);
}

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
    return pd ? pd->play_state : 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::get_time_Injected(System.IntPtr)", double, director_get_time,
              (intptr_t self)) {
    auto* pd = object_cast<PlayableDirector>(self);
    return pd ? pd->time : 0.0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::set_time_Injected(System.IntPtr,System.Double)", void,
              director_set_time, (intptr_t self, double value)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->time = value;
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

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::SetWrapMode_Injected(System.IntPtr,UnityEngine.Playables.DirectorWrapMode)",
              void, director_set_wrap_mode, (intptr_t self, int32_t mode)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->wrap_mode = mode;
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
RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::GetGenericBinding_Injected(System.IntPtr,System.IntPtr)",
              intptr_t, director_get_generic_binding, (intptr_t self, intptr_t key)) {
    auto* pd = object_cast<PlayableDirector>(self);
    Object* k = object_from_ptr(key);
    if (!pd || !k) return 0;
    for (const auto& b : pd->scene_bindings)
        if (b.key_id == k->instance_id) return managed::return_object(b.value_id ? find_object(b.value_id) : nullptr);
    return 0;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::Internal_SetGenericBinding_Injected(System.IntPtr,System.IntPtr,System.IntPtr)",
              void, director_set_generic_binding, (intptr_t self, intptr_t key, intptr_t value)) {
    auto* pd = object_cast<PlayableDirector>(self);
    Object* k = object_from_ptr(key);
    Object* v = object_from_ptr(value);
    if (!pd || !k) return;
    const int32_t value_id = v ? v->instance_id : 0;
    pd->tracks_parsed = false;
    for (auto& b : pd->scene_bindings) {
        if (b.key_id == k->instance_id) {
            b.value_id = value_id;
            return;
        }
    }
    pd->scene_bindings.push_back({k->instance_id, value_id});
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
    auto* pd = object_cast<PlayableDirector>(self);
    Object* k = object_from_ptr(key);
    if (!pd || !k) return;
    auto& bs = pd->scene_bindings;
    const int32_t key_id = k->instance_id;
    bs.erase(std::remove_if(bs.begin(), bs.end(), [&](const auto& b) { return b.key_id == key_id; }), bs.end());
    pd->tracks_parsed = false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::RebuildGraph_Injected(System.IntPtr)", void,
              director_rebuild_graph, (intptr_t self)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->tracks_parsed = false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::RebindPlayableGraphOutputs_Injected(System.IntPtr)", void,
              director_rebind_outputs, (intptr_t self)) {
    if (auto* pd = object_cast<PlayableDirector>(self)) pd->tracks_parsed = false;
}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::ProcessPendingGraphChanges_Injected(System.IntPtr)", void,
              director_process_pending, (intptr_t self)) {}

RADICAL_ICALL("UnityEngine.Playables.PlayableDirector::ResetFrameTiming()", void, director_reset_frame_timing, ()) {}

// --- Animator / AnimationClip ------------------------------------------------------------

namespace {

int32_t animator_string_to_hash(const std::string& s) {
    uint32_t crc = 0xffffffffu;
    for (unsigned char c : s) {
        crc ^= c;
        for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return int32_t(crc ^ 0xffffffffu);
}

struct ManagedAnimatorClipInfo {
    int32_t clip_instance_id;
    float weight;
};
static_assert(sizeof(ManagedAnimatorClipInfo) == 8);

struct ManagedAnimatorStateInfo {
    int32_t name;
    int32_t path;
    int32_t full_path;
    float normalized_time;
    float length;
    float speed;
    float speed_multiplier;
    int32_t tag;
    int32_t loop;
};
static_assert(sizeof(ManagedAnimatorStateInfo) == 36);

}  // namespace

RADICAL_ICALL("UnityEngine.Animator::StringToHash_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              animator_string_to_hash_icall, (ManagedSpanWrapper* name)) {
    return animator_string_to_hash(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Animator::get_speed_Injected(System.IntPtr)", float, animator_get_speed, (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    return a ? a->speed : 1.0f;
}

RADICAL_ICALL("UnityEngine.Animator::set_speed_Injected(System.IntPtr,System.Single)", void, animator_set_speed,
              (intptr_t self, float v)) {
    if (auto* a = object_cast<Animator>(self)) a->speed = v;
}

RADICAL_ICALL("UnityEngine.Animator::get_updateMode_Injected(System.IntPtr)", int32_t, animator_get_update_mode,
              (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    return a ? a->update_mode : 0;
}

RADICAL_ICALL("UnityEngine.Animator::set_updateMode_Injected(System.IntPtr,UnityEngine.AnimatorUpdateMode)", void,
              animator_set_update_mode, (intptr_t self, int32_t mode)) {
    if (auto* a = object_cast<Animator>(self)) a->update_mode = mode;
}

RADICAL_ICALL("UnityEngine.Animator::set_cullingMode_Injected(System.IntPtr,UnityEngine.AnimatorCullingMode)", void,
              animator_set_culling_mode, (intptr_t self, int32_t mode)) {
    if (auto* a = object_cast<Animator>(self)) a->culling_mode = mode;
}

RADICAL_ICALL("UnityEngine.Animator::get_layerCount_Injected(System.IntPtr)", int32_t, animator_get_layer_count,
              (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    if (!a || !a->controller) return 0;
    return int32_t(a->controller->effective_layers().size());
}

RADICAL_ICALL("UnityEngine.Animator::get_isInitialized_Injected(System.IntPtr)", bool, animator_get_is_initialized,
              (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    return a && a->game_object && player::active_in_hierarchy(a->game_object);
}

RADICAL_ICALL("UnityEngine.Animator::get_isHuman_Injected(System.IntPtr)", bool, animator_get_is_human, (intptr_t)) {
    return false;
}

RADICAL_ICALL("UnityEngine.Animator::get_hasRootMotion_Injected(System.IntPtr)", bool, animator_get_has_root_motion,
              (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    return a && a->apply_root_motion;
}

RADICAL_ICALL("UnityEngine.Animator::get_velocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              animator_get_velocity, (intptr_t, Vector3* ret)) {
    *ret = {0, 0, 0};
}

RADICAL_ICALL("UnityEngine.Animator::get_avatar_Injected(System.IntPtr)", intptr_t, animator_get_avatar,
              (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    return managed::return_object(a ? a->avatar() : nullptr);
}

RADICAL_ICALL("UnityEngine.Animator::get_runtimeAnimatorController_Injected(System.IntPtr)", intptr_t,
              animator_get_controller, (intptr_t self)) {
    auto* a = object_cast<Animator>(self);
    return managed::return_object(a ? a->controller : nullptr);
}

RADICAL_ICALL("UnityEngine.Animator::set_runtimeAnimatorController_Injected(System.IntPtr,System.IntPtr)", void,
              animator_set_controller, (intptr_t self, intptr_t ctrl)) {
    auto* a = object_cast<Animator>(self);
    if (!a) return;
    a->controller = object_cast<RuntimeAnimatorController>(ctrl);
    a->layer_states.clear();
    a->ensure_initialized();
}

RADICAL_ICALL("UnityEngine.Animator::IsInTransition_Injected(System.IntPtr,System.Int32)", bool,
              animator_is_in_transition, (intptr_t self, int32_t layer)) {
    auto* a = object_cast<Animator>(self);
    return a && a->is_in_transition(layer);
}

RADICAL_ICALL("UnityEngine.Animator::HasState_Injected(System.IntPtr,System.Int32,System.Int32)", bool,
              animator_has_state, (intptr_t self, int32_t layer, int32_t state_id)) {
    auto* a = object_cast<Animator>(self);
    return a && a->has_state(layer, state_id);
}

RADICAL_ICALL("UnityEngine.Animator::Play_Injected(System.IntPtr,System.Int32,System.Int32,System.Single)", void,
              animator_play, (intptr_t self, int32_t state_hash, int32_t layer, float normalized_time)) {
    if (auto* a = object_cast<Animator>(self)) a->play(state_hash, layer, normalized_time);
}

RADICAL_ICALL("UnityEngine.Animator::CrossFadeInFixedTime_Injected(System.IntPtr,System.Int32,System.Single,System.Int32,System.Single,System.Single)",
              void, animator_crossfade_fixed,
              (intptr_t self, int32_t state_hash, float fixed_transition_duration, int32_t layer,
               float fixed_time_offset, float normalized_transition_time)) {
    if (auto* a = object_cast<Animator>(self))
        a->cross_fade_in_fixed_time(state_hash, fixed_transition_duration, layer, fixed_time_offset,
                                    normalized_transition_time);
}

RADICAL_ICALL("UnityEngine.Animator::WriteDefaultValues_Injected(System.IntPtr)", void, animator_write_defaults,
              (intptr_t)) {}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorStateInfo_Injected(System.IntPtr,System.Int32,UnityEngine.StateInfoIndex,UnityEngine.AnimatorStateInfo&)",
              void, animator_get_state_info,
              (intptr_t self, int32_t layer, int32_t state_index, ManagedAnimatorStateInfo* out)) {
    std::memset(out, 0, sizeof *out);
    auto* a = object_cast<Animator>(self);
    if (!a || (state_index != 0 && state_index != 1)) return;
    float norm_time = 0.0f;
    const auto* st = state_index == 0 ? a->current_state(layer, &norm_time) : a->next_state(layer, &norm_time);
    if (!st) return;
    AnimationClip* clip = a->controller ? a->controller->resolve_clip(st->clip_index) : nullptr;
    out->name = int32_t(st->name_hash);
    out->path = int32_t(st->path_hash);
    out->full_path = int32_t(st->full_path_hash);
    out->normalized_time = norm_time;
    out->length = clip ? clip->length : 0.0f;
    out->speed = st->speed;
    out->speed_multiplier = 1.0f;
    out->tag = int32_t(st->tag_hash);
    out->loop = st->loop ? 1 : 0;
}

namespace {

// The clip of the layer's current (or next) state and its blend weight: during a cross-fade the
// current clip weighs 1 - progress and the next one progress, as Unity reports them.
AnimationClip* layer_clip(intptr_t self, int32_t layer, bool current, float* weight) {
    *weight = 0.0f;
    auto* a = object_cast<Animator>(self);
    if (!a) return nullptr;
    return current ? a->current_clip(layer, weight) : a->next_clip(layer, weight);
}

Il2CppArray* clip_info_array(intptr_t self, int32_t layer, bool current) {
    Il2CppClass* elem = managed::find_class("UnityEngine", "AnimatorClipInfo");
    if (!elem) return nullptr;
    float weight = 0.0f;
    AnimationClip* clip = layer_clip(self, layer, current, &weight);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, clip ? 1 : 0);
    if (clip && arr) {
        ManagedAnimatorClipInfo info{clip->instance_id, weight};
        std::memcpy(managed::array_data(arr), &info, sizeof info);
    }
    return arr;
}

}  // namespace

// The same names and shapes in 6000.0 and 6000.3 (Int32 layer, AnimatorClipInfo[] result).
RADICAL_ICALL("UnityEngine.Animator::GetCurrentAnimatorClipInfo_Injected(System.IntPtr,System.Int32)", Il2CppArray*,
              animator_get_current_clip_info_array, (intptr_t self, int32_t layer)) {
    return clip_info_array(self, layer, true);
}

RADICAL_ICALL("UnityEngine.Animator::GetNextAnimatorClipInfo_Injected(System.IntPtr,System.Int32)", Il2CppArray*,
              animator_get_next_clip_info_array, (intptr_t self, int32_t layer)) {
    return clip_info_array(self, layer, false);
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorClipInfoCount_Injected(System.IntPtr,System.Int32,System.Boolean)",
              int32_t, animator_get_clip_info_count, (intptr_t self, int32_t layer, bool current)) {
    float weight = 0.0f;
    return layer_clip(self, layer, current, &weight) ? 1 : 0;
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorClipInfoInternal_Injected(System.IntPtr,System.Int32,System.Boolean,System.Object)",
              void, animator_get_clip_info_internal,
              (intptr_t self, int32_t layer, bool is_current, Il2CppObject* clips_list)) {
    if (!clips_list) return;
    Il2CppClass* list_class = il2cpp::il2cpp_object_get_class(clips_list);
    FieldInfo* items_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_items");
    FieldInfo* size_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_size");
    FieldInfo* version_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_version");
    if (!items_f || !size_f) return;
    auto* lb = reinterpret_cast<uint8_t*>(clips_list);
    size_t items_off = il2cpp::il2cpp_field_get_offset(items_f);
    size_t size_off = il2cpp::il2cpp_field_get_offset(size_f);
    float weight = 0.0f;
    AnimationClip* clip = layer_clip(self, layer, is_current, &weight);
    int32_t new_size = clip ? 1 : 0;
    if (clip) {
        Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(lb + items_off);
        if (!arr || il2cpp::il2cpp_array_length(arr) < 1) {
            Il2CppClass* arr_class = il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_field_get_type(items_f));
            Il2CppClass* elem = arr_class ? il2cpp::il2cpp_class_get_element_class(arr_class) : nullptr;
            if (!elem) elem = managed::find_class("UnityEngine", "AnimatorClipInfo");
            if (!elem) return;
            arr = il2cpp::il2cpp_array_new(elem, 1);
            managed::store_ref(clips_list, lb + items_off, reinterpret_cast<Il2CppObject*>(arr));
        }
        ManagedAnimatorClipInfo info{clip->instance_id, weight};
        std::memcpy(managed::array_data(arr), &info, sizeof info);
    }
    std::memcpy(lb + size_off, &new_size, sizeof new_size);
    if (version_f) {
        size_t voff = il2cpp::il2cpp_field_get_offset(version_f);
        int32_t v = 0;
        std::memcpy(&v, lb + voff, sizeof v);
        v++;
        std::memcpy(lb + voff, &v, sizeof v);
    }
}

// AnimatorClipInfo.clip. Unity 6000.3 passes the clip's EntityId by reference; 6000.0 passes the instance id by
// value. (T2D's stripped 6000.0 UnityEngine.AnimationModule.dll has neither: it never reads AnimatorClipInfo.clip.)
RADICAL_ICALL("UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr_Injected(UnityEngine.EntityId&)", intptr_t,
              animator_clip_info_to_clip, (int32_t* entity_id)) {
    if (!entity_id || *entity_id == 0) return 0;
    return managed::return_object(find_object(*entity_id));
}

RADICAL_ICALL("UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr_Injected(System.Int32)", intptr_t,
              animator_clip_info_to_clip_6000_0, (int32_t instance_id)) {
    return instance_id ? managed::return_object(find_object(instance_id)) : 0;
}

RADICAL_ICALL("UnityEngine.AnimationClip::get_length_Injected(System.IntPtr)", float, animation_clip_get_length,
              (intptr_t self)) {
    auto* c = object_cast<AnimationClip>(self);
    return c ? c->length : 0.0f;
}

RADICAL_ICALL("UnityEngine.AnimationClip::get_frameRate_Injected(System.IntPtr)", float, animation_clip_get_frame_rate,
              (intptr_t self)) {
    auto* c = object_cast<AnimationClip>(self);
    return c ? c->sample_rate : 60.0f;
}

RADICAL_ICALL("UnityEngine.AnimationClip::set_frameRate_Injected(System.IntPtr,System.Single)", void,
              animation_clip_set_frame_rate, (intptr_t self, float fps)) {
    if (auto* c = object_cast<AnimationClip>(self)) c->sample_rate = fps;
}

RADICAL_ICALL("UnityEngine.AnimationClip::get_legacy_Injected(System.IntPtr)", bool, animation_clip_get_legacy,
              (intptr_t self)) {
    auto* c = object_cast<AnimationClip>(self);
    return c && c->legacy;
}

RADICAL_ICALL("UnityEngine.AnimationClip::set_legacy_Injected(System.IntPtr,System.Boolean)", void,
              animation_clip_set_legacy, (intptr_t self, bool v)) {
    if (auto* c = object_cast<AnimationClip>(self)) c->legacy = v;
}

RADICAL_ICALL("UnityEngine.AnimationClip::get_empty_Injected(System.IntPtr)", bool, animation_clip_get_empty,
              (intptr_t self)) {
    auto* c = object_cast<AnimationClip>(self);
    return !c || c->length <= 0.0f;
}

// --- RectOffset ----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RectOffset::InternalCreate()", intptr_t, rect_offset_create, ()) {
    return reinterpret_cast<intptr_t>(create_rect_offset());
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

// --- AnimationCurve ------------------------------------------------------------------------
//
// Unity marks these bindings thread-safe. Every icall holds the curve (acquire_animation_curve keeps
// it alive past a concurrent Internal_Destroy) and its mutex while it reads or writes the keys, and
// nothing outside the icall ever points into the key vector: `keys` hands managed code a copy it
// owns (BlittableArrayWrapper.UpdateFlags.DataIsNativeOwnedMemory), which the 6000.0 and 6000.3
// BlittableArrayWrapper.Unmarshal copy into the Keyframe[] and then give back through
// BindingsAllocator.FreeNativeOwnedMemory.

namespace {

constexpr int32_t kBlittableNativeOwnedMemory = 3;
constexpr int32_t kBlittableEmpty = 4;

// BindingsAllocator.NativeOwnedMemory: what `data` points at for DataIsNativeOwnedMemory.
struct NativeOwnedMemory {
    void* data;
};

void anim_curve_get_keys_impl(intptr_t self, BlittableArrayWrapper* ret) {
    if (!ret) return;
    ret->data = nullptr;
    ret->size = 0;
    ret->update_flags = kBlittableEmpty;
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::lock_guard<std::mutex> lock(c->mutex);
    if (c->keys.empty()) return;
    // One block, freed whole by FreeNativeOwnedMemory: the header, then the keys it points at.
    const size_t n = c->keys.size();
    auto* block = static_cast<uint8_t*>(managed::bindings_malloc(sizeof(NativeOwnedMemory) + n * sizeof(NativeKeyframe)));
    auto* keys = block + sizeof(NativeOwnedMemory);
    std::memcpy(keys, c->keys.data(), n * sizeof(NativeKeyframe));
    reinterpret_cast<NativeOwnedMemory*>(block)->data = keys;
    ret->data = block;
    ret->size = int32_t(n);
    ret->update_flags = kBlittableNativeOwnedMemory;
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
    std::lock_guard<std::mutex> lock(c->mutex);
    c->keys = std::move(keys);
}

}  // namespace

RADICAL_ICALL("UnityEngine.AnimationCurve::Internal_Create_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, anim_curve_create, (ManagedSpanWrapper* keys)) {
    const NativeKeyframe* data = (keys && keys->begin && keys->length > 0)
                                     ? static_cast<const NativeKeyframe*>(keys->begin)
                                     : nullptr;
    const size_t count = data ? size_t(keys->length) : 0;
    return reinterpret_cast<intptr_t>(create_animation_curve(data, count));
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
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    return c ? c->evaluate(time) : 0.0f;  // evaluate() takes the curve's mutex
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_length_Injected(System.IntPtr)", int32_t, anim_curve_get_length,
              (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 0;
    std::lock_guard<std::mutex> lock(c->mutex);
    return int32_t(c->keys.size());
}

RADICAL_ICALL("UnityEngine.AnimationCurve::GetKey_Injected(System.IntPtr,System.Int32,UnityEngine.Keyframe&)", void,
              anim_curve_get_key, (intptr_t self, int32_t index, NativeKeyframe* ret)) {
    if (!ret) return;
    *ret = NativeKeyframe{};
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::lock_guard<std::mutex> lock(c->mutex);
    if (index >= 0 && size_t(index) < c->keys.size()) *ret = c->keys[size_t(index)];
}

RADICAL_ICALL("UnityEngine.AnimationCurve::AddKey_Injected(System.IntPtr,System.Single,System.Single)", int32_t,
              anim_curve_add_key_tv, (intptr_t self, float time, float value)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return -1;
    NativeKeyframe k;
    k.time = time;
    k.value = value;
    return c->add_key(k);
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
    std::lock_guard<std::mutex> lock(c->mutex);
    if (index < 0 || size_t(index) >= c->keys.size()) return -1;
    c->keys.erase(c->keys.begin() + index);
    return c->add_key_locked(*key);
}

RADICAL_ICALL("UnityEngine.AnimationCurve::ClearKeys_Injected(System.IntPtr)", void, anim_curve_clear_keys,
              (intptr_t self)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<std::mutex> lock(c->mutex);
        c->keys.clear();
    }
}

RADICAL_ICALL("UnityEngine.AnimationCurve::RemoveKey_Injected(System.IntPtr,System.Int32)", void,
              anim_curve_remove_key, (intptr_t self, int32_t index)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return;
    std::lock_guard<std::mutex> lock(c->mutex);
    if (index >= 0 && size_t(index) < c->keys.size()) c->keys.erase(c->keys.begin() + index);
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
    std::lock_guard<std::mutex> lock(c->mutex);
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
    std::lock_guard<std::mutex> lock(c->mutex);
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
              anim_curve_smooth_tangents, (intptr_t, int32_t, float)) {}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_preWrapMode_Injected(System.IntPtr)", int32_t,
              anim_curve_get_pre_wrap, (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 8;
    std::lock_guard<std::mutex> lock(c->mutex);
    return c->pre_wrap_mode;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_preWrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)", void,
              anim_curve_set_pre_wrap, (intptr_t self, int32_t mode)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<std::mutex> lock(c->mutex);
        c->pre_wrap_mode = mode;
    }
}

RADICAL_ICALL("UnityEngine.AnimationCurve::get_postWrapMode_Injected(System.IntPtr)", int32_t,
              anim_curve_get_post_wrap, (intptr_t self)) {
    std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self);
    if (!c) return 8;
    std::lock_guard<std::mutex> lock(c->mutex);
    return c->post_wrap_mode;
}

RADICAL_ICALL("UnityEngine.AnimationCurve::set_postWrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)", void,
              anim_curve_set_post_wrap, (intptr_t self, int32_t mode)) {
    if (std::shared_ptr<NativeAnimationCurve> c = acquire_animation_curve(self)) {
        std::lock_guard<std::mutex> lock(c->mutex);
        c->post_wrap_mode = mode;
    }
}

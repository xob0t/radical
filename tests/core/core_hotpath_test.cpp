// Unit tests for hot-path core icalls and managed wrapper table:
// - Component::GetComponentsForListInternal_Injected & GameObject::GetComponentsInternal_Injected:
//   native components, base classes (Component, Behaviour, Renderer, Collider2D), MonoBehaviour subclasses,
//   interfaces (MonoBehaviour-only and native-implemented like CanvasGroup : ICanvasRaycastFilter),
//   ClassID prefilter skipping il2cpp_class_is_subclass_of on non-matching native components,
//   >16 components (overflowing ComponentBuffer::kInlineCap) and >32 components (overflowing return_components),
//   and List<T> shrinking / trailing-slot clearing / _version bumping.
// - Transform::FindRelativeTransformWithPath_Injected:
//   single segment, multi-segment a/b/c, leading/trailing/repeated slashes, empty path, missing path,
//   is_active_only filtering, long path (>128 UTF-16 chars exercising SpanUtf8 heap fallback), and non-ASCII UTF-16.
// - managed::return_object / bound_wrapper across >600 wrapped objects (spanning multiple kKeepChunk=256 chunks).
// - Direct Transform icalls: points, vectors, directions, matrices and rotations under a scaled, rotated parent.
// - Direct Renderer icalls: wrapper identity, material array ownership, instancing and visibility.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "core/frame_workers.h"
#include "core/object.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// ---- Minimal fake IL2CPP runtime ----

struct FakeClass;
struct FakeType {
    FakeClass* klass = nullptr;
};
struct FakeReflectionType {
    FakeType* type = nullptr;
};
struct FakeField {
    const char* name = nullptr;
    size_t offset = 0;
    FakeType type{};
};
struct FakeClass {
    const char* ns = "";
    const char* name = "";
    FakeClass* parent = nullptr;
    bool is_interface = false;
    bool hide_flags = false;
    int array_elem_size = int(sizeof(void*));
    std::vector<FakeClass*> interfaces;
    FakeClass* element_class = nullptr;
    std::vector<FakeField> fields;
    FakeType self_type{};
    FakeReflectionType reflection_type{};

    FakeClass(const char* ns_, const char* name_, FakeClass* parent_ = nullptr, bool is_iface_ = false)
        : ns(ns_), name(name_), parent(parent_), is_interface(is_iface_) {}
};

struct FakeObject {
    intptr_t cached_ptr = 0;
    FakeClass* klass = nullptr;
};

struct FakeArray {
    FakeClass* klass = nullptr;
    FakeClass* element = nullptr;
    uint32_t length = 0;
    std::vector<Il2CppObject*> items;
    std::vector<uint8_t> bytes;
};

struct FakeList {
    FakeClass* klass = nullptr;
    Il2CppArray* _items = nullptr;
    int32_t _size = 0;
    int32_t _version = 0;
};

FakeClass* as_fake(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
Il2CppClass* as_il2cpp(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }

std::vector<std::unique_ptr<FakeObject>> g_alloc_objs;
std::vector<std::unique_ptr<FakeArray>> g_alloc_arrays;
std::vector<void*> g_alloc_fixed;
std::unordered_map<const void*, FakeClass*> g_obj_classes;
std::unordered_map<uintptr_t, Il2CppObject*> g_handles;
uintptr_t g_next_handle = 1;
size_t g_subclass_calls = 0;
std::atomic<size_t> g_field_lookup_calls{0};
bool g_fail_array_new = false;
size_t g_array_new_calls = 0;

// Unity class hierarchy mock.
FakeClass g_sys_obj{"System", "Object"};
FakeClass g_u_obj{"UnityEngine", "Object", &g_sys_obj};
FakeClass g_go{"UnityEngine", "GameObject", &g_u_obj};
FakeClass g_comp{"UnityEngine", "Component", &g_u_obj};
FakeClass g_transform{"UnityEngine", "Transform", &g_comp};
FakeClass g_rect_transform{"UnityEngine", "RectTransform", &g_transform};
FakeClass g_behaviour{"UnityEngine", "Behaviour", &g_comp};
FakeClass g_mono_behaviour{"UnityEngine", "MonoBehaviour", &g_behaviour};
FakeClass g_camera{"UnityEngine", "Camera", &g_behaviour};
FakeClass g_renderer{"UnityEngine", "Renderer", &g_comp};
FakeClass g_material{"UnityEngine", "Material", &g_u_obj};
FakeClass g_sprite_renderer{"UnityEngine", "SpriteRenderer", &g_renderer};
FakeClass g_collider2d{"UnityEngine", "Collider2D", &g_behaviour};
FakeClass g_box_collider2d{"UnityEngine", "BoxCollider2D", &g_collider2d};
FakeClass g_circle_collider2d{"UnityEngine", "CircleCollider2D", &g_collider2d};
FakeClass g_rigidbody2d{"UnityEngine", "Rigidbody2D", &g_comp};
FakeClass g_canvas_group{"UnityEngine", "CanvasGroup", &g_behaviour};
FakeClass g_unmodelled_renderer{"UnityEngine", "BillboardRenderer", &g_renderer};
FakeClass g_skinned{"UnityEngine", "SkinnedMeshRenderer", &g_renderer};
FakeClass g_mesh{"UnityEngine", "Mesh", &g_u_obj};

// Interfaces & MonoBehaviour subclasses.
FakeClass g_iface_layout{"UnityEngine.UI", "ILayoutElement", nullptr, true};
FakeClass g_iface_raycast{"UnityEngine", "ICanvasRaycastFilter", nullptr, true};
FakeClass g_script_base{"Game", "BaseWidget", &g_mono_behaviour};
FakeClass g_script_derived{"Game", "FancyWidget", &g_script_base};
FakeClass g_script_other{"Game", "OtherScript", &g_mono_behaviour};

// List<object> and object[] mock classes.
FakeClass g_obj_array{"System", "Object[]", &g_sys_obj};
FakeClass g_list_class{"System.Collections.Generic", "List`1", &g_sys_obj};

std::vector<FakeClass*> g_all_classes = {
    &g_sys_obj,          &g_u_obj,           &g_go,              &g_comp,         &g_transform,
    &g_rect_transform,   &g_behaviour,       &g_mono_behaviour,  &g_camera,       &g_renderer,
    &g_sprite_renderer,  &g_collider2d,      &g_box_collider2d,  &g_circle_collider2d,
    &g_rigidbody2d,      &g_canvas_group,    &g_unmodelled_renderer, &g_skinned, &g_mesh,
    &g_iface_layout,     &g_iface_raycast,   &g_script_base,     &g_script_derived,
    &g_script_other,     &g_obj_array,       &g_list_class,      &g_material,
};

const Il2CppAssembly* g_assemblies[1] = {reinterpret_cast<const Il2CppAssembly*>(uintptr_t(1))};

bool fake_is_subclass(Il2CppClass* k, Il2CppClass* base, bool check_interfaces) {
    g_subclass_calls++;
    FakeClass* cur = as_fake(k);
    FakeClass* target = as_fake(base);
    if (!cur || !target) return false;
    for (FakeClass* c = cur; c; c = c->parent) {
        if (c == target) return true;
        if (check_interfaces && target->is_interface) {
            for (FakeClass* iface : c->interfaces) {
                if (iface == target) return true;
            }
        }
    }
    return false;
}

void install_fake_il2cpp() {
    g_canvas_group.interfaces = {&g_iface_raycast};
    g_script_base.interfaces = {&g_iface_layout};
    g_script_derived.interfaces = {&g_iface_raycast};
    g_obj_array.element_class = &g_u_obj;

    for (FakeClass* k : g_all_classes) {
        k->self_type.klass = k;
        k->reflection_type.type = &k->self_type;
    }
    g_u_obj.fields = {{"m_CachedPtr", offsetof(FakeObject, cached_ptr), {&g_sys_obj}}};
    g_list_class.fields = {
        {"_items", offsetof(FakeList, _items), {&g_obj_array}},
        {"_size", offsetof(FakeList, _size), {&g_sys_obj}},
        {"_version", offsetof(FakeList, _version), {&g_sys_obj}},
    };

    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return reinterpret_cast<Il2CppDomain*>(uintptr_t(1)); };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* count) -> const Il2CppAssembly** {
        *count = 1;
        return g_assemblies;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(uintptr_t(1));
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) -> const char* { return "UnityEngine.CoreModule.dll"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        for (FakeClass* k : g_all_classes) {
            if (std::strcmp(k->ns, ns ? ns : "") == 0 && std::strcmp(k->name, name ? name : "") == 0)
                return as_il2cpp(k);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->name : ""; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->ns : ""; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_il2cpp(as_fake(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_get_flags = [](const Il2CppClass* k) -> int {
        const auto* fk = reinterpret_cast<const FakeClass*>(k);
        return (fk && fk->is_interface && !fk->hide_flags) ? 0x20 : 0;
    };
    il2cpp::il2cpp_class_is_subclass_of = fake_is_subclass;
    il2cpp::il2cpp_class_from_system_type = [](Il2CppReflectionType* rt) -> Il2CppClass* {
        if (!rt) return nullptr;
        auto* frt = reinterpret_cast<FakeReflectionType*>(rt);
        return frt->type ? as_il2cpp(frt->type->klass) : nullptr;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        if (!t) return nullptr;
        return as_il2cpp(reinterpret_cast<const FakeType*>(t)->klass);
    };
    il2cpp::il2cpp_class_get_element_class = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_il2cpp(as_fake(k)->element_class) : nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass*, void**) -> FieldInfo* { return nullptr; };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        g_field_lookup_calls.fetch_add(1, std::memory_order_relaxed);
        if (!k || !name) return nullptr;
        for (FakeField& f : as_fake(k)->fields) {
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int {
        return k ? reinterpret_cast<const FakeClass*>(k)->array_elem_size : 0;
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t {
        return reinterpret_cast<FakeField*>(f)->offset;
    };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
        return reinterpret_cast<const Il2CppType*>(&reinterpret_cast<FakeField*>(f)->type);
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        auto it = g_obj_classes.find(o);
        return it != g_obj_classes.end() ? as_il2cpp(it->second) : nullptr;
    };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) -> Il2CppObject* {
        auto obj = std::make_unique<FakeObject>();
        obj->klass = const_cast<FakeClass*>(reinterpret_cast<const FakeClass*>(k));
        auto* raw = reinterpret_cast<Il2CppObject*>(obj.get());
        g_obj_classes[raw] = obj->klass;
        g_alloc_objs.push_back(std::move(obj));
        return raw;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem, uintptr_t len) -> Il2CppArray* {
        g_array_new_calls++;
        if (g_fail_array_new) return nullptr;
        auto arr = std::make_unique<FakeArray>();
        arr->klass = &g_obj_array;
        arr->element = as_fake(elem);
        arr->length = uint32_t(len);
        const int esz = arr->element ? arr->element->array_elem_size : int(sizeof(void*));
        if (esz == int(sizeof(void*))) {
            arr->items.assign(len, nullptr);
        } else {
            arr->bytes.assign(len * size_t(std::max(esz, 1)), 0);
        }
        auto* raw = reinterpret_cast<Il2CppArray*>(arr.get());
        g_obj_classes[reinterpret_cast<Il2CppObject*>(raw)] = &g_obj_array;
        g_alloc_arrays.push_back(std::move(arr));
        return raw;
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* arr) -> uint32_t {
        return arr ? reinterpret_cast<FakeArray*>(arr)->length : 0;
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* arr) -> void* {
        auto* fa = reinterpret_cast<FakeArray*>(arr);
        if (!fa) return nullptr;
        if (!fa->bytes.empty()) return fa->bytes.data();
        return !fa->items.empty() ? fa->items.data() : nullptr;
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* {
        void* p = std::calloc(1, size);
        g_alloc_fixed.push_back(p);
        return p;
    };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> void* {
        uintptr_t h = g_next_handle++;
        g_handles[h] = obj;
        return reinterpret_cast<void*>(h);
    };
    il2cpp::il2cpp_gchandle_get_target = [](void* h) -> Il2CppObject* {
        auto it = g_handles.find(reinterpret_cast<uintptr_t>(h));
        return it != g_handles.end() ? it->second : nullptr;
    };
    il2cpp::il2cpp_gchandle_free = [](void* h) { g_handles.erase(reinterpret_cast<uintptr_t>(h)); };

    expect(managed::init(), "managed::init succeeds with fake runtime");
}

Il2CppReflectionType* rtype(FakeClass& k) { return reinterpret_cast<Il2CppReflectionType*>(&k.reflection_type); }

std::vector<Component*> list_contents(const FakeList& list) {
    std::vector<Component*> out;
    auto* arr = reinterpret_cast<FakeArray*>(list._items);
    for (int32_t i = 0; i < list._size; i++) {
        Il2CppObject* w = arr->items[size_t(i)];
        out.push_back(static_cast<Component*>(reinterpret_cast<Object*>(managed::cached_ptr(w))));
    }
    return out;
}

Object* unwrap_handle(intptr_t h) {
    if (!h) return nullptr;
    Il2CppObject* w = il2cpp::il2cpp_gchandle_get_target(reinterpret_cast<void*>(h));
    return w ? reinterpret_cast<Object*>(managed::cached_ptr(w)) : nullptr;
}

template <class F>
F registered_call(const char* name) {
    auto* fn = icalls::registered_for_test(name);
    if (!fn) expect(false, name);
    return reinterpret_cast<F>(fn);
}

void test_direct_skinned_renderer() {
    using Get = Il2CppObject* (*)(Il2CppObject*);
    using Set = void (*)(Il2CppObject*, Il2CppObject*);
    auto mesh = registered_call<Get>("UnityEngine.SkinnedMeshRenderer::get_sharedMesh()");
    auto set_mesh = registered_call<Set>("UnityEngine.SkinnedMeshRenderer::set_sharedMesh(UnityEngine.Mesh)");
    auto root = registered_call<Get>("UnityEngine.SkinnedMeshRenderer::get_rootBone()");
    auto set_root = registered_call<Set>("UnityEngine.SkinnedMeshRenderer::set_rootBone(UnityEngine.Transform)");
    auto bones = registered_call<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.SkinnedMeshRenderer::get_bones()");
    auto set_bones = registered_call<void (*)(Il2CppObject*, Il2CppArray*)>(
        "UnityEngine.SkinnedMeshRenderer::set_bones(UnityEngine.Transform[])");
    auto offscreen = registered_call<bool (*)(Il2CppObject*)>(
        "UnityEngine.SkinnedMeshRenderer::get_updateWhenOffscreen()");
    auto set_offscreen = registered_call<void (*)(Il2CppObject*, bool)>(
        "UnityEngine.SkinnedMeshRenderer::set_updateWhenOffscreen(System.Boolean)");
    auto local = registered_call<void (*)(Il2CppObject*, bindings::Bounds*)>(
        "UnityEngine.SkinnedMeshRenderer::GetLocalAABB_Injected(UnityEngine.Bounds&)");
    auto set_local = registered_call<void (*)(Il2CppObject*, const bindings::Bounds*)>(
        "UnityEngine.SkinnedMeshRenderer::SetLocalAABB_Injected(UnityEngine.Bounds&)");
    auto materials = registered_call<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Renderer::GetSharedMaterialArray()");
    if (g_failures) return;

    render::SkinnedMeshRenderer skin;
    skin.managed_class = as_il2cpp(&g_skinned);
    auto* self = managed::wrapper_of(&skin);
    expect(!offscreen(self), "new skinned renderer defaults to fixed bounds");
    bindings::Bounds authored{{2, 3, 4}, {5, 6, 7}}, got{};
    set_local(self, &authored);
    set_offscreen(self, true);
    expect(offscreen(self) && skin.update_when_offscreen, "direct setter enables offscreen updates");
    set_offscreen(self, false);
    expect(!offscreen(self), "direct setter disables offscreen updates");
    local(self, &got);
    expect(got.center.y == 3 && got.extents.z == 7, "direct local bounds survive the toggle");
    render::Material mat;
    mat.managed_class = as_il2cpp(&g_material);
    skin.push_shared_material(&mat);
    auto array = [](Il2CppArray* a) { return reinterpret_cast<FakeArray*>(a); };
    expect(array(materials(self))->items == std::vector<Il2CppObject*>{managed::wrapper_of(&mat)},
           "Renderer.sharedMaterials includes the skinned renderer's first slot");
    expect(array(bones(self))->items.empty(), "new skinned renderer has an empty bone array");
    {
        render::Mesh source;
        source.managed_class = as_il2cpp(&g_mesh);
        Transform joint;
        joint.managed_class = as_il2cpp(&g_transform);
        auto* t = managed::wrapper_of(&joint);
        set_mesh(self, managed::wrapper_of(&source));
        set_root(self, t);
        expect(mesh(self) == managed::wrapper_of(&source) && root(self) == t, "direct mesh and root wrapper identity");
        auto* input = il2cpp::il2cpp_array_new(managed::classes.transform, 3);
        array(input)->items = {t, nullptr, t};
        set_bones(self, input);
        array(input)->items[0] = nullptr;
        auto* snapshot = array(bones(self));
        expect(snapshot->element == &g_transform && snapshot->items == std::vector<Il2CppObject*>{t, nullptr, t},
               "bones copies ordered Transform references, including null and duplicate entries");
        snapshot->items[2] = nullptr;
        expect(array(bones(self))->items[2] == t, "each bones read produces an independent snapshot");
    }
    expect(!mesh(self) && !root(self) && array(bones(self))->items == std::vector<Il2CppObject*>(3),
           "destroyed mesh and bone references become null without changing slot indices");
}

void test_direct_transform(Transform* t) {
    namespace um = unity_math;
    auto near = [](Vector3 a, Vector3 b) { return um::length(um::sub(a, b)) < 1e-4f; };
    auto* self = managed::wrapper_of(t);
    const float quarter_turn = um::kPi / 2;
    const Quaternion roll = um::axis_angle({0, 0, 1}, quarter_turn);
    t->parent->local_rotation = roll;
    t->parent->local_scale = {2, 3, 4};
    t->parent->set_position({10, 20, 30});
    t->set_local_position({1, 0, 0});
    const Vector3 input{1, 2, 3};
    auto conversion = [&](const char* name, Vector3 from, Vector3 expected) {
        using Convert = void (*)(Il2CppObject*, const Vector3*, Vector3*);
        const std::string key = std::string("UnityEngine.Transform::") + name +
                                "_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)";
        if (auto fn = registered_call<Convert>(key.c_str())) {
            Vector3 result{};
            fn(self, &from, &result);
            expect(near(result, expected), name);
        }
    };
    conversion("TransformPoint", input, {4, 24, 42});
    conversion("InverseTransformPoint", {4, 24, 42}, input);
    conversion("TransformVector", input, {-6, 2, 12});
    conversion("InverseTransformVector", {-6, 2, 12}, input);
    conversion("TransformDirection", input, {-2, 1, 3});
    conversion("InverseTransformDirection", {-2, 1, 3}, input);

    using GetMatrix = void (*)(Il2CppObject*, render::Matrix4*);
    auto local_to_world = registered_call<GetMatrix>(
        "UnityEngine.Transform::get_localToWorldMatrix_Injected(UnityEngine.Matrix4x4&)");
    auto world_to_local = registered_call<GetMatrix>(
        "UnityEngine.Transform::get_worldToLocalMatrix_Injected(UnityEngine.Matrix4x4&)");
    if (local_to_world && world_to_local) {
        render::Matrix4 forward{}, inverse{};
        local_to_world(self, &forward);
        world_to_local(self, &inverse);
        expect(near(forward.point(input), {4, 24, 42}), "direct localToWorldMatrix includes the scaled, rotated parent");
        expect(near(inverse.point({4, 24, 42}), input), "direct worldToLocalMatrix inverts the full hierarchy");
    }

    using Rotate = void (*)(Il2CppObject*, const Vector3*, float);
    auto turn = registered_call<Rotate>(
        "UnityEngine.Transform::RotateAroundInternal_Injected(UnityEngine.Vector3&,System.Single)");
    auto world = registered_call<Rotate>(
        "UnityEngine.Transform::RotateAround_Injected(UnityEngine.Vector3&,System.Single)");
    auto local = registered_call<Rotate>(
        "UnityEngine.Transform::RotateAroundLocal_Injected(UnityEngine.Vector3&,System.Single)");
    auto set = registered_call<void (*)(Il2CppObject*, const Vector3*, const Quaternion*)>(
        "UnityEngine.Transform::SetPositionAndRotation_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&)");
    auto look = registered_call<void (*)(Il2CppObject*, const Vector3*, const Vector3*)>(
        "UnityEngine.Transform::Internal_LookAt_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)");
    if (!turn || !world || !local || !set || !look) return;

    const Vector3 axis{0, 2, 0}, forward{0, 0, 1};
    // Rotate the child relative to the parent too, so parent, world and self axes all differ.
    const Quaternion half_turn{0, 0, 1, 0};
    for (auto rotate_axis : {turn, world, local}) {
        set(self, &input, &half_turn);
        rotate_axis(self, &axis, quarter_turn);
        const Vector3 expected = rotate_axis == local ? Vector3{0, 1, 0} : Vector3{1, 0, 0};
        expect(near(t->transform_direction(forward), expected) && near(t->position(), input),
               "axis rotation uses radians in the requested space and keeps the position");
    }
    const Vector3 target{1, 2, -1};
    look(self, &target, &axis);
    expect(near(t->transform_direction(forward), {0, 0, -1}) && near(t->transform_direction(axis), axis),
           "direct LookAt uses the world target and up");
}

void test_direct_renderer(render::SpriteRenderer* sr) {
    using Get = Il2CppObject* (*)(Il2CppObject*);
    using GetArray = Il2CppArray* (*)(Il2CppObject*);
    using ArrayCall = void (*)(Il2CppObject*, Il2CppArray*);
    using Flag = bool (*)(Il2CppObject*);
    auto shared = registered_call<Get>("UnityEngine.Renderer::GetSharedMaterial()");
    auto material = registered_call<Get>("UnityEngine.Renderer::GetMaterial()");
    auto set = registered_call<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Renderer::SetMaterial(UnityEngine.Material)");
    auto injected = registered_call<intptr_t (*)(intptr_t)>("UnityEngine.Renderer::GetMaterial_Injected(System.IntPtr)");
    auto count = registered_call<int32_t (*)(Il2CppObject*)>("UnityEngine.Renderer::GetMaterialCount()");
    auto shared_array = registered_call<GetArray>("UnityEngine.Renderer::GetSharedMaterialArray()");
    auto materials = registered_call<GetArray>("UnityEngine.Renderer::GetMaterialArray()");
    auto assign = registered_call<ArrayCall>("UnityEngine.Renderer::SetMaterialArray(UnityEngine.Material[])");
    auto copy = registered_call<ArrayCall>("UnityEngine.Renderer::CopyMaterialArray(UnityEngine.Material[])");
    auto copy_shared = registered_call<ArrayCall>("UnityEngine.Renderer::CopySharedMaterialArray(UnityEngine.Material[])");
    auto enabled = registered_call<Flag>("UnityEngine.Renderer::get_enabled()");
    auto enable = registered_call<void (*)(Il2CppObject*, bool)>("UnityEngine.Renderer::set_enabled(System.Boolean)");
    auto visible = registered_call<Flag>("UnityEngine.Renderer::get_isVisible()");
    auto cast = registered_call<int32_t (*)(Il2CppObject*)>("UnityEngine.Renderer::get_shadowCastingMode()");
    auto set_cast = registered_call<void (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.Renderer::set_shadowCastingMode(UnityEngine.Rendering.ShadowCastingMode)");
    auto receive = registered_call<Flag>("UnityEngine.Renderer::get_receiveShadows()");
    auto set_receive = registered_call<void (*)(Il2CppObject*, bool)>("UnityEngine.Renderer::set_receiveShadows(System.Boolean)");
    if (g_failures) return;

    auto* self = managed::wrapper_of(sr);
    auto* source = new render::Material();
    source->managed_class = as_il2cpp(&g_material);
    auto* wrapper = managed::wrapper_of(source);
    auto array = [](Il2CppArray* a) { return reinterpret_cast<FakeArray*>(a); };
    auto* input = il2cpp::il2cpp_array_new(source->managed_class, 3);
    array(input)->items = {wrapper, nullptr, wrapper};
    assign(self, input);
    array(input)->items[0] = nullptr;
    expect(count(self) == 3 && shared(self) == wrapper && sr->active_material(0) == source,
           "Renderer copies assigned slots and shared access returns the wrapper without cloning");
    auto* snapshot = array(shared_array(self));
    expect(snapshot && snapshot->element == &g_material &&
               snapshot->items == std::vector<Il2CppObject*>{wrapper, nullptr, wrapper},
           "sharedMaterials returns a typed array of wrappers including null slots");
    if (g_failures) return;
    snapshot->items[0] = nullptr;
    expect(shared(self) == wrapper && array(shared_array(self)) != snapshot, "sharedMaterials returns a fresh array");

    auto* instance = material(self);
    auto* clones = array(materials(self));
    auto* default_slot1 = clones && clones->items.size() == 3 ? clones->items[1] : nullptr;
    auto* default_mat1 = default_slot1 ? object_cast<render::Material>(managed::cached_ptr(default_slot1)) : nullptr;
    expect(instance && instance != wrapper && instance == managed::wrapper_of(sr->active_material(0)) &&
               clones && clones->element == &g_material && clones->items.size() == 3 &&
               clones->items[0] == instance && default_mat1 && default_mat1->name == "Default-Material (Instance)" &&
               clones->items[2] && clones->items[2] != wrapper,
           "material and materials reuse the first clone, instantiate populated slots, and fill null slots with Default-Material (Instance)");
    if (g_failures) return;
    auto* clones2 = array(materials(self));
    expect(clones2 && clones2->items.size() == 3 && clones2->items[0] == instance &&
               clones2->items[1] == default_slot1 && clones2->items[2] == clones->items[2],
           "repeated GetMaterialArray reuses cached instances including null-slot Default-Material (Instance)");
    expect(unwrap_handle(injected(reinterpret_cast<intptr_t>(sr))) == sr->active_material(0),
           "injected getter returns a handle to the same native instance");
    auto* short_array = il2cpp::il2cpp_array_new(source->managed_class, 1);
    copy(self, short_array);
    expect(array(short_array)->items[0] == instance, "CopyMaterialArray respects destination capacity");
    copy_shared(self, short_array);
    expect(array(short_array)->items[0] == instance, "CopySharedMaterialArray observes the instanced slot after GetMaterial");
    set(self, nullptr);
    expect(!shared(self) && count(self) == 3, "clearing slot zero restores a null shared slot without shrinking count");
    auto* null_inst = material(self);
    auto* null_inst_mat = null_inst ? object_cast<render::Material>(managed::cached_ptr(null_inst)) : nullptr;
    expect(null_inst && null_inst != instance && null_inst_mat &&
               null_inst_mat->name == "Default-Material (Instance)" && shared(self) == null_inst,
           "GetMaterial on a cleared null slot instantiates a fresh Default-Material (Instance)");
    set(self, wrapper);
    expect(shared(self) == wrapper, "single assignment updates the shared slot");
    auto* replacement = material(self);
    expect(shared(self) == replacement && replacement && replacement != instance && replacement != wrapper,
           "single assignment resets the instance and GetMaterial clones anew");
    assign(self, nullptr);
    auto* empty = array(materials(self));
    expect(!count(self) && empty && empty->items.empty(), "cleared renderer returns an empty managed array");
    auto* zero_inst = material(self);
    auto* zero_inst_mat = zero_inst ? object_cast<render::Material>(managed::cached_ptr(zero_inst)) : nullptr;
    expect(zero_inst && zero_inst_mat && zero_inst_mat->name == "Default-Material (Instance)" && count(self) == 1 &&
               shared(self) == zero_inst,
           "GetMaterial on a 0-slot renderer instantiates Default-Material (Instance) into slot 0");

    set_cast(self, 3);
    set_receive(self, false);
    expect(cast(self) == 3 && sr->shadow_casting_mode == 3 && !receive(self) && !sr->receive_shadows,
           "direct renderer shadow properties update the native state");
    set_cast(self, 1);
    set_receive(self, true);
    expect(cast(self) == 1 && receive(self), "direct renderer restores shadow casting and receiving");
    expect(enabled(self) && !visible(self), "enabled renderer starts unseen");
    sr->seen_frame = 1;
    expect(visible(self), "isVisible reads the native culling stamp");
    enable(self, false);
    expect(!enabled(self) && !visible(self) && !sr->seen_frame, "disabling clears visibility immediately");
    enable(self, true);
    expect(enabled(self) && !visible(self), "re-enabling waits for a new cull");
}

}  // namespace

RADICAL_TEST_MAIN() {
    profile::set_main_thread();
    install_fake_il2cpp();

    // ---- 1. Component::GetComponentsForListInternal_Injected ----
    using GetCompsForListF = void (*)(intptr_t, Il2CppReflectionType*, Il2CppObject*);
    auto get_comps_for_list = reinterpret_cast<GetCompsForListF>(icalls::registered_for_test(
        "UnityEngine.Component::GetComponentsForListInternal_Injected(System.IntPtr,System.Type,System.Object)"));
    expect(get_comps_for_list != nullptr, "Component::GetComponentsForListInternal_Injected is registered");
    if (!get_comps_for_list) return 1;

    auto* go = new GameObject();
    go->managed_class = as_il2cpp(&g_go);
    auto* rt = new RectTransform();
    rt->managed_class = as_il2cpp(&g_rect_transform);
    go->add_component(rt);
    auto* cam = new Camera();
    cam->managed_class = as_il2cpp(&g_camera);
    go->add_component(cam);
    auto* sr = new render::SpriteRenderer();
    sr->managed_class = as_il2cpp(&g_sprite_renderer);
    go->add_component(sr);
    auto* box = new physics2d::Collider2D(ClassID::BoxCollider2D);
    box->managed_class = as_il2cpp(&g_box_collider2d);
    go->add_component(box);
    auto* circle = new physics2d::Collider2D(ClassID::CircleCollider2D);
    circle->managed_class = as_il2cpp(&g_circle_collider2d);
    go->add_component(circle);
    auto* rb = new physics2d::Rigidbody2D();
    rb->managed_class = as_il2cpp(&g_rigidbody2d);
    go->add_component(rb);
    auto* cg = new render::CanvasGroup();
    cg->managed_class = as_il2cpp(&g_canvas_group);
    go->add_component(cg);
    auto* ph = new Placeholder();
    ph->component = true;
    ph->managed_class = as_il2cpp(&g_unmodelled_renderer);
    go->add_component(ph);
    auto* mb_base = new MonoBehaviour();
    mb_base->managed_class = as_il2cpp(&g_script_base);
    go->add_component(mb_base);
    auto* mb_derived = new MonoBehaviour();
    mb_derived->managed_class = as_il2cpp(&g_script_derived);
    go->add_component(mb_derived);
    auto* mb_other = new MonoBehaviour();
    mb_other->managed_class = as_il2cpp(&g_script_other);
    go->add_component(mb_other);

    FakeList list{};
    list.klass = &g_list_class;
    g_obj_classes[reinterpret_cast<Il2CppObject*>(&list)] = &g_list_class;
    auto* list_obj = reinterpret_cast<Il2CppObject*>(&list);
    const intptr_t self = reinterpret_cast<intptr_t>(rt);

    auto run_query = [&](FakeClass& target) {
        get_comps_for_list(self, rtype(target), list_obj);
        return list_contents(list);
    };

    // Exact native component
    expect(run_query(g_sprite_renderer) == std::vector<Component*>{sr}, "GetComponentsForList: exact SpriteRenderer");
    expect(run_query(g_rect_transform) == std::vector<Component*>{rt}, "GetComponentsForList: exact RectTransform");
    // Transform matches RectTransform
    expect(run_query(g_transform) == std::vector<Component*>{rt}, "GetComponentsForList: Transform matches RectTransform");
    // Base classes: Renderer (native + Placeholder), Collider2D (Box + Circle), Behaviour
    expect(run_query(g_renderer) == std::vector<Component*>({sr, ph}),
           "GetComponentsForList: Renderer matches SpriteRenderer + Placeholder BillboardRenderer");
    expect(run_query(g_collider2d) == std::vector<Component*>({box, circle}),
           "GetComponentsForList: Collider2D matches BoxCollider2D + CircleCollider2D");
    expect(run_query(g_behaviour) == std::vector<Component*>({cam, box, circle, cg, mb_base, mb_derived, mb_other}),
           "GetComponentsForList: Behaviour matches all Behaviour-derived components");
    // MonoBehaviour subclasses
    expect(run_query(g_script_base) == std::vector<Component*>({mb_base, mb_derived}),
           "GetComponentsForList: MonoBehaviour base matches base + derived");
    expect(run_query(g_script_derived) == std::vector<Component*>({mb_derived}),
           "GetComponentsForList: MonoBehaviour derived matches only derived");

    // Verify ClassID prefilter skips il2cpp_class_is_subclass_of for all 8 non-MonoBehaviour components
    // on a warm MonoBehaviour subclass query (only the 3 MonoBehaviours are checked, and exact match skips is_subclass!).
    {
        g_subclass_calls = 0;
        const auto got = run_query(g_script_derived);
        expect(got == std::vector<Component*>({mb_derived}) && g_subclass_calls == 3,
               "ClassID prefilter skips il2cpp_class_is_subclass_of on all native components (only Placeholder + 2 non-exact MBs checked)");
    }

    // Regression: missing-script Placeholder carrying managed MonoBehaviour class must be returned by MB queries,
    // and descriptorless interfaces (flags == 0, e.g. dn2cpp synthesized BCL IDisposable) must match scripts.
    {
        auto* reg_go = new GameObject();
        reg_go->managed_class = as_il2cpp(&g_go);
        auto* reg_t = new Transform();
        reg_t->managed_class = as_il2cpp(&g_transform);
        reg_go->add_component(reg_t);
        auto* missing_ph = new Placeholder();
        missing_ph->component = true;
        missing_ph->managed_class = as_il2cpp(&g_mono_behaviour);
        reg_go->add_component(missing_ph);
        auto* reg_mb = new MonoBehaviour();
        reg_mb->managed_class = as_il2cpp(&g_script_derived);
        reg_go->add_component(reg_mb);

        FakeList reg_list{};
        reg_list.klass = &g_list_class;
        g_obj_classes[reinterpret_cast<Il2CppObject*>(&reg_list)] = &g_list_class;
        auto* reg_list_obj = reinterpret_cast<Il2CppObject*>(&reg_list);
        const intptr_t reg_self = reinterpret_cast<intptr_t>(reg_t);

        get_comps_for_list(reg_self, rtype(g_mono_behaviour), reg_list_obj);
        const auto mbs = list_contents(reg_list);
        expect(mbs == std::vector<Component*>({missing_ph, reg_mb}),
               "MonoBehaviour query includes missing-script Placeholder alongside real MonoBehaviour");

        FakeClass g_desc_less_iface{"System", "IDisposable", nullptr, true};
        g_desc_less_iface.hide_flags = true;  // flags == 0 (dn2cpp synthesized interface without descriptor)
        g_desc_less_iface.self_type.klass = &g_desc_less_iface;
        g_desc_less_iface.reflection_type.type = &g_desc_less_iface.self_type;
        g_script_derived.interfaces.push_back(&g_desc_less_iface);
        get_comps_for_list(reg_self, rtype(g_desc_less_iface), reg_list_obj);
        const auto disp = list_contents(reg_list);
        expect(disp == std::vector<Component*>{reg_mb},
               "descriptorless interface (flags == 0) still matches implementing MonoBehaviour");
        g_script_derived.interfaces.pop_back();

        // Also exercise GameObject::GetComponentsInternal_Injected directly (both array return and list return).
        using GetGoCompsF = Il2CppArray* (*)(intptr_t, Il2CppReflectionType*, bool, bool, bool, bool, Il2CppObject*);
        auto get_go_comps = reinterpret_cast<GetGoCompsF>(icalls::registered_for_test(
            "UnityEngine.GameObject::GetComponentsInternal_Injected(System.IntPtr,System.Type,System.Boolean,System.Boolean,System.Boolean,System.Boolean,System.Object)"));
        expect(get_go_comps != nullptr, "GameObject::GetComponentsInternal_Injected is registered");
        if (get_go_comps) {
            Il2CppArray* arr = get_go_comps(reinterpret_cast<intptr_t>(reg_go), rtype(g_mono_behaviour), false, false,
                                            true, false, nullptr);
            auto* fa = reinterpret_cast<FakeArray*>(arr);
            expect(fa && fa->length == 2 &&
                       reinterpret_cast<Object*>(managed::cached_ptr(fa->items[0])) == missing_ph &&
                       reinterpret_cast<Object*>(managed::cached_ptr(fa->items[1])) == reg_mb,
                   "GameObject::GetComponentsInternal_Injected returns matching components array");
            get_go_comps(reinterpret_cast<intptr_t>(reg_go), rtype(g_script_derived), false, false, true, false,
                         reg_list_obj);
            expect(list_contents(reg_list) == std::vector<Component*>{reg_mb},
                   "GameObject::GetComponentsInternal_Injected populates target List<T>");
        }
    }

    // Interfaces: MonoBehaviour-only interface (ILayoutElement) & native+MB interface (ICanvasRaycastFilter)
    expect(run_query(g_iface_layout) == std::vector<Component*>({mb_base, mb_derived}),
           "GetComponentsForList: ILayoutElement matches MonoBehaviour base + derived");
    expect(run_query(g_iface_raycast) == std::vector<Component*>({cg, mb_derived}),
           "GetComponentsForList: ICanvasRaycastFilter matches native CanvasGroup + MonoBehaviour derived");
    // Warm ILayoutElement query skips all 7 concrete native components (only Placeholder + 3 MBs checked = 4 calls).
    {
        g_subclass_calls = 0;
        const auto got = run_query(g_iface_layout);
        expect(got == std::vector<Component*>({mb_base, mb_derived}) && g_subclass_calls == 4,
               "ClassID prefilter for ILayoutElement skips all non-implementing native components");
    }

    // Overflowing stack buffers: >16 (ComponentBuffer::kInlineCap=16) and >32 (return_components kInlineCap=32).
    std::vector<Component*> many_mbs;
    many_mbs.push_back(mb_other);
    for (int i = 0; i < 39; i++) {
        auto* extra = new MonoBehaviour();
        extra->managed_class = as_il2cpp(&g_script_other);
        go->add_component(extra);
        many_mbs.push_back(extra);
    }
    const int32_t ver_before = list._version;
    const auto got_many = run_query(g_script_other);
    expect(got_many == many_mbs && list._size == 40 && list._version == ver_before + 1,
           "GetComponentsForList: 40 components overflow inline stack buffers cleanly");

    // Shrinking the list clears trailing slots and increments _version.
    const auto got_shrunk = run_query(g_camera);
    auto* arr_after = reinterpret_cast<FakeArray*>(list._items);
    bool tail_cleared = true;
    for (size_t i = 1; i < 40; i++) {
        if (arr_after->items[i] != nullptr) tail_cleared = false;
    }
    expect(got_shrunk == std::vector<Component*>{cam} && list._size == 1 && tail_cleared &&
               list._version == ver_before + 2,
           "GetComponentsForList: shrinking list clears stale slots and bumps _version");

    // Empty result on an already-empty list still bumps _version and keeps size 0.
    FakeClass g_unused_script{"Game", "NeverAttached", &g_mono_behaviour};
    g_unused_script.self_type.klass = &g_unused_script;
    g_unused_script.reflection_type.type = &g_unused_script.self_type;
    expect(run_query(g_unused_script).empty() && list._size == 0, "GetComponentsForList: shrinking to 0 works");
    const int32_t ver_empty = list._version;
    expect(run_query(g_unused_script).empty() && list._size == 0 && list._version == ver_empty + 1,
           "GetComponentsForList: repeated empty query bumps _version");

    // ---- 2. Transform::FindRelativeTransformWithPath_Injected ----
    using FindRelF = intptr_t (*)(intptr_t, managed::ManagedSpanWrapper*, bool);
    auto find_rel = reinterpret_cast<FindRelF>(icalls::registered_for_test(
        "UnityEngine.Transform::FindRelativeTransformWithPath_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean)"));
    expect(find_rel != nullptr, "Transform::FindRelativeTransformWithPath_Injected is registered");
    if (!find_rel) return 1;

    auto make_node = [&](const std::string& name, Transform* parent, bool active = true) -> Transform* {
        auto* g = new GameObject();
        g->name = name;
        g->managed_class = as_il2cpp(&g_go);
        auto* t = new Transform();
        t->managed_class = as_il2cpp(&g_transform);
        g->add_component(t);
        if (parent) t->set_parent(parent, false);
        if (!active) g->set_active_self(false);
        return t;
    };

    Transform* root = make_node("Root", nullptr);
    Transform* a = make_node("A", root);
    Transform* b = make_node("B", a);
    Transform* c = make_node("C", b);
    Transform* inactive_child = make_node("Hidden", root, false);
    const std::string long_seg1(70, 'x');
    const std::string long_seg2(70, 'y');  // total path 141 > SpanUtf8's 128-byte stack buffer
    Transform* long1 = make_node(long_seg1, root);
    Transform* long2 = make_node(long_seg2, long1);
    // Non-ASCII UTF-8 node name: "cafГ©_ж—Ґжњ¬иЄћ"
    const std::string utf8_name = "caf\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    Transform* utf8_node = make_node(utf8_name, root);

    auto call_find = [&](Transform* base, std::string_view utf8_path, bool active_only = false) -> Object* {
        std::u16string u16 = managed::utf8_to_utf16(utf8_path);
        managed::ManagedSpanWrapper span{u16.empty() ? nullptr : u16.data(), int32_t(u16.size())};
        return unwrap_handle(find_rel(reinterpret_cast<intptr_t>(base), &span, active_only));
    };

    Transform* dup1 = make_node("Dup", root, false);
    Transform* dup2 = make_node("Dup", root, true);
    Transform* only_in_dup2 = make_node("OnlyInSecond", dup2);

    expect(call_find(root, "A") == a, "Transform::Find: single segment");
    expect(call_find(root, "A/B/C") == c, "Transform::Find: multi-segment a/b/c");
    expect(call_find(root, "/A/B") == nullptr, "Transform::Find: leading slash searches scene roots (not relative)");
    expect(call_find(a, "/Root/A/B") == b, "Transform::Find: leading slash resolves from scene root");
    expect(call_find(root, "A/B/") == b, "Transform::Find: trailing slash");
    expect(call_find(root, "A//B") == nullptr, "Transform::Find: repeated middle slash returns null");
    expect(call_find(root, "") == root, "Transform::Find: empty path returns self");
    expect(call_find(root, "/") == nullptr && call_find(root, "///") == nullptr,
           "Transform::Find: slashes-only path returns null");
    expect(call_find(root, "Dup") == dup1, "Transform::Find: duplicate sibling returns first match");
    expect(call_find(root, "Dup/OnlyInSecond") == only_in_dup2,
           "Transform::Find: backtracks across duplicate siblings to find descendant");
    expect(call_find(root, "Missing") == nullptr, "Transform::Find: missing single segment");
    expect(call_find(root, "A/Missing/C") == nullptr, "Transform::Find: missing middle segment");
    expect(call_find(root, "Hidden", false) == inactive_child, "Transform::Find: finds inactive when is_active_only=false");
    expect(call_find(root, "Hidden", true) == nullptr, "Transform::Find: skips inactive when is_active_only=true");
    expect(call_find(root, long_seg1 + "/" + long_seg2) == long2,
           "Transform::Find: long path (>128 UTF-16 chars) falls back to heap cleanly");
    expect(call_find(root, utf8_name) == utf8_node, "Transform::Find: non-ASCII UTF-16 path matches UTF-8 name");

    // ---- 2b. Transform.hasChanged (including RectTransform swap) & SetParent scale preservation ----
    {
        auto get_hc = reinterpret_cast<bool (*)(intptr_t)>(
            icalls::registered_for_test("UnityEngine.Transform::get_hasChanged_Injected(System.IntPtr)"));
        auto set_hc = reinterpret_cast<void (*)(intptr_t, bool)>(
            icalls::registered_for_test("UnityEngine.Transform::set_hasChanged_Injected(System.IntPtr,System.Boolean)"));
        expect(get_hc && set_hc, "Transform.hasChanged icalls registered");
        if (get_hc && set_hc) {
            Transform* hp = make_node("HC_P", nullptr);
            Transform* hc = make_node("HC_C", hp);
            expect(get_hc(reinterpret_cast<intptr_t>(hp)), "hasChanged starts true");
            set_hc(reinterpret_cast<intptr_t>(hp), false);
            set_hc(reinterpret_cast<intptr_t>(hc), false);
            expect(!get_hc(reinterpret_cast<intptr_t>(hp)) && !get_hc(reinterpret_cast<intptr_t>(hc)),
                   "hasChanged clears to false");
            hp->set_local_position(hp->local_position);
            expect(!get_hc(reinterpret_cast<intptr_t>(hp)), "same-value write keeps hasChanged false");
            hp->set_local_position({3.0f, 0.0f, 0.0f});
            expect(get_hc(reinterpret_cast<intptr_t>(hp)) && get_hc(reinterpret_cast<intptr_t>(hc)),
                   "moving parent sets hasChanged on parent and descendants");
            // Even when only a leaf child is cleared, moving an already-dirty ancestor marks the leaf changed.
            set_hc(reinterpret_cast<intptr_t>(hc), false);
            hp->set_local_position({4.0f, 0.0f, 0.0f});
            expect(get_hc(reinterpret_cast<intptr_t>(hc)),
                   "moving already-dirty ancestor still marks clean descendant hasChanged");

            // Swapping a parent's Transform to RectTransform via AddComponent<RectTransform> preserves the
            // kSubtreeHasCleanChanged invariant for clean children and grandchildren.
            Transform* rt_root = make_node("RT_Root", nullptr);
            Transform* rt_parent = make_node("RT_Parent", rt_root);
            Transform* rt_child = make_node("RT_Child", rt_parent);
            Transform* rt_grand = make_node("RT_Grand", rt_child);
            set_hc(reinterpret_cast<intptr_t>(rt_child), false);
            set_hc(reinterpret_cast<intptr_t>(rt_grand), false);
            auto* swapped = fast_object_cast<RectTransform>(
                player::add_component(rt_parent->game_object, managed::classes.rect_transform));
            expect(swapped != nullptr, "AddComponent<RectTransform> upgrades Transform");
            if (swapped) {
                expect(get_hc(reinterpret_cast<intptr_t>(rt_child)) && get_hc(reinterpret_cast<intptr_t>(rt_grand)),
                       "AddComponent<RectTransform> marks clean descendants hasChanged via post-reparent notification");
                set_hc(reinterpret_cast<intptr_t>(rt_child), false);
                set_hc(reinterpret_cast<intptr_t>(rt_grand), false);
                swapped->set_local_position({5.0f, 0.0f, 0.0f});
                expect(get_hc(reinterpret_cast<intptr_t>(rt_child)) && get_hc(reinterpret_cast<intptr_t>(rt_grand)),
                       "moving upgraded RectTransform marks clean descendants hasChanged");
                set_hc(reinterpret_cast<intptr_t>(rt_grand), false);
                rt_root->set_local_position({1.0f, 0.0f, 0.0f});
                expect(get_hc(reinterpret_cast<intptr_t>(rt_grand)),
                       "moving ancestor above upgraded RectTransform marks clean grandchild hasChanged");
            }
        }

        // SetParent(..., worldPositionStays=true) preserves world lossyScale under rotated non-uniform & negative parent.
        Transform* sp_p = make_node("SP_P", nullptr);
        sp_p->local_position = {1.0f, 2.0f, 3.0f};
        sp_p->local_rotation = unity_math::from_euler_rad({15.0f * unity_math::kDeg2Rad, 30.0f * unity_math::kDeg2Rad,
                                                           45.0f * unity_math::kDeg2Rad});
        sp_p->local_scale = {2.0f, 3.0f, 4.0f};
        Transform* sp_c = make_node("SP_C", nullptr);
        sp_c->local_position = {1.0f, -0.5f, 2.0f};
        sp_c->local_rotation = unity_math::from_euler_rad({10.0f * unity_math::kDeg2Rad, 45.0f * unity_math::kDeg2Rad,
                                                           -20.0f * unity_math::kDeg2Rad});
        sp_c->local_scale = {1.0f, 2.0f, 3.0f};
        sp_c->set_parent(sp_p, true);
        const Vector3 ws = sp_c->lossy_scale();
        expect(std::fabs(ws.x - 1.0f) < 1e-4f && std::fabs(ws.y - 2.0f) < 1e-4f && std::fabs(ws.z - 3.0f) < 1e-4f,
               "SetParent(rotated non-uniform parent, true) preserves world lossyScale");
    }

    // ---- 2c. Matrix4x4 & Quaternion icalls ----
    {
        auto m_valid = reinterpret_cast<bool (*)(const render::Matrix4*)>(
            icalls::registered_for_test("UnityEngine.Matrix4x4::ValidTRS()"));
        auto m_det = reinterpret_cast<float (*)(const render::Matrix4*)>(
            icalls::registered_for_test("UnityEngine.Matrix4x4::GetDeterminant()"));
        auto m_id = reinterpret_cast<bool (*)(const render::Matrix4*)>(
            icalls::registered_for_test("UnityEngine.Matrix4x4::IsIdentity()"));
        auto m_frust = reinterpret_cast<void (*)(float, float, float, float, float, float, render::Matrix4*)>(
            icalls::registered_for_test("UnityEngine.Matrix4x4::Frustum_Injected(System.Single,System.Single,System.Single,System.Single,System.Single,System.Single,UnityEngine.Matrix4x4&)"));
        auto m_look = reinterpret_cast<void (*)(const Vector3*, const Vector3*, const Vector3*, render::Matrix4*)>(
            icalls::registered_for_test("UnityEngine.Matrix4x4::Internal_LookAt_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Matrix4x4&)"));
        auto q_ft = reinterpret_cast<void (*)(const Vector3*, const Vector3*, Quaternion*)>(
            icalls::registered_for_test("UnityEngine.Quaternion::Internal_FromToRotation_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.Quaternion&)"));
        expect(m_valid && m_det && m_id && m_frust && m_look && q_ft,
               "Matrix4x4 ValidTRS/Determinant/IsIdentity/Frustum/LookAt and Quaternion FromToRotation registered");
        if (m_valid && m_det && m_id && m_frust && m_look && q_ft) {
            render::Matrix4 id = render::Matrix4::identity();
            render::Matrix4 zero{};
            render::Matrix4 trs = render::Matrix4::trs({1, 2, 3}, {0, 0, 0, 1}, {2, -3, 4});
            expect(m_valid(&id) && m_valid(&trs) && !m_valid(&zero), "Matrix4x4::ValidTRS checks finite + affine bottom row");
            expect(std::fabs(m_det(&trs) - (-24.0f)) < 1e-4f, "Matrix4x4::GetDeterminant computes 4x4 determinant");
            expect(m_id(&id) && !m_id(&trs), "Matrix4x4::IsIdentity matches identity matrix");
            render::Matrix4 fr{};
            m_frust(-1.0f, 2.0f, -0.5f, 1.5f, 0.5f, 50.0f, &fr);
            expect(std::fabs(fr.at(0, 0) - 1.0f / 3.0f) < 1e-5f && fr.at(3, 2) == -1.0f && !m_valid(&fr),
                   "Matrix4x4::Frustum matches OpenGL/Unity projection");
            render::Matrix4 lk{};
            Vector3 from{1, 2, 3}, to{4, 5, 6}, up{0, 1, 0};
            m_look(&from, &to, &up, &lk);
            expect(m_valid(&lk) && lk.at(0, 3) == 1.0f && lk.at(1, 3) == 2.0f && lk.at(2, 3) == 3.0f,
                   "Matrix4x4::LookAt builds valid model matrix from eye toward target");
            Quaternion qa{};
            Vector3 px{1, 0, 0}, nx{-1, 0, 0};
            q_ft(&px, &nx, &qa);
            expect(qa.x == 0.0f && qa.y == 1.0f && qa.z == 0.0f && qa.w == 0.0f,
                   "Quaternion::FromToRotation(+X, -X) picks canonical +Y axis with exact w=0");
        }
    }

    // ---- 3. managed::return_object & kKeepChunk=256 multi-chunk wrapper table ----
    {
        constexpr size_t kWrapped = 600;  // spans 3 chunks of kKeepChunk=256
        std::vector<Placeholder*> wrapped;
        wrapped.reserve(kWrapped);
        bool all_ok = true;
        for (size_t i = 0; i < kWrapped; i++) {
            auto* p = new Placeholder();
            p->managed_class = as_il2cpp(&g_u_obj);
            wrapped.push_back(p);
            const intptr_t h1 = managed::return_object(p);
            const intptr_t h2 = managed::return_object(p);
            if (!h1 || h1 != h2 || unwrap_handle(h1) != p || !managed::bound_wrapper(p)) {
                all_ok = false;
                break;
            }
        }
        expect(all_ok, "managed::return_object / bound_wrapper work across 600 objects (>2 chunks of 256)");
        for (Placeholder* p : wrapped) delete p;
    }

    test_direct_transform(make_node("Child", make_node("Parent", nullptr)));
    test_direct_renderer(sr);
    test_direct_skinned_renderer();

    // ---- 4. managed_list.h: geometric growth, OOM null-safety, read_ref_list, lock-free main-thread cache ----
    {
        struct TestElem {
            int32_t a;
            float b;
            int32_t c;
        };
        static_assert(sizeof(TestElem) == 12);

        FakeClass val_elem{"Test", "Elem12", &g_sys_obj};
        val_elem.array_elem_size = sizeof(TestElem);
        FakeClass val_arr{"Test", "Elem12[]", &g_sys_obj};
        val_arr.element_class = &val_elem;
        FakeClass val_list_cls{"System.Collections.Generic", "List`1<Elem12>", &g_sys_obj};
        val_list_cls.fields = {
            {"_items", offsetof(FakeList, _items), {&val_arr}},
            {"_size", offsetof(FakeList, _size), {&g_sys_obj}},
            {"_version", offsetof(FakeList, _version), {&g_sys_obj}},
        };

        FakeClass ref_arr{"UnityEngine", "Collider2D[]", &g_sys_obj};
        ref_arr.element_class = &g_collider2d;
        FakeClass ref_list_cls{"System.Collections.Generic", "List`1<Collider2D>", &g_sys_obj};
        ref_list_cls.fields = {
            {"_items", offsetof(FakeList, _items), {&ref_arr}},
            {"_size", offsetof(FakeList, _size), {&g_sys_obj}},
            {"_version", offsetof(FakeList, _version), {&g_sys_obj}},
        };

        // 4a. Repeated lookups resolve once via reflection, then hit the lock-free cache (0 field lookups).
        bindings::detail::reset_list_layout_cache_for_test();
        g_field_lookup_calls.store(0, std::memory_order_relaxed);
        const bindings::ListLayout* l1 = bindings::list_layout(as_il2cpp(&ref_list_cls));
        const size_t lookups_first = g_field_lookup_calls.load(std::memory_order_relaxed);
        const bindings::ListLayout* l2 = bindings::list_layout(as_il2cpp(&ref_list_cls));
        const bindings::ListLayout* l3 = bindings::list_layout(as_il2cpp(&ref_list_cls));
        const size_t lookups_after = g_field_lookup_calls.load(std::memory_order_relaxed);
        expect(l1 != nullptr && l1 == l2 && l2 == l3 && l1->elem == as_il2cpp(&g_collider2d) && lookups_first > 0 &&
                   lookups_after == lookups_first,
               "managed_list: repeated main-thread list_layout lookups hit cache with zero reflection calls");

        // 4b. Off-main-thread lookup uses the mutex fallback safely and returns the exact same pointer.
        profile::set_main_thread();
        const bindings::ListLayout* worker_l = nullptr;
        const bindings::ListLayout* worker_val_l = nullptr;
        std::thread worker([&]() {
            worker_l = bindings::list_layout(as_il2cpp(&ref_list_cls));
            worker_val_l = bindings::list_layout(as_il2cpp(&val_list_cls));
        });
        worker.join();
        const bindings::ListLayout* main_val_l = bindings::list_layout(as_il2cpp(&val_list_cls));
        expect(worker_l == l1 && worker_val_l != nullptr && worker_val_l == main_val_l &&
                   main_val_l->elem_size == int(sizeof(TestElem)),
               "managed_list: off-main-thread mutex fallback shares stable ListLayout entries safely");

        // 4c. Geometric growth on fill_ref_list: growing 1..17 only reallocates at capacities 4, 8, 16, 32 (4 allocs, not 17).
        FakeList ref_list{};
        ref_list.klass = &ref_list_cls;
        g_obj_classes[reinterpret_cast<Il2CppObject*>(&ref_list)] = &ref_list_cls;
        auto* ref_list_obj = reinterpret_cast<Il2CppObject*>(&ref_list);
        Il2CppObject* dummy_items[20];
        for (int i = 0; i < 20; i++) dummy_items[i] = reinterpret_cast<Il2CppObject*>(uintptr_t(0x1000 + i * 8));
        g_array_new_calls = 0;
        for (size_t n = 1; n <= 17; n++) {
            const int32_t wrote = bindings::fill_ref_list(ref_list_obj, dummy_items, n);
            expect(wrote == int32_t(n) && ref_list._size == int32_t(n),
                   n == 17 ? "managed_list: fill_ref_list grows through 17 items" : "managed_list: fill_ref_list step");
        }
        auto* grown_arr = reinterpret_cast<FakeArray*>(ref_list._items);
        expect(g_array_new_calls == 4 && grown_arr != nullptr && grown_arr->length == 32,
               "managed_list: fill_ref_list grows geometrically (4->8->16->32 in 4 allocs, not 17)");

        // 4d. read_ref_list: reads slice without allocation, clamps _size > array.Length, preserves null slots.
        grown_arr->items[2] = nullptr;
        ref_list._size = 99;  // deliberately > array length 32
        size_t read_n = 0;
        Il2CppObject* const* read_ptr = bindings::read_ref_list(ref_list_obj, read_n);
        expect(read_ptr != nullptr && read_n == 32 && read_ptr[0] == dummy_items[0] && read_ptr[2] == nullptr,
               "managed_list: read_ref_list clamps _size to backing array length and exposes slots zero-alloc");
        ref_list._size = 17;

        // 4e. OOM null-safety on fill_ref_list and resize_list:
        //     - Empty list with _items == null: OOM must NOT set _size > 0!
        //     - Existing non-empty list needing growth: OOM must leave old _items and _size intact!
        FakeList oom_ref_list{};
        oom_ref_list.klass = &ref_list_cls;
        g_obj_classes[reinterpret_cast<Il2CppObject*>(&oom_ref_list)] = &ref_list_cls;
        auto* oom_ref_obj = reinterpret_cast<Il2CppObject*>(&oom_ref_list);

        FakeList oom_val_list{};
        oom_val_list.klass = &val_list_cls;
        g_obj_classes[reinterpret_cast<Il2CppObject*>(&oom_val_list)] = &val_list_cls;
        auto* oom_val_obj = reinterpret_cast<Il2CppObject*>(&oom_val_list);

        g_fail_array_new = true;
        const int32_t oom_ref_rc = bindings::fill_ref_list(oom_ref_obj, dummy_items, 5);
        TestElem* oom_val_ptr = bindings::resize_list<TestElem>(oom_val_obj, 5, "test.oom");
        expect(oom_ref_rc == 0 && oom_ref_list._items == nullptr && oom_ref_list._size == 0 &&
                   oom_val_ptr == nullptr && oom_val_list._items == nullptr && oom_val_list._size == 0,
               "managed_list: OOM on empty list never sets _size > 0 when _items is null");

        // Existing list with 17 items (cap 32) trying to grow to 40 under OOM keeps existing _items and _size == 17.
        Il2CppArray* prev_items = ref_list._items;
        const int32_t prev_ver = ref_list._version;
        const int32_t oom_grow_rc =
            bindings::fill_ref_list_with(ref_list_obj, 40, nullptr, [&](size_t) { return dummy_items[0]; });
        expect(oom_grow_rc == 0 && ref_list._items == prev_items && ref_list._size == 17 &&
                   ref_list._version == prev_ver,
               "managed_list: OOM on growth leaves existing _items, _size, and _version untouched");
        g_fail_array_new = false;

        // 4e2. Managed int32_t overflow guard, capacity cap at INT32_MAX, and _version uint32_t wrap (no signed UB).
        {
            const size_t over_i32 = size_t(std::numeric_limits<int32_t>::max()) + 1u;
            const size_t allocs_before = g_array_new_calls;
            const int32_t ver_before_ovf = ref_list._version;
            const int32_t ovf_ref = bindings::fill_ref_list(ref_list_obj, dummy_items, over_i32);
            TestElem* ovf_val = bindings::resize_list<TestElem>(oom_val_obj, over_i32, "test.overflow");
            expect(ovf_ref == 0 && ovf_val == nullptr && g_array_new_calls == allocs_before &&
                       ref_list._size == 17 && ref_list._version == ver_before_ovf && oom_val_list._items == nullptr &&
                       oom_val_list._size == 0,
                   "managed_list: counts > INT32_MAX rejected before allocation with list untouched");

            const size_t half_plus_one = (bindings::detail::kMaxListCount / 2) + 1;
            const size_t capped_cap = bindings::detail::next_list_capacity(half_plus_one, half_plus_one + 1);
            expect(capped_cap == bindings::detail::kMaxListCount,
                   "managed_list: geometric growth capacity is capped at INT32_MAX");

            ref_list._version = std::numeric_limits<int32_t>::max();
            const int32_t wrap_rc = bindings::fill_ref_list(ref_list_obj, dummy_items, 2);
            expect(wrap_rc == 2 && ref_list._size == 2 && ref_list._version == std::numeric_limits<int32_t>::min(),
                   "managed_list: _version increments via uint32_t wrap from INT32_MAX to INT32_MIN without signed UB");
        }

        // 4f. Rigidbody2D::GetAttachedCollidersArray / List creation order, nested RB boundary, and trigger filtering.
        using AttachedArrF = int32_t (*)(intptr_t, Il2CppArray*, bool);
        using AttachedListF = int32_t (*)(intptr_t, Il2CppObject*, bool);
        auto rb_arr_fn = reinterpret_cast<AttachedArrF>(icalls::registered_for_test(
            "UnityEngine.Rigidbody2D::GetAttachedCollidersArray_Internal_Injected(System.IntPtr,UnityEngine.Collider2D[],System.Boolean)"));
        auto rb_list_fn = reinterpret_cast<AttachedListF>(icalls::registered_for_test(
            "UnityEngine.Rigidbody2D::GetAttachedCollidersList_Internal_Injected(System.IntPtr,System.Collections.Generic.List_UnityEngine_Collider2D,System.Boolean)"));
        expect(rb_arr_fn && rb_list_fn, "Rigidbody2D attached array/list icalls registered");
        if (rb_arr_fn && rb_list_fn) {
            Transform* p_root = make_node("PhysRoot", nullptr);
            auto* rb_p = new physics2d::Rigidbody2D();
            rb_p->managed_class = as_il2cpp(&g_rigidbody2d);
            rb_p->body_type = 1;
            p_root->game_object->add_component(rb_p);

            Transform* p_child = make_node("PhysChild", p_root);
            // Create child collider BEFORE root collider to verify creation-order sorting!
            auto* c_first = new physics2d::Collider2D(ClassID::BoxCollider2D);
            c_first->managed_class = as_il2cpp(&g_box_collider2d);
            p_child->game_object->add_component(c_first);

            auto* c_second = new physics2d::Collider2D(ClassID::CircleCollider2D);
            c_second->managed_class = as_il2cpp(&g_circle_collider2d);
            c_second->is_trigger = true;
            p_root->game_object->add_component(c_second);

            Transform* p_nested = make_node("PhysNestedRB", p_root);
            auto* rb_nested = new physics2d::Rigidbody2D();
            rb_nested->managed_class = as_il2cpp(&g_rigidbody2d);
            rb_nested->body_type = 1;
            p_nested->game_object->add_component(rb_nested);
            auto* c_nested = new physics2d::Collider2D(ClassID::BoxCollider2D);
            c_nested->managed_class = as_il2cpp(&g_box_collider2d);
            p_nested->game_object->add_component(c_nested);
            physics2d::mark_dirty();

            FakeList col_list{};
            col_list.klass = &ref_list_cls;
            g_obj_classes[reinterpret_cast<Il2CppObject*>(&col_list)] = &ref_list_cls;
            auto* col_list_obj = reinterpret_cast<Il2CppObject*>(&col_list);

            const int32_t n_all = rb_list_fn(reinterpret_cast<intptr_t>(rb_p), col_list_obj, true);
            auto* col_arr = reinterpret_cast<FakeArray*>(col_list._items);
            const bool order_ok =
                n_all == 2 && col_list._size == 2 && col_arr != nullptr &&
                reinterpret_cast<Object*>(managed::cached_ptr(col_arr->items[0])) == c_first &&
                reinterpret_cast<Object*>(managed::cached_ptr(col_arr->items[1])) == c_second;
            expect(order_ok, "Rigidbody2D::GetAttachedCollidersList returns creation order and excludes nested RB");

            Il2CppArray* out_arr = il2cpp::il2cpp_array_new(as_il2cpp(&g_collider2d), 4);
            const int32_t n_solid = rb_arr_fn(reinterpret_cast<intptr_t>(rb_p), out_arr, false);
            auto* out_fa = reinterpret_cast<FakeArray*>(out_arr);
            expect(n_solid == 1 && reinterpret_cast<Object*>(managed::cached_ptr(out_fa->items[0])) == c_first,
                   "Rigidbody2D::GetAttachedCollidersArray filters triggers cleanly");

            player::destroy_immediate(p_root->game_object);
            flush_graveyard();
        }
    }

    // Material::sole_renderer() cleanup across get_or_clone_material, set_shared_material, set_material,
    // and set_shared_materials — including duplicate slots ([M, M]) and freeing the Renderer before the
    // replaced Material retires (preventing a dangling sole_renderer() dereference).
    {
        auto* mr = new render::MeshRenderer();
        auto* dup = new render::Material();
        dup->name = "DupMat";
        mr->set_shared_materials({dup, dup});
        expect(dup->sole_renderer() == mr, "set_shared_materials attaches sole_renderer");

        render::Material* c0 = mr->get_or_clone_material(0);
        expect(c0 && c0 != dup && c0->sole_renderer() == mr && dup->sole_renderer() == mr,
               "get_or_clone_material(0) preserves sole_renderer when another slot still holds dup");
        render::Material* c1 = mr->get_or_clone_material(1);
        expect(c1 && c1 != dup && c1->sole_renderer() == mr && dup->sole_renderer() == nullptr,
               "get_or_clone_material(1) clears sole_renderer once no slot holds dup");

        // set_shared_material clears both replaced shared slot and replaced cached instanced material,
        // while preserving sole_renderer if another slot still holds the material.
        auto* repl = new render::Material();
        mr->set_shared_material(0, repl);
        expect(repl->sole_renderer() == mr && c0->sole_renderer() == nullptr,
               "set_shared_material clears sole_renderer on overwritten instanced slot");
        mr->set_shared_materials({dup, dup});
        expect(dup->sole_renderer() == mr && repl->sole_renderer() == nullptr && c1->sole_renderer() == nullptr,
               "set_shared_materials clears sole_renderer on dropped shared and instanced slots");
        mr->set_shared_material(0, repl);
        expect(dup->sole_renderer() == mr, "set_shared_material preserves sole_renderer when slot 1 still holds dup");
        mr->set_shared_material(1, repl);
        expect(dup->sole_renderer() == nullptr && repl->sole_renderer() == mr,
               "set_shared_material clears sole_renderer once last duplicate slot is replaced");

        // set_material clears overwritten instanced slot while preserving retained slots.
        auto* inst_a = new render::Material();
        auto* inst_b = new render::Material();
        mr->set_material(0, inst_a);
        expect(inst_a->sole_renderer() == mr, "set_material attaches sole_renderer");
        mr->set_material(0, inst_b);
        expect(inst_a->sole_renderer() == nullptr && inst_b->sole_renderer() == mr,
               "set_material clears sole_renderer on overwritten instanced slot");

        // set_shared_materials preserves sole_renderer on retained materials and clears dropped ones.
        auto* keep = new render::Material();
        auto* drop = new render::Material();
        mr->set_shared_materials({keep, drop});
        expect(keep->sole_renderer() == mr && drop->sole_renderer() == mr &&
                   repl->sole_renderer() == nullptr && inst_b->sole_renderer() == nullptr,
               "set_shared_materials attaches new slots and clears old shared/instanced slots");
        mr->set_shared_materials({keep, repl});
        expect(keep->sole_renderer() == mr && repl->sole_renderer() == mr && drop->sole_renderer() == nullptr,
               "set_shared_materials keeps sole_renderer on retained slot and clears dropped slot");

        // End-to-end UAF regression: clone replaces sole_renderer's material, Renderer is retired and
        // deleted via flush_graveyard(), then the original material is retired with no dangling access.
        auto* victim_mr = new render::MeshRenderer();
        auto* orig = new render::Material();
        orig->name = "OrigMat";
        victim_mr->push_shared_material(orig);
        expect(orig->sole_renderer() == victim_mr, "push_shared_material attaches sole_renderer");
        render::Material* inst = victim_mr->get_or_clone_material(0);
        expect(inst && inst != orig && inst->sole_renderer() == victim_mr && orig->sole_renderer() == nullptr,
               "get_or_clone_material clears sole_renderer on replaced primary material");
        retire_object(victim_mr);
        flush_graveyard();  // frees victim_mr native memory
        expect(inst->sole_renderer() == nullptr && orig->sole_renderer() == nullptr,
               "retiring Renderer leaves no dangling sole_renderer on either clone or original");
        retire_object(orig);
        retire_object(inst);
        retire_object(mr);
        retire_object(dup);
        retire_object(c0);
        retire_object(c1);
        retire_object(repl);
        retire_object(inst_a);
        retire_object(inst_b);
        retire_object(keep);
        retire_object(drop);
        flush_graveyard();
    }

    // Engine Review H1: FrameWorkers::dispatch with active==0 (0 worker threads) must execute ALL items
    // serially on worker_id 0 instead of dropping items 1..count-1.
    {
        struct ZeroWorkerCtx {
            std::atomic<int> hits[7]{};
            std::atomic<int> bad_worker{0};
        } ctx;
        FrameWorkers::set_max_workers_for_test(0);
        expect(!FrameWorkers::available(), "FrameWorkers zero-worker override reports unavailable");
        FrameWorkers::dispatch(&ctx, 7, [](void* raw, size_t i, uint32_t worker_id) {
            auto& c = *static_cast<ZeroWorkerCtx*>(raw);
            if (i < 7) c.hits[i].fetch_add(1, std::memory_order_relaxed);
            if (worker_id != 0) c.bad_worker.fetch_add(1, std::memory_order_relaxed);
        });
        bool all_once = (ctx.bad_worker.load() == 0);
        for (int i = 0; i < 7; ++i)
            if (ctx.hits[i].load() != 1) all_once = false;
        expect(all_once, "FrameWorkers zero-worker fallback runs every item 0..count-1 once on worker 0");
        FrameWorkers::set_max_workers_for_test(-1);

        struct NormalCtx {
            std::atomic<int> hits[7]{};
        } nctx;
        FrameWorkers::dispatch(&nctx, 7, [](void* raw, size_t i, uint32_t) {
            auto& c = *static_cast<NormalCtx*>(raw);
            if (i < 7) c.hits[i].fetch_add(1, std::memory_order_relaxed);
        });
        bool normal_ok = true;
        for (int i = 0; i < 7; ++i)
            if (nctx.hits[i].load() != 1) normal_ok = false;
        expect(normal_ok, "FrameWorkers restored automatic pool runs every item 0..count-1 once");
        FrameWorkers::shutdown();
    }

    // Engine Review M1: AddComponent<RectTransform> replacing a Transform clears quiet flags before
    // transferring children, propagates kBoneWatched and kJoint2DWatched onto replacement + ancestors,
    // and bumps bone_tgen and joint2d_tgen.
    {
        Transform* p = make_node("M1Parent", nullptr);
        Transform* mid = make_node("M1Mid", p);
        Transform* leaf = make_node("M1Leaf", mid);
        leaf->world_cache_flags_ |= Transform::kTcacheWorldValid;
        expect(leaf->mark_quiet_transform(), "M1: leaf marked quiet");
        expect((mid->has_changed_flags_ & Transform::kSubtreeHasQuiet) != 0,
               "M1: mid carries kSubtreeHasQuiet before RectTransform swap");
        leaf->watch_skin_bone();
        leaf->watch_joint2d();
        expect((mid->has_changed_flags_ & Transform::kBoneWatched) != 0 &&
                   (p->has_changed_flags_ & Transform::kBoneWatched) != 0,
               "M1: mid and parent carry kBoneWatched before RectTransform swap");
        // Exercise recovery from the transferred child alone, even if the old ancestor flags were lost.
        mid->has_changed_flags_ &= uint8_t(~Transform::kJoint2DWatched);
        p->has_changed_flags_ &= uint8_t(~Transform::kJoint2DWatched);

        const uint64_t qt_before = quiet_transform_generation();
        const uint64_t bt_before = bone_transform_generation();
        const uint64_t jt_before = joint2d_transform_generation();
        GameObject* mid_go = mid->game_object;
        auto* rt = static_cast<RectTransform*>(
            player::add_component(mid_go, managed::classes.rect_transform));
        expect(rt != nullptr && rt->game_object == mid_go, "M1: RectTransform replaced Transform");
        expect(quiet_transform_generation() > qt_before,
               "M1: RectTransform swap bumps quiet_transform_generation");
        expect((leaf->has_changed_flags_ & (Transform::kQuietTransform | Transform::kSubtreeHasQuiet)) == 0 &&
                   (rt->has_changed_flags_ & (Transform::kQuietTransform | Transform::kSubtreeHasQuiet)) == 0,
               "M1: RectTransform swap clears quiet flags on replacement and transferred descendants");
        expect(bone_transform_generation() > bt_before,
               "M1: RectTransform swap bumps bone_transform_generation for watched subtree");
        expect((rt->has_changed_flags_ & Transform::kBoneWatched) != 0 &&
                   (p->has_changed_flags_ & Transform::kBoneWatched) != 0,
               "M1: RectTransform swap propagates kBoneWatched onto replacement and ancestors");
        expect(joint2d_transform_generation() > jt_before,
               "M1: RectTransform swap bumps joint2d_transform_generation for watched subtree");
        expect((rt->has_changed_flags_ & Transform::kJoint2DWatched) != 0 &&
                   (p->has_changed_flags_ & Transform::kJoint2DWatched) != 0,
               "M1: RectTransform swap propagates kJoint2DWatched onto replacement and ancestors");
        const uint64_t bt_after_swap = bone_transform_generation();
        const uint64_t jt_after_swap = joint2d_transform_generation();
        rt->set_local_position({3.0f, 4.0f, 0.0f});
        expect(bone_transform_generation() > bt_after_swap,
               "M1: moving replacement RectTransform bumps bone_transform_generation");
        expect(joint2d_transform_generation() > jt_after_swap,
               "M1: moving ancestor replacement RectTransform bumps joint2d_transform_generation");

        retire_object(leaf->game_object);
        retire_object(rt->game_object);
        retire_object(p->game_object);
        retire_object(leaf);
        retire_object(rt);
        retire_object(p);
        flush_graveyard();
    }

    for (void* p : g_alloc_fixed) std::free(p);
    std::printf("core_hotpath: %s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

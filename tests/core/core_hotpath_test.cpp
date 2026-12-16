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
// - Direct Renderer icalls: wrapper identity, material array ownership, instancing and visibility.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/object.h"
#include "core/profile.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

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
        if (!k || !name) return nullptr;
        for (FakeField& f : as_fake(k)->fields) {
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        }
        return nullptr;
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
        auto arr = std::make_unique<FakeArray>();
        arr->klass = &g_obj_array;
        arr->element = as_fake(elem);
        arr->length = uint32_t(len);
        arr->items.assign(len, nullptr);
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
        return fa && !fa->items.empty() ? fa->items.data() : nullptr;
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
F renderer_call(const char* name) {
    auto* fn = icalls::registered_for_test(name);
    if (!fn) expect(false, name);
    return reinterpret_cast<F>(fn);
}

void test_direct_skinned_renderer() {
    using Get = Il2CppObject* (*)(Il2CppObject*);
    using Set = void (*)(Il2CppObject*, Il2CppObject*);
    auto mesh = renderer_call<Get>("UnityEngine.SkinnedMeshRenderer::get_sharedMesh()");
    auto set_mesh = renderer_call<Set>("UnityEngine.SkinnedMeshRenderer::set_sharedMesh(UnityEngine.Mesh)");
    auto root = renderer_call<Get>("UnityEngine.SkinnedMeshRenderer::get_rootBone()");
    auto set_root = renderer_call<Set>("UnityEngine.SkinnedMeshRenderer::set_rootBone(UnityEngine.Transform)");
    auto bones = renderer_call<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.SkinnedMeshRenderer::get_bones()");
    auto set_bones = renderer_call<void (*)(Il2CppObject*, Il2CppArray*)>(
        "UnityEngine.SkinnedMeshRenderer::set_bones(UnityEngine.Transform[])");
    auto materials = renderer_call<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Renderer::GetSharedMaterialArray()");
    if (g_failures) return;

    render::SkinnedMeshRenderer skin;
    skin.managed_class = as_il2cpp(&g_skinned);
    auto* self = managed::wrapper_of(&skin);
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

void test_direct_renderer(render::SpriteRenderer* sr) {
    using Get = Il2CppObject* (*)(Il2CppObject*);
    using GetArray = Il2CppArray* (*)(Il2CppObject*);
    using ArrayCall = void (*)(Il2CppObject*, Il2CppArray*);
    using Flag = bool (*)(Il2CppObject*);
    auto shared = renderer_call<Get>("UnityEngine.Renderer::GetSharedMaterial()");
    auto material = renderer_call<Get>("UnityEngine.Renderer::GetMaterial()");
    auto set = renderer_call<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Renderer::SetMaterial(UnityEngine.Material)");
    auto injected = renderer_call<intptr_t (*)(intptr_t)>("UnityEngine.Renderer::GetMaterial_Injected(System.IntPtr)");
    auto count = renderer_call<int32_t (*)(Il2CppObject*)>("UnityEngine.Renderer::GetMaterialCount()");
    auto shared_array = renderer_call<GetArray>("UnityEngine.Renderer::GetSharedMaterialArray()");
    auto materials = renderer_call<GetArray>("UnityEngine.Renderer::GetMaterialArray()");
    auto assign = renderer_call<ArrayCall>("UnityEngine.Renderer::SetMaterialArray(UnityEngine.Material[])");
    auto copy = renderer_call<ArrayCall>("UnityEngine.Renderer::CopyMaterialArray(UnityEngine.Material[])");
    auto copy_shared = renderer_call<ArrayCall>("UnityEngine.Renderer::CopySharedMaterialArray(UnityEngine.Material[])");
    auto enabled = renderer_call<Flag>("UnityEngine.Renderer::get_enabled()");
    auto enable = renderer_call<void (*)(Il2CppObject*, bool)>("UnityEngine.Renderer::set_enabled(System.Boolean)");
    auto visible = renderer_call<Flag>("UnityEngine.Renderer::get_isVisible()");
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
    expect(instance && instance != wrapper && instance == managed::wrapper_of(sr->active_material(0)) &&
               clones && clones->element == &g_material && clones->items.size() == 3 &&
               clones->items[0] == instance && !clones->items[1] && clones->items[2] && clones->items[2] != wrapper,
           "material and materials reuse the first clone and instantiate populated slots");
    if (g_failures) return;
    expect(unwrap_handle(injected(reinterpret_cast<intptr_t>(sr))) == sr->active_material(0),
           "injected getter returns a handle to the same native instance");
    auto* short_array = il2cpp::il2cpp_array_new(source->managed_class, 1);
    copy(self, short_array);
    expect(array(short_array)->items[0] == instance, "CopyMaterialArray respects destination capacity");
    copy_shared(self, short_array);
    expect(array(short_array)->items[0] == wrapper, "CopySharedMaterialArray uses the shared slot");
    set(self, nullptr);
    expect(!shared(self) && !material(self) && count(self) == 3, "clearing slot zero invalidates its clone");
    set(self, wrapper);
    auto* replacement = material(self);
    expect(shared(self) == wrapper && replacement && replacement != instance, "single assignment resets the instance");
    assign(self, nullptr);
    auto* empty = array(materials(self));
    expect(!count(self) && empty && empty->items.empty(), "cleared renderer returns an empty managed array");

    expect(enabled(self) && !visible(self), "enabled renderer starts unseen");
    sr->seen_frame = 1;
    expect(visible(self), "isVisible reads the native culling stamp");
    enable(self, false);
    expect(!enabled(self) && !visible(self) && !sr->seen_frame, "disabling clears visibility immediately");
    enable(self, true);
    expect(enabled(self) && !visible(self), "re-enabling waits for a new cull");
}

}  // namespace

int main() {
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
    // Non-ASCII UTF-8 node name: "café_日本語"
    const std::string utf8_name = "caf\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    Transform* utf8_node = make_node(utf8_name, root);

    auto call_find = [&](Transform* base, std::string_view utf8_path, bool active_only = false) -> Object* {
        std::u16string u16 = managed::utf8_to_utf16(utf8_path);
        managed::ManagedSpanWrapper span{u16.empty() ? nullptr : u16.data(), int32_t(u16.size())};
        return unwrap_handle(find_rel(reinterpret_cast<intptr_t>(base), &span, active_only));
    };

    expect(call_find(root, "A") == a, "Transform::Find: single segment");
    expect(call_find(root, "A/B/C") == c, "Transform::Find: multi-segment a/b/c");
    expect(call_find(root, "/A/B") == b, "Transform::Find: leading slash");
    expect(call_find(root, "A/B/") == b, "Transform::Find: trailing slash");
    expect(call_find(root, "/A//B///C/") == c, "Transform::Find: leading, trailing, and repeated slashes");
    expect(call_find(root, "") == root, "Transform::Find: empty path returns self");
    expect(call_find(root, "///") == root, "Transform::Find: slashes-only path returns self");
    expect(call_find(root, "Missing") == nullptr, "Transform::Find: missing single segment");
    expect(call_find(root, "A/Missing/C") == nullptr, "Transform::Find: missing middle segment");
    expect(call_find(root, "Hidden", false) == inactive_child, "Transform::Find: finds inactive when is_active_only=false");
    expect(call_find(root, "Hidden", true) == nullptr, "Transform::Find: skips inactive when is_active_only=true");
    expect(call_find(root, long_seg1 + "/" + long_seg2) == long2,
           "Transform::Find: long path (>128 UTF-16 chars) falls back to heap cleanly");
    expect(call_find(root, utf8_name) == utf8_node, "Transform::Find: non-ASCII UTF-16 path matches UTF-8 name");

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

    test_direct_renderer(sr);
    test_direct_skinned_renderer();
    for (void* p : g_alloc_fixed) std::free(p);
    std::printf("core_hotpath: %s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

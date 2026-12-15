// Older Unity icalls receive managed wrappers even on methods named *_Injected.
// Exercise their real signatures independently of Unity 6's span and handle bindings.
#include <cstdlib>
#include <cstring>

#include "player/player.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/ui.h"
#include "scripting/managed.h"
#include "test_assert.h"

using namespace radical;
using namespace radical::test;

namespace {

// The fake Object has m_CachedPtr at offset zero (the default before engine init).
// Keep AsyncOperation.m_Ptr at a different offset and expose it only on the base class.
struct Wrapper {
    intptr_t cached_ptr;
    const Il2CppClass* klass;
    intptr_t operation;
};

int object_type, async_type, request_type, camera_type, ptr_field;
Il2CppClass* klass(int& token) { return reinterpret_cast<Il2CppClass*>(&token); }

void install_runtime() {
    il2cpp::il2cpp_string_new = [](const char* s) {
        static std::u16string result;
        result = managed::utf8_to_utf16(s);
        return reinterpret_cast<Il2CppString*>(result.data());
    };
    il2cpp::il2cpp_class_from_system_type = [](Il2CppReflectionType* type) {
        return reinterpret_cast<Il2CppClass*>(type);
    };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) { return reinterpret_cast<Il2CppChar*>(s); };
    il2cpp::il2cpp_string_length = [](Il2CppString* s) {
        int32_t n = 0;
        while (il2cpp::il2cpp_string_chars(s)[n]) ++n;
        return n;
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) { return std::calloc(1, size); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** slot, void* value) { *slot = value; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) {
        return reinterpret_cast<Il2CppObject*>(new Wrapper{0, k, 0});
    };
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* count) {
        static const Il2CppAssembly* assembly = nullptr;
        *count = 1;
        return &assembly;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "UnityEngine"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (std::strcmp(ns, "UnityEngine")) return nullptr;
        if (!std::strcmp(name, "AsyncOperation")) return klass(async_type);
        if (!std::strcmp(name, "ResourceRequest")) return klass(request_type);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) {
        return k == klass(async_type) && !std::strcmp(name, "m_Ptr") ? reinterpret_cast<FieldInfo*>(&ptr_field) : nullptr;
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo*) { return offsetof(Wrapper, operation); };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* self, FieldInfo*, void* out) {
        *static_cast<intptr_t*>(out) = reinterpret_cast<Wrapper*>(self)->operation;
    };
    // Handles must be distinct from wrappers to catch accidental Unity 6 handle returns.
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> void* { return new Il2CppObject*(obj); };
    il2cpp::il2cpp_gchandle_new_weakref = il2cpp::il2cpp_gchandle_new;
    il2cpp::il2cpp_gchandle_free = [](void* h) { delete static_cast<Il2CppObject**>(h); };
}

Il2CppObject* wrap(Object* o, int& type = object_type) {
    o->managed_class.store(klass(type));
    return managed::wrapper_of(o);
}

void scene_name() {
    auto name = test_icall<Il2CppString* (*)(int32_t)>(
        "UnityEngine.SceneManagement.Scene::GetNameInternal(System.Int32)");
    if (g_failures) return;
    expect(managed::to_utf8(name(-1)) == "DontDestroyOnLoad", "scene handle returns a managed string");
    auto* missing = name(0);
    expect(missing && managed::to_utf8(missing).empty(), "invalid scene returns an empty managed string");
}

void hierarchy() {
    using Find = Il2CppObject* (*)(Il2CppString*);
    auto find = test_icall<Find>("UnityEngine.GameObject::Find(System.String)");
    auto by_tag = test_icall<Find>("UnityEngine.GameObject::FindGameObjectWithTag(System.String)");
    auto relative = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppString*, bool)>(
        "UnityEngine.Transform::FindRelativeTransformWithPath(UnityEngine.Transform,System.String,System.Boolean)");
    auto set_parent = test_icall<void (*)(Il2CppObject*, Il2CppObject*, bool)>(
        "UnityEngine.Transform::SetParent(UnityEngine.Transform,System.Boolean)");
    auto get_parent = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Transform::GetParent()");
    using Position = void (*)(Il2CppObject*, Vector3*);
    auto set_local = test_icall<Position>("UnityEngine.Transform::set_localPosition_Injected(UnityEngine.Vector3&)");
    auto get_world = test_icall<Position>("UnityEngine.Transform::get_position_Injected(UnityEngine.Vector3&)");
    if (g_failures) return;

    auto* root = player::create_game_object("Root");
    auto* child = player::create_game_object("Eye");
    child->set_tag("Lens");
    auto* go = wrap(child);
    auto* parent = wrap(root->transform());
    auto* t = wrap(child->transform());
    root->transform()->set_position({5, 0, 0});
    set_parent(t, parent, false);
    Vector3 pos{2, 3, 4};
    set_local(t, &pos);
    get_world(t, &pos);
    expect(get_parent(t) == parent && pos.x == 7 && pos.y == 3 && pos.z == 4, "managed parent and world position");
    Il2CppChar path[] = {'/', 'R', 'o', 'o', 't', '/', 'E', 'y', 'e', 0};
    Il2CppChar tag[] = {'L', 'e', 'n', 's', 0};
    auto* name = reinterpret_cast<Il2CppString*>(path);
    auto* leaf = reinterpret_cast<Il2CppString*>(path + 6);
    expect(go && find(name) == go && by_tag(reinterpret_cast<Il2CppString*>(tag)) == go, "lookup returns same wrapper");
    child->set_active_self(false);
    expect(!find(name) && !relative(parent, leaf, true) && relative(parent, leaf, false) == t, "inactive lookup rules");
}

void child_lookup() {
    auto child = test_icall<Il2CppObject* (*)(Il2CppObject*, int32_t)>("UnityEngine.Transform::GetChild(System.Int32)");
    auto scale = test_icall<void (*)(Il2CppObject*, Vector3*)>(
        "UnityEngine.Transform::get_lossyScale_Injected(UnityEngine.Vector3&)");
    auto find = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppReflectionType*, bool)>(
        "UnityEngine.GameObject::GetComponentInChildren(System.Type,System.Boolean)");
    auto main_camera = test_icall<Il2CppObject* (*)()>("UnityEngine.Camera::get_main()");
    auto main_handle = test_icall<intptr_t (*)()>("UnityEngine.Camera::get_main_Injected()");
    if (g_failures) return;

    auto* root = player::create_game_object("Rig");
    auto* branch = player::create_game_object("Branch");
    auto* leaf = player::create_game_object("Leaf");
    auto* sibling = player::create_game_object("Sibling");
    player::set_parent(branch->transform(), root->transform(), false);
    player::set_parent(leaf->transform(), branch->transform(), false);
    player::set_parent(sibling->transform(), root->transform(), false);
    auto* parent = wrap(root->transform());
    auto* first = wrap(branch->transform());
    auto* second = wrap(sibling->transform());
    branch->set_active_self(false);
    expect(child(parent, 0) == first && child(parent, 1) == second, "child order includes inactive transforms");
    expect(!child(parent, -1) && !child(parent, 2), "out of range child indices");

    root->transform()->local_scale = {2, 3, 4};
    root->transform()->mark_transform_changed();
    branch->transform()->local_scale = {3, 4, 5};
    branch->transform()->mark_transform_changed();
    Vector3 world{};
    scale(first, &world);
    expect(world.x == 6 && world.y == 12 && world.z == 20, "lossy scale includes parent scale");

    auto* a = new Camera();
    auto* b = new Camera();
    leaf->add_component(a);
    sibling->add_component(b);
    auto* left = wrap(a, camera_type);
    auto* right = wrap(b, camera_type);
    auto* go = wrap(root);
    auto* type = reinterpret_cast<Il2CppReflectionType*>(&camera_type);
    expect(left && right && find(go, type, false) == right && find(go, type, true) == left,
           "depth first search skips inactive subtrees unless requested");
    expect(find(wrap(leaf), type, false) == left, "search always checks the receiver");

    leaf->set_tag("MainCamera");
    expect(!main_camera(), "skip inactive hierarchy and untagged cameras");
    sibling->set_tag("MainCamera");
    expect(main_camera() == right && main_handle() == managed::return_object(b),
           "same tagged camera returned by wrapper and handle");
    branch->set_active_self(true);
    expect(main_camera() == left, "first enabled tagged camera in creation order");
    a->enabled = false;
    expect(main_camera() == right, "skip disabled camera");
}

void camera() {
    using Assign = void (*)(Il2CppObject*, Il2CppObject*);
    auto assign = test_icall<Assign>("UnityEngine.Canvas::set_worldCamera(UnityEngine.Camera)");
    auto set = test_icall<Assign>("UnityEngine.Camera::set_targetTexture(UnityEngine.RenderTexture)");
    auto get = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Camera::get_targetTexture()");
    auto fov = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.Camera::set_fieldOfView(System.Single)");
    if (g_failures) return;

    auto* c = new Camera();
    auto* canvas = new render::Canvas();
    auto* target = wrap(new render::RenderTexture());
    auto* self = wrap(c);
    assign(wrap(canvas), self);
    set(self, target);
    fov(self, 45);
    expect(target && canvas->world_camera == c && c->field_of_view == 45 && get(self) == target,
           "camera and target identity");
    set(self, nullptr);
    expect(!c->target_texture && !get(self), "clear camera target");
}

void resource_request() {
    auto load = test_icall<Il2CppObject* (*)(Il2CppString*, Il2CppReflectionType*)>(
        "UnityEngine.ResourcesAPIInternal::LoadAsyncInternal(System.String,System.Type)");
    auto done = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AsyncOperation::get_isDone()");
    if (g_failures) return;

    // No assets open. Even a miss produces a completed request with a real native ID.
    auto* request = load(nullptr, nullptr);
    auto* wrapper = reinterpret_cast<Wrapper*>(request);
    expect(wrapper && wrapper->klass == klass(request_type), "LoadAsync returns a ResourceRequest");
    if (!wrapper) return;
    auto id = wrapper->operation;
    player::async_op_set_priority(id, 7);
    expect(id && player::async_op_get_priority(id) == 7 && done(request), "request owns a completed operation");
    player::async_op_destroy(id);
    expect(player::async_op_get_priority(id) == 0, "operation can be released");
}

}  // namespace

int main() {
    install_runtime();
    scene_name();
    hierarchy();
    child_lookup();
    camera();
    resource_request();
    return summary("direct bindings");
}

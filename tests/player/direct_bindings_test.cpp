// Older Unity icalls receive managed wrappers even on methods named *_Injected.
// Exercise their real signatures independently of Unity 6's span and handle bindings.
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "animation/data.h"
#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/legacy.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "bindings/box_collider.h"
#include "bindings/marshal.h"
#include "core/animation_curve.h"
#include "core/gradient.h"
#include "core/unity_math.h"
#include "gfx/caps.h"
#include "particles/particles.h"
#include "player/director.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "player/screen.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/line.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "text/font.h"
#include "text/layout.h"
#include "test_runner.h"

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

struct List {
    Wrapper object;
    Il2CppArray* items;
    int32_t size;
};

int object_type, async_type, request_type, camera_type, ptr_field, list_type, items_field, size_field;
int handles;
Il2CppClass* klass(int& token) { return reinterpret_cast<Il2CppClass*>(&token); }

void install_runtime() {
    set_object_destroy_hook(managed::release_wrapper);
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
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) {
        return const_cast<Il2CppClass*>(reinterpret_cast<Wrapper*>(obj)->klass);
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
        if (k == klass(list_type)) {
            if (!std::strcmp(name, "_items")) return reinterpret_cast<FieldInfo*>(&items_field);
            if (!std::strcmp(name, "_size")) return reinterpret_cast<FieldInfo*>(&size_field);
        }
        return k == klass(async_type) && !std::strcmp(name, "m_Ptr") ? reinterpret_cast<FieldInfo*>(&ptr_field) : nullptr;
    };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo*) { return 0; };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) { return reinterpret_cast<const Il2CppType*>(f); };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) {
        return int(t == reinterpret_cast<const Il2CppType*>(&items_field) ? IL2CPP_TYPE_SZARRAY : IL2CPP_TYPE_I);
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* arr) { return static_cast<void*>(arr); };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo*) { return offsetof(Wrapper, operation); };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* self, FieldInfo* field, void* out) {
        if (field == reinterpret_cast<FieldInfo*>(&items_field))
            *static_cast<Il2CppArray**>(out) = reinterpret_cast<List*>(self)->items;
        else
            *static_cast<intptr_t*>(out) = reinterpret_cast<Wrapper*>(self)->operation;
    };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) {
        return k == klass(request_type) ? klass(async_type) : nullptr;
    };
    // Handles must be distinct from wrappers to catch accidental Unity 6 handle returns.
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> void* {
        ++handles;
        return new Il2CppObject*(obj);
    };
    il2cpp::il2cpp_gchandle_new_weakref = il2cpp::il2cpp_gchandle_new;
    il2cpp::il2cpp_gchandle_get_target = [](void* h) { return *static_cast<Il2CppObject**>(h); };
    il2cpp::il2cpp_gchandle_free = [](void* h) {
        --handles;
        delete static_cast<Il2CppObject**>(h);
    };
}

Il2CppObject* wrap(Object* o, int& type = object_type) {
    o->managed_class.store(klass(type));
    return managed::wrapper_of(o);
}

void layers_and_tags() {
    auto set_layer = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.GameObject::set_layer(System.Int32)");
    auto get_layer = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.GameObject::get_layer()");
    auto from_name = test_icall<int32_t (*)(Il2CppString*)>("UnityEngine.LayerMask::NameToLayer(System.String)");
    auto to_name = test_icall<Il2CppString* (*)(int32_t)>("UnityEngine.LayerMask::LayerToName(System.Int32)");
    auto set_tag = test_icall<void (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.GameObject::set_tag(System.String)");
    auto compare = test_icall<bool (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.GameObject::CompareTag(System.String)");
    if (g_failures) return;

    auto* go = player::create_game_object("Tagged");
    auto* self = wrap(go);
    const auto initial = layer_generation();
    set_layer(self, 31);
    expect(get_layer(self) == 31 && go->layer == 31 && initial != layer_generation(), "direct layer invalidates caches");
    const auto changed = layer_generation();
    set_layer(self, 31);
    expect(layer_generation() == changed, "same layer leaves caches valid");
    expect(from_name(il2cpp::il2cpp_string_new("Unknown")) == -1, "missing layer name");
    auto* missing = to_name(32);
    expect(missing && managed::to_utf8(missing).empty(), "missing layer returns a managed empty string");

    Il2CppChar tag[] = {'A', 0x03bb, 0};
    auto* value = reinterpret_cast<Il2CppString*>(tag);
    set_tag(self, value);
    expect(compare(self, value) && go->tag() == "A\xce\xbb", "managed UTF-16 tag round trip");
    expect(!compare(self, il2cpp::il2cpp_string_new("Absent")) && find_tag_id("Absent") < 0,
           "CompareTag does not intern unknown tags");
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
    auto from_id = test_icall<Il2CppObject* (*)(int32_t)>("UnityEngine.Object::FindObjectFromInstanceID(System.Int32)");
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
    expect(from_id(child->instance_id) == go && !from_id(0), "instance ID resolves to the managed wrapper");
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
    auto current = test_icall<Il2CppObject* (*)()>("UnityEngine.Camera::get_current()");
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
    expect(!current(), "current camera is null outside rendering even when a main camera exists");
}

void parent_lookup() {
    auto get_root = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Transform::GetRoot()");
    auto root_handle = test_icall<intptr_t (*)(intptr_t)>("UnityEngine.Transform::GetRoot_Injected(System.IntPtr)");
    auto find = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppReflectionType*, bool)>(
        "UnityEngine.GameObject::GetComponentInParent(System.Type,System.Boolean)");
    auto find_2019 = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppReflectionType*)>(
        "UnityEngine.GameObject::GetComponentInParent(System.Type)");
    if (g_failures) return;

    auto* root = player::create_game_object("Root");
    auto* middle = player::create_game_object("Middle");
    auto* leaf = player::create_game_object("Leaf");
    player::set_parent(middle->transform(), root->transform(), false);
    player::set_parent(leaf->transform(), middle->transform(), false);
    auto* type = reinterpret_cast<Il2CppReflectionType*>(&camera_type);
    auto* self = wrap(leaf);
    expect(!find(self, type, true), "missing parent component returns null");
    auto* outer = new Camera();
    auto* inner = new Camera();
    root->add_component(outer);
    middle->add_component(inner);
    auto* far_camera = wrap(outer, camera_type);
    auto* near_camera = wrap(inner, camera_type);
    middle->set_active_self(false);
    expect(far_camera && find(self, type, false) == far_camera, "skip an inactive parent and continue searching");
    expect(near_camera && find(self, type, true) == near_camera, "include the nearest inactive parent");
    expect(find_2019(self, type) == far_camera, "2019 parent lookup excludes inactive parents");
    // The hierarchy probe's gc-C2-par-act and gc-C2-par-all cover this exact inactive receiver.
    auto* receiver = wrap(middle);
    expect(find(receiver, type, false) == far_camera, "parent lookup skips the inactive receiver");
    expect(find(receiver, type, true) == near_camera, "includeInactive checks the receiver first");
    middle->set_active_self(true);
    expect(find(receiver, type, false) == near_camera, "parent lookup checks an active receiver first");
    middle->set_active_self(false);

    auto* top = wrap(root->transform());
    auto* branch = wrap(middle->transform());
    auto* bottom = wrap(leaf->transform());
    expect(get_root(top) == top, "a root transform returns its own wrapper");
    expect(get_root(bottom) == top, "root lookup crosses an inactive parent");
    expect(root_handle(managed::cached_ptr(bottom)) == managed::return_object(root->transform()),
           "Unity 6 root lookup returns a handle");
    player::set_parent(middle->transform(), nullptr, false);
    expect(get_root(bottom) == branch, "root follows hierarchy changes");
    expect(!get_root(nullptr), "null transform has no root");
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

void canvas_layout() {
    using Flag = bool (*)(Il2CppObject*);
    auto distance = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Canvas::get_planeDistance()");
    auto root = test_icall<Flag>("UnityEngine.Canvas::get_isRootCanvas()");
    auto mode = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_renderMode()");
    auto scale = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Canvas::get_scaleFactor()");
    auto set_scale = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.Canvas::set_scaleFactor(System.Single)");
    auto size = test_icall<void (*)(Il2CppObject*, Vector2*)>(
        "UnityEngine.Canvas::get_renderingDisplaySize_Injected(UnityEngine.Vector2&)");
    auto display = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_targetDisplay()");
    auto set_display = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Canvas::set_targetDisplay(System.Int32)");
    using SetFlag = void (*)(Il2CppObject*, bool);
    auto perfect = test_icall<Flag>("UnityEngine.Canvas::get_pixelPerfect()");
    auto set_perfect = test_icall<SetFlag>("UnityEngine.Canvas::set_pixelPerfect(System.Boolean)");
    auto override_perfect = test_icall<Flag>("UnityEngine.Canvas::get_overridePixelPerfect()");
    auto set_override = test_icall<SetFlag>("UnityEngine.Canvas::set_overridePixelPerfect(System.Boolean)");
    auto sorting = test_icall<Flag>("UnityEngine.Canvas::get_overrideSorting()");
    auto rect = test_icall<void (*)(Il2CppObject*, Rect*)>("UnityEngine.RectTransform::get_rect_Injected(UnityEngine.Rect&)");
    if (g_failures) return;

    auto* parent = player::create_game_object("Canvas");
    auto* child = player::create_game_object("Nested");
    player::set_parent(child->transform(), parent->transform(), false);
    auto* canvas = new render::Canvas();
    auto* nested = new render::Canvas();
    parent->add_component(canvas);
    child->add_component(nested);
    canvas->render_mode = 2;
    set_scale(wrap(canvas), 1.5f);
    nested->override_sorting = true;
    canvas->plane_distance = 17.5f;
    expect(distance(wrap(nested)) == 17.5f, "nested canvas uses root plane distance");
    expect(root(wrap(canvas)) && !root(wrap(nested)) && mode(wrap(nested)) == 2, "nested canvas uses root render mode");
    expect(scale(wrap(canvas)) == 1.5f && sorting(wrap(nested)) && !sorting(wrap(canvas)), "canvas scale and sorting");

    set_display(wrap(canvas), 2);
    expect(display(wrap(canvas)) == 2 && canvas->target_display == 2, "canvas display index");
    Vector2 pixels{-1, -1};
    size(wrap(nested), &pixels);
    auto dims = canvas->pixel_rect();
    expect(pixels.x == dims.width && pixels.y == dims.height, "nested canvas returns root display dimensions");
    set_perfect(wrap(canvas), true);
    set_perfect(wrap(nested), false);
    expect(perfect(wrap(nested)) && !override_perfect(wrap(nested)), "nested canvas inherits pixel snapping");
    set_override(wrap(nested), true);
    expect(!perfect(wrap(nested)) && perfect(wrap(canvas)), "nested override only changes the child");

    auto* rt = new RectTransform();
    rt->size_delta = {80, 32};
    rt->pivot = {0.25f, 0.75f};
    Rect r{};
    rect(wrap(rt), &r);
    expect(r.x == -20 && r.y == -24 && r.width == 80 && r.height == 32, "rect out parameter includes the pivot");
}

void ui_assets() {
    using Get = Il2CppObject* (*)(Il2CppObject*);
    auto texture = test_icall<Get>("UnityEngine.Sprite::get_texture()");
    auto material = test_icall<Get>("UnityEngine.Font::get_material()");
    auto set_material = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Font::set_material(UnityEngine.Material)");
    if (g_failures) return;

    auto* sprite = new render::Sprite();
    auto* image = wrap(sprite);
    expect(!texture(image), "empty sprite has no texture");
    sprite->texture = new render::Texture2D();
    auto* tex = wrap(sprite->texture);
    expect(texture(image) == tex, "sprite returns the managed texture wrapper");
    auto* font = wrap(new text::Font());
    auto* mat = wrap(new render::Material());
    set_material(font, mat);
    expect(material(font) == mat, "font returns the assigned material wrapper");
    set_material(font, nullptr);
    expect(!material(font), "clearing the font material drops the reference");
}

void canvas_renderer() {
    using Assign = void (*)(Il2CppObject*, Il2CppObject*);
    auto cull = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::get_cull()");
    auto transparent = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::get_cullTransparentMesh()");
    auto set_transparent = test_icall<void (*)(Il2CppObject*, bool)>(
        "UnityEngine.CanvasRenderer::set_cullTransparentMesh(System.Boolean)");
    auto count = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.CanvasRenderer::set_materialCount(System.Int32)");
    auto material = test_icall<void (*)(Il2CppObject*, Il2CppObject*, int32_t)>(
        "UnityEngine.CanvasRenderer::SetMaterial(UnityEngine.Material,System.Int32)");
    auto default_mat = test_icall<Il2CppObject* (*)()>("UnityEngine.Canvas::GetDefaultCanvasMaterial()");
    auto texture = test_icall<Assign>("UnityEngine.CanvasRenderer::SetTexture(UnityEngine.Texture)");
    auto alpha = test_icall<Assign>("UnityEngine.CanvasRenderer::SetAlphaTexture(UnityEngine.Texture)");
    auto mesh = test_icall<Assign>("UnityEngine.CanvasRenderer::SetMesh(UnityEngine.Mesh)");
    auto clear = test_icall<void (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::Clear()");
    auto extract = test_icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.NoAllocHelpers::ExtractArrayFromList(System.Object)");
    if (g_failures) return;

    auto* cr = new render::CanvasRenderer();
    auto* self = wrap(cr);
    cr->set_cull(true);
    set_transparent(self, false);
    expect(cull(self) && !transparent(self), "transparent mesh culling is independent of cull");
    set_transparent(self, true);
    expect(transparent(self) && cr->cull_transparent_mesh(), "transparent mesh culling reaches the renderer");
    (new render::Shader())->name = "UI/Default";
    auto* ui = render::default_canvas_material();
    auto* expected = ui ? wrap(ui) : nullptr;
    expect(expected && default_mat() == expected, "default material returns a managed wrapper");
    count(self, 2);
    expect(cr->data() && cr->data()->materials.size() == 2, "material count reserves both slots");
    material(self, default_mat(), 1);
    auto* color = new render::Texture2D();
    auto* mask = new render::Texture2D();
    texture(self, wrap(color));
    alpha(self, wrap(mask));
    const auto* data = cr->data();
    expect(data && data->materials.size() == 2 && !data->materials[0] && data->materials[1] == ui &&
           data->texture == color && data->alpha_texture == mask, "material index and distinct texture wrappers");
    alpha(self, nullptr);
    expect(data && !data->alpha_texture && data->texture == color, "null clears just the alpha texture");

    // Model a List<Vector3> with unused capacity. Unity passes the array and count separately.
    constexpr uint32_t capacity = 8;
    Vector3 vertices[capacity] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    List list{{0, klass(list_type), 0}, reinterpret_cast<Il2CppArray*>(vertices), 3};
    auto* array = extract(reinterpret_cast<Il2CppObject*>(&list));
    expect(array == list.items && list.size == 3, "list extraction preserves backing array identity");
    expect(!extract(nullptr) && !extract(self), "list extraction rejects null and non-list objects");
    using Upload = void (*)(Il2CppObject*, int32_t, int32_t, int32_t, Il2CppArray*, int32_t, int32_t, int32_t, int32_t);
    auto upload = test_icall<Upload>(
        "UnityEngine.Mesh::SetArrayForChannelImpl(UnityEngine.Rendering.VertexAttribute,"
        "UnityEngine.Rendering.VertexAttributeFormat,System.Int32,System.Array,System.Int32,System.Int32,"
        "System.Int32,UnityEngine.Rendering.MeshUpdateFlags)");
    if (g_failures) return;
    auto* source = new render::Mesh();
    auto prev_len = il2cpp::il2cpp_array_length;
    il2cpp::il2cpp_array_length = [](Il2CppArray*) { return capacity; };
    upload(wrap(source), 0, 0, 3, array, capacity, 0, list.size, 0);
    il2cpp::il2cpp_array_length = prev_len;
    const uint32_t indices[] = {0, 1, 2};
    source->set_indices(0, 0, indices, 3, true, 0);
    mesh(self, wrap(source));
    expect(data && data->source_mesh == source && data->mesh_data.vertex_count == 3 &&
           !data->mesh_data.empty() && data->mesh_data.submeshes[0].index_count == 3, "renderer receives a triangle");
    clear(self);
    expect(!cr->data(), "clear releases mesh and materials");
}

void camera_viewport() {
    auto depth = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Camera::get_depth()");
    auto set_depth = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.Camera::set_depth(System.Single)");
    auto mask = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_cullingMask()");
    auto set_mask = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Camera::set_cullingMask(System.Int32)");
    using RectCall = void (*)(Il2CppObject*, Rect*);
    auto get_rect = test_icall<RectCall>("UnityEngine.Camera::get_rect_Injected(UnityEngine.Rect&)");
    auto set_rect = test_icall<RectCall>("UnityEngine.Camera::set_rect_Injected(UnityEngine.Rect&)");
    if (g_failures) return;

    auto* c = new Camera();
    auto* self = wrap(c);
    set_depth(self, -2.5f);
    set_mask(self, -5);
    Rect viewport{0.25f, 0.125f, 0.5f, 0.75f}, actual{};
    set_rect(self, &viewport);
    get_rect(self, &actual);
    expect(depth(self) == -2.5f && c->depth == -2.5f, "fractional negative camera depth");
    expect(mask(self) == -5 && c->culling_mask == 0xfffffffbu, "signed culling mask retains layer 31");
    expect(actual.x == viewport.x && actual.y == viewport.y && actual.width == viewport.width &&
           actual.height == viewport.height && c->rect.width == viewport.width, "normalized viewport round trip");
}

void device_identifier() {
    auto direct = test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetDeviceUniqueIdentifier()");
    auto injected = test_icall<void (*)(managed::ManagedSpanWrapper*)>(
        "UnityEngine.SystemInfo::GetDeviceUniqueIdentifier_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)");
    if (g_failures) return;

    for (int i = 0; i < 2; ++i) {
        auto* value = direct();
        expect(value && managed::to_utf8(value) == "n/a", "direct device identifier uses Unity's unsupported value");
        managed::ManagedSpanWrapper span{};
        injected(&span);
        expect(span.begin && managed::to_utf8(&span) == "n/a", "injected device identifier uses Unity's unsupported value");
        if (span.length > 0) managed::bindings_free(span.begin);
    }
}

void camera_projection() {
    using Get = float (*)(Il2CppObject*);
    using Set = void (*)(Il2CppObject*, float);
    auto version = test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetGraphicsDeviceVersion()");
    auto aspect = test_icall<Get>("UnityEngine.Camera::get_aspect()");
    auto set_aspect = test_icall<Set>("UnityEngine.Camera::set_aspect(System.Single)");
    auto reset = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Camera::ResetAspect()");
    auto near_clip = test_icall<Get>("UnityEngine.Camera::get_nearClipPlane()");
    auto set_near = test_icall<Set>("UnityEngine.Camera::set_nearClipPlane(System.Single)");
    auto far_clip = test_icall<Get>("UnityEngine.Camera::get_farClipPlane()");
    auto set_far = test_icall<Set>("UnityEngine.Camera::set_farClipPlane(System.Single)");
    auto fov = test_icall<Get>("UnityEngine.Camera::get_fieldOfView()");
    auto perspective = test_icall<void (*)(float, float, float, float, render::Matrix4*)>(
        "UnityEngine.Matrix4x4::Perspective_Injected(System.Single,System.Single,System.Single,System.Single,UnityEngine.Matrix4x4&)");
    auto set_color = test_icall<void (*)(Il2CppObject*, const Color*)>(
        "UnityEngine.Camera::set_backgroundColor_Injected(UnityEngine.Color&)");
    auto get_color = test_icall<void (*)(Il2CppObject*, Color*)>(
        "UnityEngine.Camera::get_backgroundColor_Injected(UnityEngine.Color&)");
    auto project = test_icall<void (*)(Il2CppObject*, const Vector3*, int32_t, Vector3*)>(
        "UnityEngine.Camera::WorldToScreenPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)");
    if (g_failures) return;

    auto* device = version();
    expect(device && managed::to_utf8(device) == gfx::caps().device_version, "managed graphics version");
    auto* c = new Camera();
    player::create_game_object("Projection")->add_component(c);
    auto* self = wrap(c, camera_type);
    auto* rt = new render::RenderTexture();
    rt->width = 400;
    rt->height = 200;
    c->target_texture = rt;
    c->orthographic = false;
    c->field_of_view = 90;
    expect(aspect(self) == 2 && near_clip(self) == c->near_clip && far_clip(self) == c->far_clip,
           "automatic aspect and native clip distances before any setters");
    render::Matrix4 p{};
    perspective(fov(self), aspect(self), near_clip(self), far_clip(self), &p);
    for (float value : p.m) check(std::isfinite(value), "finite perspective coefficient");
    expect_near(p.at(0, 0), 0.5, 1e-5, "horizontal scale uses automatic aspect");

    set_aspect(self, 1);
    set_near(self, 0.5f);
    set_far(self, 128);
    expect(aspect(self) == 1 && near_clip(self) == 0.5f && far_clip(self) == 128 &&
           c->aspect == 1 && c->near_clip == 0.5f && c->far_clip == 128, "direct lens settings update native camera");
    const Color bg{0.25f, 0.5f, 0.75f, 1};
    Color result{};
    set_color(self, &bg);
    get_color(self, &result);
    expect(result.r == bg.r && result.g == bg.g && result.b == bg.b && result.a == bg.a, "colour byrefs");
    const Vector3 world{1, -1, 2};
    Vector3 pixel{};
    project(self, &world, 2, &pixel);
    expect_near(pixel.x, 300, 1e-4, "explicit aspect screen x");
    expect_near(pixel.y, 50, 1e-4, "bottom-left screen y");
    expect_eq(pixel.z, 2, "camera depth");
    reset(self);
    expect(aspect(self) == 2, "reset restores target aspect");
    project(self, &world, 2, &pixel);
    expect_near(pixel.x, 250, 1e-4, "projection follows reset aspect");
}

void light_properties() {
    using Get = float (*)(Il2CppObject*);
    using Set = void (*)(Il2CppObject*, float);
    using GetEnum = int32_t (*)(Il2CppObject*);
    using SetEnum = void (*)(Il2CppObject*, int32_t);
    auto type = test_icall<GetEnum>("UnityEngine.Light::get_type()");
    auto set_type = test_icall<SetEnum>("UnityEngine.Light::set_type(UnityEngine.LightType)");
    auto intensity = test_icall<Get>("UnityEngine.Light::get_intensity()");
    auto set_intensity = test_icall<Set>("UnityEngine.Light::set_intensity(System.Single)");
    auto range = test_icall<Get>("UnityEngine.Light::get_range()");
    auto set_range = test_icall<Set>("UnityEngine.Light::set_range(System.Single)");
    auto spot = test_icall<Get>("UnityEngine.Light::get_spotAngle()");
    auto set_spot = test_icall<Set>("UnityEngine.Light::set_spotAngle(System.Single)");
    auto color = test_icall<void (*)(Il2CppObject*, Color*)>("UnityEngine.Light::get_color_Injected(UnityEngine.Color&)");
    auto set_color = test_icall<void (*)(Il2CppObject*, const Color*)>(
        "UnityEngine.Light::set_color_Injected(UnityEngine.Color&)");
    auto shadows = test_icall<GetEnum>("UnityEngine.Light::get_shadows()");
    auto set_shadows = test_icall<SetEnum>("UnityEngine.Light::set_shadows(UnityEngine.LightShadows)");
    auto strength = test_icall<Get>("UnityEngine.Light::get_shadowStrength()");
    auto set_strength = test_icall<Set>("UnityEngine.Light::set_shadowStrength(System.Single)");
    auto bias = test_icall<Get>("UnityEngine.Light::get_shadowBias()");
    auto set_bias = test_icall<Set>("UnityEngine.Light::set_shadowBias(System.Single)");
    auto normal = test_icall<Get>("UnityEngine.Light::get_shadowNormalBias()");
    auto set_normal = test_icall<Set>("UnityEngine.Light::set_shadowNormalBias(System.Single)");
    auto near_plane = test_icall<Get>("UnityEngine.Light::get_shadowNearPlane()");
    auto set_near = test_icall<Set>("UnityEngine.Light::set_shadowNearPlane(System.Single)");
    auto native_range = test_icall<float (*)(intptr_t)>("UnityEngine.Light::get_range_Injected(System.IntPtr)");
    auto native_intensity = test_icall<void (*)(intptr_t, float)>(
        "UnityEngine.Light::set_intensity_Injected(System.IntPtr,System.Single)");
    if (g_failures) return;

    auto* lamp = new render::Light();
    auto* self = wrap(lamp);
    auto ptr = managed::cached_ptr(self);
    native_intensity(ptr, 2.5f);
    set_range(self, 16);
    expect(intensity(self) == 2.5f && native_range(ptr) == 16, "direct and injected Light calls share state");
    set_intensity(self, 1.5f);
    expect(lamp->intensity == 1.5f && range(self) == 16, "direct intensity writes preserve range");
    set_intensity(self, -1);
    set_range(self, 4);
    expect(intensity(self) == 0 && range(self) == 4 && lamp->range == 4, "clamped intensity and updated range");
    set_type(self, render::Light::Spot);
    set_spot(self, 45);
    expect(type(self) == render::Light::Spot && spot(self) == 45 && lamp->spot_angle == 45, "spot light");
    const Color tint{0.25f, 0.5f, 0.75f, 0.875f};
    Color result{};
    set_color(self, &tint);
    color(self, &result);
    expect(result.r == tint.r && result.g == tint.g && result.b == tint.b && result.a == tint.a,
           "Light colour uses a managed receiver and RGBA by reference");

    set_shadows(self, 2);
    set_strength(self, 0.75f);
    set_bias(self, 0.125f);
    set_normal(self, 0.375f);
    set_near(self, 0.25f);
    expect(shadows(self) == 2 && strength(self) == 0.75f && bias(self) == 0.125f && normal(self) == 0.375f &&
               near_plane(self) == 0.25f && lamp->shadow_bias == 0.125f && lamp->shadow_normal_bias == 0.375f,
           "independent Light shadow settings");
}

void animator() {
    auto hash = test_icall<int32_t (*)(Il2CppString*)>("UnityEngine.Animator::StringToHash(System.String)");
    auto count = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Animator::get_layerCount()");
    auto layer = test_icall<int32_t (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.Animator::GetLayerIndex(System.String)");
    auto set_weight = test_icall<void (*)(Il2CppObject*, int32_t, float)>(
        "UnityEngine.Animator::SetLayerWeight(System.Int32,System.Single)");
    auto weight = test_icall<float (*)(Il2CppObject*, int32_t)>("UnityEngine.Animator::GetLayerWeight(System.Int32)");
    auto name = test_icall<Il2CppString* (*)(Il2CppObject*, int32_t)>("UnityEngine.Animator::GetLayerName(System.Int32)");
    auto controller = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Animator::get_runtimeAnimatorController()");
    auto assign = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.Animator::set_runtimeAnimatorController(UnityEngine.RuntimeAnimatorController)");
    auto set_float = test_icall<void (*)(Il2CppObject*, Il2CppString*, float)>(
        "UnityEngine.Animator::SetFloatString(System.String,System.Single)");
    auto set_int = test_icall<void (*)(Il2CppObject*, Il2CppString*, int32_t)>(
        "UnityEngine.Animator::SetIntegerString(System.String,System.Int32)");
    auto set_bool = test_icall<void (*)(Il2CppObject*, Il2CppString*, bool)>(
        "UnityEngine.Animator::SetBoolString(System.String,System.Boolean)");
    auto trigger = test_icall<void (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.Animator::SetTriggerString(System.String)");
    auto reset = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Animator::ResetTriggerID(System.Int32)");
    auto number = test_icall<float (*)(intptr_t, int32_t)>("UnityEngine.Animator::GetFloatID_Injected(System.IntPtr,System.Int32)");
    auto integer = test_icall<int32_t (*)(Il2CppObject*, int32_t)>("UnityEngine.Animator::GetIntegerID(System.Int32)");
    auto flag = test_icall<bool (*)(Il2CppObject*, int32_t)>("UnityEngine.Animator::GetBoolID(System.Int32)");
    auto behaviour = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppReflectionType*)>(
        "UnityEngine.Animator::GetBehaviour(System.Type)");
    auto handle = test_icall<intptr_t (*)(intptr_t, Il2CppReflectionType*)>(
        "UnityEngine.Animator::GetBehaviour_Injected(System.IntPtr,System.Type)");
    if (g_failures) return;

    auto* a = new Animator();
    player::create_game_object("Actor")->add_component(a);
    auto* self = wrap(a);
    auto* c = new RuntimeAnimatorController();
    auto d = std::make_shared<anim::ControllerData>();
    d->layers.resize(2);
    d->layers[1].name_hash = anim::crc32("Overlay");
    d->names[d->layers[1].name_hash] = "Overlay";
    const auto speed = anim::crc32(u8"Vélocité"), mode = anim::crc32("Mode");
    const auto ready = anim::crc32("Ready"), go = anim::crc32("Go");
    d->parameters = {{speed, anim::kParamFloat}, {mode, anim::kParamInt},
                     {ready, anim::kParamBool}, {go, anim::kParamTrigger}};
    auto* source = new MonoBehaviour();
    wrap(source);
    d->behaviour_ids.push_back(source->instance_id);
    const auto path = anim::crc32("Base.Choice");
    d->behaviour_bindings = {{path, 1, source->instance_id}, {path, 0, source->instance_id}};
    d->state_machines.resize(1);
    auto& sm = d->state_machines.front();
    sm.states.resize(3);
    sm.states[0].full_path_hash = anim::crc32("Base.Start");
    sm.states[1].full_path_hash = anim::crc32("Base.Choice.Default");
    sm.states[2].full_path_hash = anim::crc32("Base.Choice.Alternate");
    anim::Transition enter;
    enter.destination = anim::kSelectorBase;
    enter.can_transition_to_self = false;
    enter.conditions.push_back({anim::kIf, go});
    sm.any_state.push_back(enter);
    sm.selectors.resize(1);
    sm.selectors[0].is_entry = true;
    sm.selectors[0].full_path_hash = path;
    sm.selectors[0].transitions = {{2, {{anim::kEquals, mode, 2}}}, {1, {}}};
    d->finalize();
    c->data = d;
    auto* ov = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    ov->base_controller = c;
    auto* ctrl = wrap(ov);
    expect(count(self) == 0 && !controller(self), "no controller");
    assign(self, ctrl);
    expect(controller(self) == ctrl && count(self) == 2 && layer(self, name(self, 1)) == 1, "override layers and wrapper");
    set_weight(self, 1, 0.75f);
    expect(weight(self, 1) == 0.75f && weight(self, 0) == 1.0f, "only the requested layer changes");
    auto str = il2cpp::il2cpp_string_new;
    expect(uint32_t(hash(str(u8"Vélocité"))) == speed && !hash(nullptr), "managed names use the UTF-16 hash path");
    set_float(self, str(u8"Vélocité"), 2.5f);
    set_int(self, str("Mode"), -3);
    set_bool(self, str("Ready"), true);
    trigger(self, str("Go"));
    expect(number(managed::cached_ptr(self), int32_t(speed)) == 2.5f && integer(self, int32_t(mode)) == -3 &&
               flag(self, int32_t(ready)) && flag(self, int32_t(go)), "direct names and injected IDs share parameters");
    reset(self, int32_t(go));
    expect(!flag(self, int32_t(go)), "reset trigger by ID");

    // The Unity probe exercises creation. Here a pre-existing instance distinguishes a wrapper from a GC handle.
    auto* instance = new MonoBehaviour();
    auto* marker = wrap(instance);
    a->behaviour_instances.emplace_back(source->instance_id, instance->instance_id);
    auto* type = reinterpret_cast<Il2CppReflectionType*>(&object_type);
    expect(behaviour(self, type) == marker && handle(managed::cached_ptr(self), type) == managed::return_object(instance),
           "direct and injected behaviour lookup use their respective ABIs");
    assign(self, wrap(c));
    expect(behaviour(self, type) == marker, "switching to the base controller preserves the behaviour");
    // A submachine callback sets the parameter that selects its initial state. The
    // Any State self-transition check previews the destination without invoking it.
    static int calls, enter_method;
    static Animator* owner;
    static Il2CppObject* receiver;
    owner = a;
    receiver = marker;
    calls = 0;
    auto old_method = il2cpp::il2cpp_class_get_method_from_name;
    auto old_instance = il2cpp::il2cpp_method_is_instance;
    auto old_count = il2cpp::il2cpp_method_get_param_count;
    auto old_param = il2cpp::il2cpp_method_get_param;
    auto old_byref = il2cpp::il2cpp_type_is_byref;
    auto old_class = il2cpp::il2cpp_class_from_type;
    auto old_type = il2cpp::il2cpp_type_get_type;
    auto old_invoke = il2cpp::il2cpp_runtime_invoke;
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass*, const char* key, int argc) -> const MethodInfo* {
        return !std::strcmp(key, "OnStateMachineEnter") && argc == 2
                   ? reinterpret_cast<const MethodInfo*>(&enter_method) : nullptr;
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) { return true; };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo*) { return 2u; };
    il2cpp::il2cpp_method_get_param = [](const MethodInfo*, uint32_t i) {
        return reinterpret_cast<const Il2CppType*>(i ? &enter_method : &object_type);
    };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType*) { return false; };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType*) { return klass(object_type); };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType*) { return int(IL2CPP_TYPE_I4); };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args, Il2CppException** exc) -> Il2CppObject* {
        *exc = nullptr;
        if (m != reinterpret_cast<const MethodInfo*>(&enter_method)) return nullptr;
        ++calls;
        expect(obj == receiver && args[0] == managed::wrapper_of(owner) &&
                   *static_cast<uint32_t*>(args[1]) == anim::crc32("Base.Choice"), "machine callback instance and arguments");
        if (calls == 1) {
            anim::set_int(owner, int32_t(anim::crc32("Mode")), 2);
            anim::set_layer_weight(owner, 1, 1);
        } else {
            anim::set_controller(owner, nullptr);
        }
        return nullptr;
    };
    anim::set_layer_weight(a, 1, 0);
    anim::update_one(a, 0.01f);
    expect(calls == 0, "no callback before entry");
    trigger(self, str("Go"));
    anim::update_one(a, 0.01f);
    anim::StateInfo state{};
    expect(calls == 1 && anim::state_info(a, 0, false, &state) &&
               state.full_path_hash == int32_t(sm.states[2].full_path_hash), "one callback before entry conditions");
    const auto& pose = a->runtime->multi_pose;
    expect(pose.valid && pose.layer_weights.size() == 2 && pose.layer_weights[1] == 1,
           "an upper layer enabled on entry contributes in the same evaluation");
    anim::play(a, int32_t(sm.states[0].full_path_hash), 0, 0, false);
    trigger(self, str("Go"));
    anim::update_one(a, 0.01f);
    expect(calls == 2 && !a->controller, "controller removal during machine entry cancels the transition");
    il2cpp::il2cpp_class_get_method_from_name = old_method;
    il2cpp::il2cpp_method_is_instance = old_instance;
    il2cpp::il2cpp_method_get_param_count = old_count;
    il2cpp::il2cpp_method_get_param = old_param;
    il2cpp::il2cpp_type_is_byref = old_byref;
    il2cpp::il2cpp_class_from_type = old_class;
    il2cpp::il2cpp_type_get_type = old_type;
    il2cpp::il2cpp_runtime_invoke = old_invoke;
    assign(self, nullptr);
    expect(!behaviour(self, type) && !managed::cached_ptr(marker) && !source->destroyed, "only owned instances retire");
}

void scene_bindings() {
    auto batched = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Renderer::get_isPartOfStaticBatch()");
    auto get = test_icall<float (*)(Il2CppObject*)>("UnityEngine.ParticleSystemRenderer::get_velocityScale()");
    auto set = test_icall<void (*)(Il2CppObject*, float)>(
        "UnityEngine.ParticleSystemRenderer::set_velocityScale(System.Single)");
    auto injected = test_icall<float (*)(intptr_t)>(
        "UnityEngine.ParticleSystemRenderer::get_velocityScale_Injected(System.IntPtr)");
    auto load_all = test_icall<Il2CppArray* (*)(Il2CppString*, Il2CppReflectionType*)>(
        "UnityEngine.ResourcesAPIInternal::LoadAll(System.String,System.Type)");
    auto legacy_all = test_icall<decltype(load_all)>("UnityEngine.Resources::LoadAll(System.String,System.Type)");
    auto load = test_icall<Il2CppObject* (*)(Il2CppString*, Il2CppReflectionType*)>(
        "UnityEngine.Resources::Load(System.String,System.Type)");
    auto unload = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Resources::UnloadAsset(UnityEngine.Object)");
    using Find = Il2CppArray* (*)(Il2CppReflectionType*);
    auto all = test_icall<Find>("UnityEngine.Resources::FindObjectsOfTypeAll(System.Type)");
    auto active = test_icall<Find>("UnityEngine.Object::FindObjectsOfType(System.Type)");
    if (g_failures) return;

    auto* mesh = new render::MeshRenderer();
    auto* renderer = wrap(mesh);
    mesh->batch_root_id = 42;
    expect(!batched(renderer), "a batch root alone does not make a renderer batched");
    mesh->batch_count = 2;
    expect(batched(renderer), "a nonempty static batch is visible through the managed receiver");

    auto* psr = new particles::ParticleSystemRenderer();
    auto* self = wrap(psr);
    psr->velocity_scale = 0.75f;
    expect(!batched(self) && get(self) == 0.75f, "particle renderer reads its authored velocity scale");
    set(self, 2.25f);
    expect(get(self) == 2.25f && injected(managed::cached_ptr(self)) == 2.25f,
           "both velocity scale bindings read the same updated value");

    // Even a miss with a more specific type returns a managed UnityEngine.Object[].
    managed::classes.object = klass(object_type);
    static int empty_array;
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem, uintptr_t n) -> Il2CppArray* {
        expect(elem == klass(object_type) && n == 0, "LoadAll allocates an empty Object array");
        return reinterpret_cast<Il2CppArray*>(&empty_array);
    };
    auto* type = reinterpret_cast<Il2CppReflectionType*>(&camera_type);
    expect(load_all(il2cpp::il2cpp_string_new(u8"Missing/Caméra"), type) == reinterpret_cast<Il2CppArray*>(&empty_array),
           "LoadAll returns the managed array directly");
    auto* missing = il2cpp::il2cpp_string_new("Missing/Asset");
    expect(!load(missing, type) && legacy_all(missing, type) == reinterpret_cast<Il2CppArray*>(&empty_array),
           "2019 resource misses return null for a single object and an empty managed array for LoadAll");
    unload(wrap(new render::Texture2D()));

    static int script_type;
    auto* script = reinterpret_cast<Il2CppReflectionType*>(&script_type);
    auto* on = new MonoBehaviour();
    auto* off = new MonoBehaviour();
    player::create_game_object("Active")->add_component(on);
    auto* disabled = player::create_game_object("Inactive");
    disabled->set_active_self(false);
    disabled->add_component(off);
    auto* first = wrap(on, script_type);
    auto* second = wrap(off, script_type);
    static std::vector<Il2CppObject*> results;
    auto previous = il2cpp::il2cpp_array_new;
    il2cpp::il2cpp_array_new = [](Il2CppClass*, uintptr_t n) {
        results.assign(n, nullptr);
        return reinterpret_cast<Il2CppArray*>(results.data());
    };
    expect(all(script) && results.size() == 2 && results[0] == first && results[1] == second,
           "Resources.FindObjectsOfTypeAll includes inactive objects");
    expect(active(script) && results.size() == 1 && results[0] == first,
           "2019 Object.FindObjectsOfType excludes inactive objects");
    il2cpp::il2cpp_array_new = previous;
}

void hide_flags() {
    auto get = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Object::get_hideFlags()");
    auto set = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Object::set_hideFlags(UnityEngine.HideFlags)");
    auto unload = test_icall<Il2CppObject* (*)()>("UnityEngine.Resources::UnloadUnusedAssets()");
    auto done = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AsyncOperation::get_isDone()");
    if (g_failures) return;

    auto sweep = [&] {
        auto* op = unload();
        auto* wrapper = reinterpret_cast<Wrapper*>(op);
        expect(wrapper && wrapper->klass == klass(async_type) && wrapper->operation && done(op),
               "UnloadUnusedAssets returns a completed AsyncOperation");
        if (wrapper) player::async_op_destroy(wrapper->operation);
    };
    auto* mesh = new render::Mesh();
    const auto id = mesh->instance_id;
    auto* self = wrap(mesh);
    expect(get(self) == 0, "new mesh has no hide flags");
    set(self, 61);  // HideAndDontSave
    expect(get(self) == 61 && mesh->hide_flags == 61, "direct flags reach the native mesh");
    managed::release_wrapper(mesh);  // Drop the mock managed root before each sweep.
    set(self, 0);
    expect(get(self) == 0 && mesh->hide_flags == 61, "detached wrapper cannot change hide flags");
    sweep();
    expect(find_object(id) == mesh, "HideAndDontSave keeps an otherwise unused mesh");
    if (!find_object(id)) return;
    self = wrap(mesh);
    set(self, get(self) & ~32);  // DontUnloadUnusedAsset
    expect(get(self) == 29, "clearing DontUnloadUnusedAsset preserves the other flags");
    managed::release_wrapper(mesh);
    sweep();
    expect(!find_object(id), "remaining hide flags do not root an unused mesh");
}

void resource_request() {
    auto load = test_icall<Il2CppObject* (*)(Il2CppString*, Il2CppReflectionType*)>(
        "UnityEngine.ResourcesAPIInternal::LoadAsyncInternal(System.String,System.Type)");
    auto legacy = test_icall<decltype(load)>("UnityEngine.Resources::LoadAsyncInternal(System.String,System.Type)");
    auto done = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AsyncOperation::get_isDone()");
    if (g_failures) return;

    // No assets open. Even a miss must keep the wrapper alive until the completion pass.
    player::tick_async_scene_ops("drain previous operations");
    const int before = handles;
    auto* request = load(nullptr, nullptr);
    auto* wrapper = reinterpret_cast<Wrapper*>(request);
    expect(wrapper && wrapper->klass == klass(request_type), "LoadAsync returns a ResourceRequest");
    if (!wrapper) return;
    auto id = wrapper->operation;
    player::async_op_set_priority(id, 7);
    expect(id && player::async_op_get_priority(id) == 7 && !done(request), "request starts pending");
    expect(handles == before + 2, "pending request has a weak and a strong handle");
    player::tick_async_scene_ops("startup", true);
    expect(done(request) && player::async_op_progress(id) == 1, "boot requests complete before Start");
    expect(handles == before + 1, "completion releases the strong handle");
    player::async_op_destroy(id);
    player::tick_async_scene_ops("frame 0");
    expect(handles == before, "destroy releases the remaining handle on the player thread");
    expect(player::async_op_get_priority(id) == 0, "operation can be released");

    auto* abandoned = reinterpret_cast<Wrapper*>(legacy(nullptr, nullptr));
    expect(abandoned && abandoned->operation, "a second request owns its own operation");
    if (!abandoned) return;
    player::async_op_destroy(abandoned->operation);
    player::tick_async_scene_ops("frame 1");
    expect(handles == before, "a request destroyed while pending releases both handles exactly once");
}

void screen_and_mask_bindings() {
    using Obj = Il2CppObject*;
    auto safe_area = test_icall<void (*)(Rect*)>("UnityEngine.Screen::get_safeArea_Injected(UnityEngine.Rect&)");
    auto get = test_icall<int32_t (*)(Obj)>("UnityEngine.SpriteRenderer::get_maskInteraction()");
    auto set = test_icall<void (*)(Obj, int32_t)>(
        "UnityEngine.SpriteRenderer::set_maskInteraction(UnityEngine.SpriteMaskInteraction)");
    auto sprite = test_icall<void (*)(Obj, Obj)>("UnityEngine.SpriteMask::set_sprite(UnityEngine.Sprite)");
    auto front = test_icall<void (*)(Obj, int32_t)>("UnityEngine.SpriteMask::set_frontSortingOrder(System.Int32)");
    auto back = test_icall<void (*)(Obj, int32_t)>("UnityEngine.SpriteMask::set_backSortingOrder(System.Int32)");
    auto custom = test_icall<void (*)(Obj, bool)>("UnityEngine.SpriteMask::set_isCustomRangeActive(System.Boolean)");
    if (g_failures) return;

    const int w = player::state.screen_width, h = player::state.screen_height;
    player::state.screen_width = 801;
    player::state.screen_height = 603;
    Rect area{-1, -1, -1, -1};
    safe_area(&area);
    expect(area.x == 0 && area.y == 0 && area.width == 801 && area.height == 603, "safe area spans the player window");
    player::state.screen_width = w;
    player::state.screen_height = h;
    safe_area(&area);
    expect(area.width == w && area.height == h, "safe area follows resolution changes");

    auto* renderer = wrap(new render::SpriteRenderer());
    set(renderer, 2);
    expect(get(renderer) == 2, "sprite mask interaction round trips");
    auto* mask = new render::SpriteMask();
    auto* self = wrap(mask);
    auto* asset = new render::Sprite();
    sprite(self, wrap(asset));
    front(self, 8);
    back(self, -3);
    custom(self, true);
    expect(mask->sprite == asset && mask->front_sorting_order == 8 && mask->back_sorting_order == -3 &&
               mask->is_custom_range_active, "sprite mask receives its sprite and custom range");
    sprite(self, nullptr);
    expect(!mask->sprite, "sprite mask clears its sprite");
}

void sprite_override_geometry() {
    auto override_injected =
        test_icall<void (*)(intptr_t, managed::ManagedSpanWrapper*, managed::ManagedSpanWrapper*)>(
            "UnityEngine.Sprite::OverrideGeometry_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.Bindings.ManagedSpanWrapper&)");
    auto override_direct = test_icall<void (*)(Il2CppObject*, Il2CppArray*, Il2CppArray*)>(
        "UnityEngine.Sprite::OverrideGeometry(UnityEngine.Vector2[],System.UInt16[])");
    if (g_failures) return;

    auto* tex = new render::Texture2D();
    tex->width = 512;
    tex->height = 256;
    auto* sp = new render::Sprite();
    sp->texture = tex;
    sp->rect = {64.0f, 32.0f, 128.0f, 64.0f};
    sp->pixels_per_unit = 64.0f;
    sp->pivot_norm = {0.5f, 0.5f};
    sp->build_fallback_quad();
    auto* wrapper = wrap(sp);
    const intptr_t handle = managed::cached_ptr(wrapper);

    Vector2 v_inj[3] = {{0.0f, 0.0f}, {0.0f, 64.0f}, {128.0f, 64.0f}};
    uint16_t t_inj[3] = {0, 1, 2};
    managed::ManagedSpanWrapper v_span{v_inj, 3};
    managed::ManagedSpanWrapper t_span{t_inj, 3};
    override_injected(handle, &v_span, &t_span);
    expect(sp->positions.size() == 3 && sp->indices.size() == 3 &&
               sp->positions[0].x == -1.0f && sp->positions[0].y == -0.5f &&
               sp->positions[2].x == 1.0f && sp->positions[2].y == 0.5f,
           "OverrideGeometry_Injected updates sprite vertices and triangles");

    // Negative span lengths (either vertices or triangles) are rejected without mutating existing geometry.
    const std::vector<Vector3> saved_pos = sp->positions;
    const std::vector<Vector2> saved_uv = sp->uvs;
    const std::vector<uint16_t> saved_idx = sp->indices;
    managed::ManagedSpanWrapper bad_v_span{v_inj, -1};
    managed::ManagedSpanWrapper bad_t_span{t_inj, -1};
    override_injected(handle, &bad_v_span, &t_span);
    override_injected(handle, &v_span, &bad_t_span);
    expect(sp->positions.size() == saved_pos.size() && sp->uvs.size() == saved_uv.size() &&
               sp->indices.size() == saved_idx.size() &&
               std::memcmp(sp->positions.data(), saved_pos.data(), saved_pos.size() * sizeof(Vector3)) == 0 &&
               std::memcmp(sp->uvs.data(), saved_uv.data(), saved_uv.size() * sizeof(Vector2)) == 0 &&
               std::memcmp(sp->indices.data(), saved_idx.data(), saved_idx.size() * sizeof(uint16_t)) == 0,
           "OverrideGeometry_Injected ignores negative vertex or triangle span lengths");

    // Direct Unity 2020 binding accepts managed Vector2[] and UInt16[].
    struct MockVec2Array {
        uint32_t len;
        Vector2 data[4];
    } v_arr{4, {{0.0f, 0.0f}, {0.0f, 64.0f}, {128.0f, 64.0f}, {128.0f, 0.0f}}};
    struct MockU16Array {
        uint32_t len;
        uint16_t data[6];
    } t_arr{6, {0, 1, 2, 0, 2, 3}};
    auto prev_len = il2cpp::il2cpp_array_length;
    auto prev_data = il2cpp::il2cpp_array_data_ptr;
    il2cpp::il2cpp_array_length = [](Il2CppArray* arr) -> uint32_t {
        return *reinterpret_cast<const uint32_t*>(arr);
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* arr) -> void* {
        return reinterpret_cast<uint8_t*>(arr) + sizeof(uint32_t);
    };
    override_direct(wrapper, reinterpret_cast<Il2CppArray*>(&v_arr), reinterpret_cast<Il2CppArray*>(&t_arr));
    il2cpp::il2cpp_array_length = prev_len;
    il2cpp::il2cpp_array_data_ptr = prev_data;
    expect(sp->positions.size() == 4 && sp->indices.size() == 6 &&
               sp->uvs[0].x == 64.0f / 512.0f && sp->uvs[2].y == 96.0f / 256.0f,
           "OverrideGeometry direct binding updates vertices, UVs and indices");
}

void transform_detach_and_gl() {
    auto detach_inj = test_icall<void (*)(intptr_t)>("UnityEngine.Transform::DetachChildren_Injected(System.IntPtr)");
    auto detach_dir = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Transform::DetachChildren()");
    auto gl_ortho = test_icall<void (*)()>("UnityEngine.GL::LoadOrtho()");
    auto gl_ident = test_icall<void (*)()>("UnityEngine.GL::LoadIdentity()");
    auto gl_v3 = test_icall<void (*)(float, float, float)>(
        "UnityEngine.GL::Vertex3(System.Single,System.Single,System.Single)");
    auto gl_tc3 = test_icall<void (*)(float, float, float)>(
        "UnityEngine.GL::TexCoord3(System.Single,System.Single,System.Single)");
    auto gl_col = test_icall<void (*)(float, float, float, float)>(
        "UnityEngine.GL::ImmediateColor(System.Single,System.Single,System.Single,System.Single)");
    if (g_failures) return;

    // DetachChildren unparents all direct children while preserving their world positions.
    auto* parent = player::create_game_object("Parent");
    auto* c0 = player::create_game_object("Child0");
    auto* c1 = player::create_game_object("Child1");
    auto* grand = player::create_game_object("Grandchild");
    parent->transform()->set_local_position({10.0f, 2.0f, 0.0f});
    player::set_parent(c0->transform(), parent->transform(), false);
    player::set_parent(c1->transform(), parent->transform(), false);
    player::set_parent(grand->transform(), c0->transform(), false);
    c0->transform()->set_local_position({3.0f, -1.0f, 0.0f});
    c1->transform()->set_local_position({-2.0f, 4.0f, 0.0f});
    detach_inj(intptr_t(parent->transform()));
    expect(parent->transform()->children.empty() && !c0->transform()->parent && !c1->transform()->parent &&
               grand->transform()->parent == c0->transform(),
           "DetachChildren_Injected unparents direct children and leaves grandchildren attached");
    const Vector3 p0 = c0->transform()->position();
    const Vector3 p1 = c1->transform()->position();
    expect(std::fabs(p0.x - 13.0f) < 1e-4f && std::fabs(p0.y - 1.0f) < 1e-4f &&
               std::fabs(p1.x - 8.0f) < 1e-4f && std::fabs(p1.y - 6.0f) < 1e-4f,
           "DetachChildren preserves child world positions");

    // Direct Unity 2020 DetachChildren overload.
    player::set_parent(c1->transform(), parent->transform(), false);
    detach_dir(wrap(parent->transform()));
    expect(parent->transform()->children.empty() && !c1->transform()->parent, "DetachChildren direct unparents child");

    // Callback mutation during DetachChildren: an OnEnable callback on the first child reparents
    // one sibling onto another parent and retires a second sibling; DetachChildren must skip both
    // and still unparent remaining direct children cleanly.
    {
        static int on_enable_type = 0;
        static int on_enable_method = 0;
        static GameObject* s_reparent_target = nullptr;
        static GameObject* s_sibling_move = nullptr;
        static GameObject* s_sibling_kill = nullptr;
        static int s_callback_calls = 0;

        auto* inactive_parent = player::create_game_object("InactiveParent");
        inactive_parent->set_active_self(false);
        auto* other_parent = player::create_game_object("OtherParent");
        auto* k0 = player::create_game_object("MutChild0");
        auto* k1 = player::create_game_object("MutChild1");
        auto* k2 = player::create_game_object("MutChild2");
        auto* k3 = player::create_game_object("MutChild3");
        player::set_parent(k0->transform(), inactive_parent->transform(), false);
        player::set_parent(k1->transform(), inactive_parent->transform(), false);
        player::set_parent(k2->transform(), inactive_parent->transform(), false);
        player::set_parent(k3->transform(), inactive_parent->transform(), false);

        auto* mb = new MonoBehaviour();
        mb->enabled = true;
        k0->add_component(mb);
        wrap(mb, on_enable_type);

        s_reparent_target = other_parent;
        s_sibling_move = k1;
        s_sibling_kill = k2;
        s_callback_calls = 0;
        auto prev_gc_get = il2cpp::il2cpp_gchandle_get_target;
        auto prev_decl = il2cpp::il2cpp_class_get_declaring_type;
        auto prev_get_name = il2cpp::il2cpp_class_get_name;
        auto prev_get_ns = il2cpp::il2cpp_class_get_namespace;
        auto prev_get_methods = il2cpp::il2cpp_class_get_methods;
        auto prev_method_name = il2cpp::il2cpp_method_get_name;
        auto prev_method_argc = il2cpp::il2cpp_method_get_param_count;
        auto prev_method_inst = il2cpp::il2cpp_method_is_instance;
        auto prev_method_flags = il2cpp::il2cpp_method_get_flags;
        auto prev_get_method = il2cpp::il2cpp_class_get_method_from_name;
        auto prev_get_parent = il2cpp::il2cpp_class_get_parent;
        auto prev_invoke = il2cpp::il2cpp_runtime_invoke;
        il2cpp::il2cpp_gchandle_get_target = [](void* h) -> Il2CppObject* {
            return h ? *static_cast<Il2CppObject**>(h) : nullptr;
        };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "Mutator"; };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) { return ""; };
        il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
            if (k == klass(on_enable_type) && !*iter) {
                *iter = &on_enable_method;
                return reinterpret_cast<const MethodInfo*>(&on_enable_method);
            }
            return nullptr;
        };
        il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) {
            return m == reinterpret_cast<const MethodInfo*>(&on_enable_method) ? "OnEnable" : "";
        };
        il2cpp::il2cpp_method_get_param_count = [](const MethodInfo*) -> uint32_t { return 0; };
        il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
        il2cpp::il2cpp_method_get_flags = [](const MethodInfo*, uint32_t*) -> uint32_t { return 0; };
        il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int args) -> const MethodInfo* {
            if (k == klass(on_enable_type) && name && !std::strcmp(name, "OnEnable") && args == 0)
                return reinterpret_cast<const MethodInfo*>(&on_enable_method);
            return nullptr;
        };
        il2cpp::il2cpp_class_get_parent = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void*, void**, Il2CppException** exc) -> Il2CppObject* {
            if (exc) *exc = nullptr;
            if (m == reinterpret_cast<const MethodInfo*>(&on_enable_method)) {
                s_callback_calls++;
                player::set_parent(s_sibling_move->transform(), s_reparent_target->transform(), false);
                player::destroy_immediate(s_sibling_kill);
            }
            return nullptr;
        };
        detach_inj(intptr_t(inactive_parent->transform()));
        il2cpp::il2cpp_runtime_invoke = prev_invoke;
        il2cpp::il2cpp_class_get_parent = prev_get_parent;
        il2cpp::il2cpp_class_get_method_from_name = prev_get_method;
        il2cpp::il2cpp_method_get_flags = prev_method_flags;
        il2cpp::il2cpp_method_is_instance = prev_method_inst;
        il2cpp::il2cpp_method_get_param_count = prev_method_argc;
        il2cpp::il2cpp_method_get_name = prev_method_name;
        il2cpp::il2cpp_class_get_methods = prev_get_methods;
        il2cpp::il2cpp_class_get_namespace = prev_get_ns;
        il2cpp::il2cpp_class_get_name = prev_get_name;
        il2cpp::il2cpp_class_get_declaring_type = prev_decl;
        il2cpp::il2cpp_gchandle_get_target = prev_gc_get;

        expect(s_callback_calls == 1, "DetachChildren triggers OnEnable when child leaves inactive parent");
        expect(!k0->transform()->parent && !k3->transform()->parent,
               "DetachChildren unparents first and remaining direct children");
        expect(k1->transform()->parent == other_parent->transform(),
               "DetachChildren does not unparent a sibling reparented during callback");
        expect(inactive_parent->transform()->children.empty(),
               "DetachChildren leaves parent with no remaining children");
    }

    // GL immediate icalls are registered and safe to call.
    gl_ortho();
    gl_ident();
    gl_col(1.0f, 0.5f, 0.25f, 1.0f);
    gl_tc3(0.0f, 1.0f, 0.0f);
    gl_v3(0.0f, 0.0f, 0.1f);
}

void unity2020_direct_sweep() {
    // 1. TrailRenderer widthMultiplier and AnimationClip.length.
    {
        auto get_wm = test_icall<float (*)(Il2CppObject*)>("UnityEngine.TrailRenderer::get_widthMultiplier()");
        auto set_wm = test_icall<void (*)(Il2CppObject*, float)>(
            "UnityEngine.TrailRenderer::set_widthMultiplier(System.Single)");
        auto clip_len = test_icall<float (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_length()");
        if (!get_wm || !set_wm || !clip_len) return;
        auto* tr = new render::TrailRenderer();
        auto* tr_w = wrap(tr);
        set_wm(tr_w, 2.75f);
        expect(get_wm(tr_w) == 2.75f && tr->width_multiplier == 2.75f, "TrailRenderer direct widthMultiplier");
        auto* clip = new AnimationClip();
        clip->length = 3.5f;
        expect(clip_len(wrap(clip)) == 3.5f, "AnimationClip direct length");
    }

    // 2. Camera Unity 2020 direct sweep.
    {
        auto get_all = test_icall<int32_t (*)(Il2CppArray*)>(
            "UnityEngine.Camera::GetAllCamerasImpl(UnityEngine.Camera[])");
        auto render_cam = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Camera::Render()");
        auto get_cf = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_clearFlags()");
        auto set_cf = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.Camera::set_clearFlags(UnityEngine.CameraClearFlags)");
        auto get_dtm = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_depthTextureMode()");
        auto set_dtm = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.Camera::set_depthTextureMode(UnityEngine.DepthTextureMode)");
        auto get_ortho = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Camera::get_orthographic()");
        auto set_ortho = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Camera::set_orthographic(System.Boolean)");
        auto get_osize = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Camera::get_orthographicSize()");
        auto set_osize = test_icall<void (*)(Il2CppObject*, float)>(
            "UnityEngine.Camera::set_orthographicSize(System.Single)");
        auto get_pw = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_pixelWidth()");
        auto scaled_w = test_icall<decltype(get_pw)>("UnityEngine.Camera::get_scaledPixelWidth()");
        auto scaled_h = test_icall<decltype(get_pw)>("UnityEngine.Camera::get_scaledPixelHeight()");
        auto get_ph = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_pixelHeight()");
        auto get_pr = test_icall<void (*)(Il2CppObject*, Rect*)>(
            "UnityEngine.Camera::get_pixelRect_Injected(UnityEngine.Rect&)");
        auto get_td = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Camera::get_targetDisplay()");
        auto get_proj = test_icall<void (*)(Il2CppObject*, render::Matrix4*)>(
            "UnityEngine.Camera::get_projectionMatrix_Injected(UnityEngine.Matrix4x4&)");
        auto get_w2c = test_icall<void (*)(Il2CppObject*, render::Matrix4*)>(
            "UnityEngine.Camera::get_worldToCameraMatrix_Injected(UnityEngine.Matrix4x4&)");
        struct Ray {
            Vector3 origin, direction;
        };
        auto sp_ray = test_icall<void (*)(Il2CppObject*, const Vector2*, int32_t, Ray*)>(
            "UnityEngine.Camera::ScreenPointToRay_Injected(UnityEngine.Vector2&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Ray&)");
        auto s2v = test_icall<void (*)(Il2CppObject*, const Vector3*, Vector3*)>(
            "UnityEngine.Camera::ScreenToViewportPoint_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&)");
        auto s2w = test_icall<void (*)(Il2CppObject*, const Vector3*, int32_t, Vector3*)>(
            "UnityEngine.Camera::ScreenToWorldPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)");
        auto v2w = test_icall<void (*)(Il2CppObject*, const Vector3*, int32_t, Vector3*)>(
            "UnityEngine.Camera::ViewportToWorldPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)");
        auto w2v = test_icall<void (*)(Il2CppObject*, const Vector3*, int32_t, Vector3*)>(
            "UnityEngine.Camera::WorldToViewportPoint_Injected(UnityEngine.Vector3&,UnityEngine.Camera/MonoOrStereoscopicEye,UnityEngine.Vector3&)");
        if (!get_all || !render_cam || !get_cf || !set_cf || !get_dtm || !set_dtm || !get_ortho || !set_ortho ||
            !get_osize || !set_osize || !get_pw || !get_ph || !get_pr || !get_td || !get_proj || !get_w2c ||
            !sp_ray || !s2v || !s2w || !v2w || !w2v)
            return;

        auto* go = player::create_game_object("SweepCam");
        auto* c = new Camera();
        go->add_component(c);
        auto* rt = new render::RenderTexture();
        rt->width = 320;
        rt->height = 160;
        c->target_texture = rt;
        auto* cw = wrap(c, camera_type);

        set_cf(cw, 2);
        set_dtm(cw, 5);
        set_ortho(cw, true);
        set_osize(cw, 4.0f);
        Rect pr{};
        get_pr(cw, &pr);
        expect(scaled_w && scaled_h && scaled_w(cw) == 320 && scaled_h(cw) == 160,
               "scaled camera dimensions use the render target");
        expect(get_cf(cw) == 2 && get_dtm(cw) == 5 && get_ortho(cw) && get_osize(cw) == 4.0f &&
                   get_pw(cw) == 320 && get_ph(cw) == 160 && pr.width == 320 && pr.height == 160 &&
                   get_td(cw) == 0,
               "Camera direct properties and pixel dimensions");

        render::Matrix4 proj{}, w2c{};
        get_proj(cw, &proj);
        get_w2c(cw, &w2c);
        expect(std::fabs(proj.at(1, 1) - 0.25f) < 1e-4f && std::fabs(w2c.at(2, 2) + 1.0f) < 1e-4f,
               "Camera direct projection and worldToCamera matrices");

        const Vector3 screen_pt{160.0f, 80.0f, 5.0f};
        Vector3 vp{}, world_s{}, world_v{}, back_vp{};
        s2v(cw, &screen_pt, &vp);
        expect_near(vp.x, 0.5f, 1e-5f, "ScreenToViewportPoint x");
        expect_near(vp.y, 0.5f, 1e-5f, "ScreenToViewportPoint y");
        s2w(cw, &screen_pt, 2, &world_s);
        v2w(cw, &vp, 2, &world_v);
        w2v(cw, &world_s, 2, &back_vp);
        expect_near(world_s.x, world_v.x, 1e-4f, "ScreenToWorldPoint matches ViewportToWorldPoint");
        expect_near(back_vp.x, 0.5f, 1e-4f, "WorldToViewportPoint round-trips screen center");

        const Vector2 center_px{160.0f, 80.0f};
        Ray ray{};
        sp_ray(cw, &center_px, 2, &ray);
        expect_near(ray.direction.z, 1.0f, 1e-4f, "ScreenPointToRay forward direction");

        // GetAllCamerasImpl populates a managed Camera[] buffer.
        struct MockObjArray {
            uint32_t len;
            Il2CppObject* items[8];
        } cam_arr{8, {}};
        auto prev_len = il2cpp::il2cpp_array_length;
        auto prev_data = il2cpp::il2cpp_array_data_ptr;
        il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<MockObjArray*>(a)->len; };
        il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
            return reinterpret_cast<MockObjArray*>(a)->items;
        };
        const int32_t count = get_all(reinterpret_cast<Il2CppArray*>(&cam_arr));
        il2cpp::il2cpp_array_length = prev_len;
        il2cpp::il2cpp_array_data_ptr = prev_data;
        bool found_self = false;
        for (int32_t i = 0; i < count; ++i)
            if (cam_arr.items[i] == cw) found_self = true;
        expect(count > 0 && found_self, "GetAllCamerasImpl returns managed camera wrappers");
        render_cam(cw);  // safe no-op without device
    }

    // 3. Core, Object.ToString, TextAsset, SystemInfo.GetOperatingSystem, Transform, GameObject.active.
    {
        auto to_str = test_icall<Il2CppString* (*)(Il2CppObject*)>("UnityEngine.Object::ToString(UnityEngine.Object)");
        auto go_get_active = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.GameObject::get_active()");
        auto go_set_active = test_icall<void (*)(Il2CppObject*, bool)>(
            "UnityEngine.GameObject::set_active(System.Boolean)");
        auto is_child_of = test_icall<bool (*)(Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.Transform::IsChildOf(UnityEngine.Transform)");
        auto first_sib = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Transform::SetAsFirstSibling()");
        auto get_changed = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Transform::get_hasChanged()");
        auto set_changed = test_icall<void (*)(Il2CppObject*, bool)>(
            "UnityEngine.Transform::set_hasChanged(System.Boolean)");
        auto create_so = test_icall<Il2CppObject* (*)(Il2CppReflectionType*, bool)>(
            "UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType(System.Type,System.Boolean)");
        auto create_ta = test_icall<void (*)(Il2CppObject*, Il2CppString*)>(
            "UnityEngine.TextAsset::Internal_CreateInstance(UnityEngine.TextAsset,System.String)");
        auto get_os = test_icall<Il2CppString* (*)()>("UnityEngine.SystemInfo::GetOperatingSystem()");
        auto log_exc = test_icall<void (*)(Il2CppException*, Il2CppObject*)>(
            "UnityEngine.DebugLogHandler::Internal_LogException(System.Exception,UnityEngine.Object)");
        if (!to_str || !go_get_active || !go_set_active || !is_child_of || !first_sib || !get_changed ||
            !set_changed || !create_so || !create_ta || !get_os || !log_exc)
            return;

        auto* parent = player::create_game_object("P");
        auto* a = player::create_game_object("A");
        auto* b = player::create_game_object("B");
        player::set_parent(a->transform(), parent->transform(), false);
        player::set_parent(b->transform(), parent->transform(), false);
        auto* pw = wrap(parent->transform());
        auto* bw = wrap(b->transform());
        expect(is_child_of(bw, pw) && !is_child_of(pw, bw), "Transform direct IsChildOf");
        first_sib(bw);
        expect(parent->transform()->children[0] == b->transform(), "Transform direct SetAsFirstSibling");
        set_changed(bw, false);
        expect(!get_changed(bw), "Transform direct hasChanged cleared");
        set_changed(bw, true);
        expect(get_changed(bw), "Transform direct hasChanged set");

        auto* gow = wrap(a);
        go_set_active(gow, false);
        expect(!go_get_active(gow), "GameObject direct set_active(false)");
        go_set_active(gow, true);
        expect(go_get_active(gow), "GameObject direct set_active(true)");

        auto prev_name = il2cpp::il2cpp_class_get_name;
        auto prev_ns = il2cpp::il2cpp_class_get_namespace;
        auto prev_decl = il2cpp::il2cpp_class_get_declaring_type;
        il2cpp::il2cpp_class_get_name = [](Il2CppClass*) { return "GameObject"; };
        il2cpp::il2cpp_class_get_namespace = [](Il2CppClass*) { return "UnityEngine"; };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
        Il2CppString* s = to_str(gow);
        expect(s && managed::to_utf8(s) == "A (UnityEngine.GameObject)", "Object.ToString direct formats name and type");
        il2cpp::il2cpp_class_get_name = prev_name;
        il2cpp::il2cpp_class_get_namespace = prev_ns;
        il2cpp::il2cpp_class_get_declaring_type = prev_decl;

        Wrapper ta_wrap{0, klass(object_type), 0};
        create_ta(reinterpret_cast<Il2CppObject*>(&ta_wrap), il2cpp::il2cpp_string_new("hello"));
        auto* ta = object_cast<TextAsset>(ta_wrap.cached_ptr);
        expect(ta && ta->bytes == "hello", "TextAsset direct Internal_CreateInstance binds bytes");

        auto* os = get_os();
        expect(os && managed::to_utf8(os) == "Windows", "SystemInfo direct GetOperatingSystem");
        (void)create_so;
        (void)log_exc;
    }

    // 4. Material and Graphics direct wrappers.
    {
        auto en_kw = test_icall<void (*)(Il2CppObject*, Il2CppString*)>("UnityEngine.Material::EnableKeyword(System.String)");
        auto dis_kw = test_icall<void (*)(Il2CppObject*, Il2CppString*)>(
            "UnityEngine.Material::DisableKeyword(System.String)");
        auto is_kw = test_icall<bool (*)(Il2CppObject*, Il2CppString*)>(
            "UnityEngine.Material::IsKeywordEnabled(System.String)");
        auto get_kws = test_icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Material::GetShaderKeywords()");
        auto set_kws = test_icall<void (*)(Il2CppObject*, Il2CppArray*)>(
            "UnityEngine.Material::SetShaderKeywords(System.String[])");
        auto copy_mat = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.Material::CopyPropertiesFromMaterial(UnityEngine.Material)");
        auto set_pass = test_icall<bool (*)(Il2CppObject*, int32_t)>("UnityEngine.Material::SetPass(System.Int32)");
        auto pass_cnt = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Material::get_passCount()");
        auto get_rq = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Material::get_renderQueue()");
        auto set_rq = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Material::set_renderQueue(System.Int32)");
        auto set_ts = test_icall<void (*)(Il2CppObject*, int32_t, const Vector2*)>(
            "UnityEngine.Material::SetTextureScaleImpl_Injected(System.Int32,UnityEngine.Vector2&)");
        auto blit_mt = test_icall<void (*)(Il2CppObject*, Il2CppObject*, Il2CppObject*, Il2CppArray*)>(
            "UnityEngine.Graphics::Internal_BlitMultiTap4(UnityEngine.Texture,UnityEngine.RenderTexture,UnityEngine.Material,UnityEngine.Vector2[])");
        auto draw_now1 = test_icall<void (*)(Il2CppObject*, int32_t, const Vector3*, const Quaternion*)>(
            "UnityEngine.Graphics::Internal_DrawMeshNow1_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Vector3&,UnityEngine.Quaternion&)");
        auto draw_now2 = test_icall<void (*)(Il2CppObject*, int32_t, const render::Matrix4*)>(
            "UnityEngine.Graphics::Internal_DrawMeshNow2_Injected(UnityEngine.Mesh,System.Int32,UnityEngine.Matrix4x4&)");
        if (!en_kw || !dis_kw || !is_kw || !get_kws || !set_kws || !copy_mat || !set_pass || !pass_cnt || !get_rq ||
            !set_rq || !set_ts || !blit_mt || !draw_now1 || !draw_now2)
            return;

        auto* m1 = new render::Material();
        auto* m2 = new render::Material();
        auto* w1 = wrap(m1);
        auto* w2 = wrap(m2);
        Il2CppChar kw_u16[] = {'_', 'E', 'M', 'I', 'S', 'S', 'I', 'O', 'N', 0};
        auto* kw = reinterpret_cast<Il2CppString*>(kw_u16);
        en_kw(w1, kw);
        expect(is_kw(w1, kw), "Material direct EnableKeyword / IsKeywordEnabled");
        set_rq(w1, 3000);
        expect(get_rq(w1) == 3000 && pass_cnt(w1) == 0 && !set_pass(w1, 0), "Material direct renderQueue / passCount");
        const Vector2 scale{2.0f, 3.0f};
        const int32_t prop = render::property_id("_MainTex");
        set_ts(w1, prop, &scale);
        copy_mat(w2, w1);
        float st[4] = {};
        if (const auto* pv = m2->props.find(prop)) pv->copy_st(st);
        expect(is_kw(w2, kw) && st[0] == 2.0f && st[1] == 3.0f,
               "Material direct SetTextureScaleImpl + CopyPropertiesFromMaterial");
        dis_kw(w1, kw);
        expect(!is_kw(w1, kw), "Material direct DisableKeyword");

        struct MockStrArr {
            uint32_t len;
            Il2CppString* items[2];
        } kws_in{1, {kw, nullptr}};
        auto prev_len = il2cpp::il2cpp_array_length;
        auto prev_data = il2cpp::il2cpp_array_data_ptr;
        il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<MockStrArr*>(a)->len; };
        il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<MockStrArr*>(a)->items; };
        set_kws(w1, reinterpret_cast<Il2CppArray*>(&kws_in));
        il2cpp::il2cpp_array_length = prev_len;
        il2cpp::il2cpp_array_data_ptr = prev_data;
        expect(is_kw(w1, kw), "Material direct SetShaderKeywords");

        Vector3 z3{0, 0, 0};
        Quaternion qi{0, 0, 0, 1};
        render::Matrix4 mi = render::Matrix4::identity();
        draw_now1(nullptr, 0, &z3, &qi);
        draw_now2(nullptr, 0, &mi);
        blit_mt(nullptr, nullptr, nullptr, nullptr);
    }

    // 5. UGUI (Canvas, CanvasGroup, CanvasRenderer, RectTransform, RectTransformUtility) and Sprite/Renderer.
    {
        auto c_get_cam = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Canvas::get_worldCamera()");
        auto c_get_root = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.Canvas::get_rootCanvas()");
        auto c_get_ro = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_renderOrder()");
        auto c_set_ppu = test_icall<void (*)(Il2CppObject*, float)>(
            "UnityEngine.Canvas::set_referencePixelsPerUnit(System.Single)");
        auto c_get_ppu = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Canvas::get_referencePixelsPerUnit()");
        auto c_set_os = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.Canvas::set_overrideSorting(System.Boolean)");
        auto c_set_sl = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Canvas::set_sortingLayerID(System.Int32)");
        auto c_get_sl = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_sortingLayerID()");
        auto c_set_so = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Canvas::set_sortingOrder(System.Int32)");
        auto c_get_so = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Canvas::get_sortingOrder()");
        auto c_etc1 = test_icall<Il2CppObject* (*)()>("UnityEngine.Canvas::GetETC1SupportedCanvasMaterial()");

        auto cg_set_a = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.CanvasGroup::set_alpha(System.Single)");
        auto cg_get_a = test_icall<float (*)(Il2CppObject*)>("UnityEngine.CanvasGroup::get_alpha()");
        auto cg_set_i = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.CanvasGroup::set_interactable(System.Boolean)");
        auto cg_get_i = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CanvasGroup::get_interactable()");
        auto cg_set_b = test_icall<void (*)(Il2CppObject*, bool)>(
            "UnityEngine.CanvasGroup::set_blocksRaycasts(System.Boolean)");
        auto cg_get_b = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CanvasGroup::get_blocksRaycasts()");
        auto cg_set_ig = test_icall<void (*)(Il2CppObject*, bool)>(
            "UnityEngine.CanvasGroup::set_ignoreParentGroups(System.Boolean)");
        auto cg_get_ig = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CanvasGroup::get_ignoreParentGroups()");

        auto cr_set_cull = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.CanvasRenderer::set_cull(System.Boolean)");
        auto cr_set_col = test_icall<void (*)(Il2CppObject*, const Color*)>(
            "UnityEngine.CanvasRenderer::SetColor_Injected(UnityEngine.Color&)");
        auto cr_get_col = test_icall<void (*)(Il2CppObject*, Color*)>(
            "UnityEngine.CanvasRenderer::GetColor_Injected(UnityEngine.Color&)");
        auto cr_en_clip = test_icall<void (*)(Il2CppObject*, const Rect*)>(
            "UnityEngine.CanvasRenderer::EnableRectClipping_Injected(UnityEngine.Rect&)");
        auto cr_dis_clip = test_icall<void (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::DisableRectClipping()");
        auto cr_soft = test_icall<void (*)(Il2CppObject*, const Vector2*)>(
            "UnityEngine.CanvasRenderer::set_clippingSoftness_Injected(UnityEngine.Vector2&)");
        auto cr_get_mc = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::get_materialCount()");
        auto cr_get_mat = test_icall<Il2CppObject* (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.CanvasRenderer::GetMaterial(System.Int32)");
        auto cr_set_pop = test_icall<void (*)(Il2CppObject*, Il2CppObject*, int32_t)>(
            "UnityEngine.CanvasRenderer::SetPopMaterial(UnityEngine.Material,System.Int32)");
        auto cr_set_pmc = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.CanvasRenderer::set_popMaterialCount(System.Int32)");
        auto cr_set_hp = test_icall<void (*)(Il2CppObject*, bool)>(
            "UnityEngine.CanvasRenderer::set_hasPopInstruction(System.Boolean)");
        auto cr_ad = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::get_absoluteDepth()");
        auto cr_hm = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.CanvasRenderer::get_hasMoved()");

        auto rt_set_amin = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::set_anchorMin_Injected(UnityEngine.Vector2&)");
        auto rt_get_amin = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::get_anchorMin_Injected(UnityEngine.Vector2&)");
        auto rt_set_amax = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::set_anchorMax_Injected(UnityEngine.Vector2&)");
        auto rt_get_amax = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::get_anchorMax_Injected(UnityEngine.Vector2&)");
        auto rt_set_apos = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::set_anchoredPosition_Injected(UnityEngine.Vector2&)");
        auto rt_get_apos = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::get_anchoredPosition_Injected(UnityEngine.Vector2&)");
        auto rt_set_sd = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::set_sizeDelta_Injected(UnityEngine.Vector2&)");
        auto rt_get_sd = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::get_sizeDelta_Injected(UnityEngine.Vector2&)");
        auto rt_set_piv = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::set_pivot_Injected(UnityEngine.Vector2&)");
        auto rt_get_piv = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransform::get_pivot_Injected(UnityEngine.Vector2&)");

        auto rtu_rect = test_icall<void (*)(Il2CppObject*, Il2CppObject*, Rect*)>(
            "UnityEngine.RectTransformUtility::PixelAdjustRect_Injected(UnityEngine.RectTransform,UnityEngine.Canvas,UnityEngine.Rect&)");
        auto rtu_pt = test_icall<void (*)(const Vector2*, Il2CppObject*, Il2CppObject*, Vector2*)>(
            "UnityEngine.RectTransformUtility::PixelAdjustPoint_Injected(UnityEngine.Vector2&,UnityEngine.Transform,UnityEngine.Canvas,UnityEngine.Vector2&)");
        auto rtu_in = test_icall<bool (*)(const Vector2*, Il2CppObject*, Il2CppObject*, const Vector4*)>(
            "UnityEngine.RectTransformUtility::PointInRectangle_Injected(UnityEngine.Vector2&,UnityEngine.RectTransform,UnityEngine.Camera,UnityEngine.Vector4&)");

        auto r_set_sl = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.Renderer::set_sortingLayerID(System.Int32)");
        auto r_get_sl = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Renderer::get_sortingLayerID()");
        auto r_set_so = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.Renderer::set_sortingOrder(System.Int32)");
        auto r_get_so = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Renderer::get_sortingOrder()");

        auto sr_set_sp = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.SpriteRenderer::set_sprite(UnityEngine.Sprite)");
        auto sr_get_sp = test_icall<Il2CppObject* (*)(Il2CppObject*)>("UnityEngine.SpriteRenderer::get_sprite()");
        auto sr_set_col = test_icall<void (*)(Il2CppObject*, const Color*)>(
            "UnityEngine.SpriteRenderer::set_color_Injected(UnityEngine.Color&)");
        auto sr_get_col = test_icall<void (*)(Il2CppObject*, Color*)>(
            "UnityEngine.SpriteRenderer::get_color_Injected(UnityEngine.Color&)");

        auto sp_ppu = test_icall<float (*)(Il2CppObject*)>("UnityEngine.Sprite::get_pixelsPerUnit()");
        auto sp_rect = test_icall<void (*)(Il2CppObject*, Rect*)>("UnityEngine.Sprite::get_rect_Injected(UnityEngine.Rect&)");
        auto sp_trect = test_icall<void (*)(Il2CppObject*, Rect*)>(
            "UnityEngine.Sprite::GetTextureRect_Injected(UnityEngine.Rect&)");
        auto sp_border = test_icall<void (*)(Il2CppObject*, Vector4*)>(
            "UnityEngine.Sprite::get_border_Injected(UnityEngine.Vector4&)");
        auto sp_bounds = test_icall<void (*)(Il2CppObject*, bindings::Bounds*)>(
            "UnityEngine.Sprite::get_bounds_Injected(UnityEngine.Bounds&)");
        auto sp_pivot = test_icall<void (*)(Il2CppObject*, Vector2*)>(
            "UnityEngine.Sprite::get_pivot_Injected(UnityEngine.Vector2&)");
        auto sp_inner = test_icall<void (*)(Il2CppObject*, Vector4*)>(
            "UnityEngine.Sprite::GetInnerUVs_Injected(UnityEngine.Vector4&)");
        auto sp_outer = test_icall<void (*)(Il2CppObject*, Vector4*)>(
            "UnityEngine.Sprite::GetOuterUVs_Injected(UnityEngine.Vector4&)");
        auto sp_pad = test_icall<void (*)(Il2CppObject*, Vector4*)>(
            "UnityEngine.Sprite::GetPadding_Injected(UnityEngine.Vector4&)");
        auto sp_packed = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Sprite::GetPacked()");
        auto sp_pmode = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Sprite::GetPackingMode()");
        auto sp_alpha = test_icall<Il2CppObject* (*)(Il2CppObject*)>(
            "UnityEngine.Sprite::get_associatedAlphaSplitTexture()");
        auto sp_verts = test_icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Sprite::get_vertices()");
        auto sp_tris = test_icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Sprite::get_triangles()");
        auto sp_uvs = test_icall<Il2CppArray* (*)(Il2CppObject*)>("UnityEngine.Sprite::get_uv()");

        if (!c_get_cam || !c_get_root || !c_get_ro || !c_set_ppu || !c_get_ppu || !c_set_os || !c_set_sl ||
            !c_get_sl || !c_set_so || !c_get_so || !c_etc1 || !cg_set_a || !cg_get_a || !cg_set_i || !cg_get_i ||
            !cg_set_b || !cg_get_b || !cg_set_ig || !cg_get_ig || !cr_set_cull || !cr_set_col || !cr_get_col ||
            !cr_en_clip || !cr_dis_clip || !cr_soft || !cr_get_mc || !cr_get_mat || !cr_set_pop || !cr_set_pmc ||
            !cr_set_hp || !cr_ad || !cr_hm || !rt_set_amin || !rt_get_amin || !rt_set_amax || !rt_get_amax ||
            !rt_set_apos || !rt_get_apos || !rt_set_sd || !rt_get_sd || !rt_set_piv || !rt_get_piv || !rtu_rect ||
            !rtu_pt || !rtu_in || !r_set_sl || !r_get_sl || !r_set_so || !r_get_so || !sr_set_sp || !sr_get_sp ||
            !sr_set_col || !sr_get_col || !sp_ppu || !sp_rect || !sp_trect || !sp_border || !sp_bounds || !sp_pivot ||
            !sp_inner || !sp_outer || !sp_pad || !sp_packed || !sp_pmode || !sp_alpha || !sp_verts || !sp_tris ||
            !sp_uvs)
            return;

        auto* c_go = player::create_game_object("DirectCanvasRoot");
        auto* c = new render::Canvas();
        c_go->add_component(c);
        auto* sub_go = player::create_game_object("DirectCanvasSub");
        player::set_parent(sub_go->transform(), c_go->transform(), false);
        auto* sub_c = new render::Canvas();
        sub_go->add_component(sub_c);
        auto* cam = new Camera();
        c->world_camera = cam;
        c->render_order = 3;
        auto* cw = wrap(c);
        auto* sub_cw = wrap(sub_c);
        auto* camw = wrap(cam, camera_type);
        c_set_ppu(cw, 200.0f);
        c_set_os(sub_cw, true);
        c_set_sl(cw, 42);
        c_set_so(cw, 7);
        expect(c_get_cam(cw) == camw && c_get_root(cw) == cw && c_get_ro(cw) == 3 && c_get_ppu(cw) == 200.0f &&
                   sub_c->override_sorting && c_get_sl(cw) == 42 && c_get_so(cw) == 7,
               "Canvas direct getters/setters and wrapper identity");
        (void)c_etc1();

        auto* cg = new render::CanvasGroup();
        auto* cgw = wrap(cg);
        cg_set_a(cgw, 0.5f);
        cg_set_i(cgw, false);
        cg_set_b(cgw, false);
        cg_set_ig(cgw, true);
        expect(cg_get_a(cgw) == 0.5f && !cg_get_i(cgw) && !cg_get_b(cgw) && cg_get_ig(cgw),
               "CanvasGroup direct properties");

        auto* cr = new render::CanvasRenderer();
        auto* crw = wrap(cr);
        auto* mat = new render::Material();
        auto* matw = wrap(mat);
        cr_set_cull(crw, true);
        const Color col{0.2f, 0.4f, 0.6f, 0.8f};
        Color col_out{};
        cr_set_col(crw, &col);
        cr_get_col(crw, &col_out);
        const Rect clip_r{1, 2, 30, 40};
        const Vector2 soft{2, 3};
        cr_en_clip(crw, &clip_r);
        cr_soft(crw, &soft);
        cr->ensure_data().materials.push_back(mat);
        cr_set_pmc(crw, 1);
        cr_set_pop(crw, matw, 0);
        cr_set_hp(crw, true);
        expect(cr->cull() && col_out.b == 0.6f && cr->has_rect_clipping() && cr_get_mc(crw) == 1 &&
                   cr_get_mat(crw, 0) == matw && cr->has_pop_instruction() && cr_ad(crw) == -1 && !cr_hm(crw),
               "CanvasRenderer direct properties and material wrapper");
        cr_dis_clip(crw);
        expect(!cr->has_rect_clipping(), "CanvasRenderer direct DisableRectClipping");

        auto* rt = new RectTransform();
        auto* rtw = wrap(rt);
        Vector2 v1{0.1f, 0.2f}, v2{0.8f, 0.9f}, v3{10, 20}, v4{100, 50}, v5{0.25f, 0.75f}, vo{};
        rt_set_amin(rtw, &v1);
        rt_set_amax(rtw, &v2);
        rt_set_apos(rtw, &v3);
        rt_set_sd(rtw, &v4);
        rt_set_piv(rtw, &v5);
        rt_get_amin(rtw, &vo);
        expect(vo.x == 0.1f && vo.y == 0.2f, "RectTransform direct anchorMin");
        rt_get_amax(rtw, &vo);
        expect(vo.x == 0.8f && vo.y == 0.9f, "RectTransform direct anchorMax");
        rt_get_apos(rtw, &vo);
        expect(vo.x == 10 && vo.y == 20, "RectTransform direct anchoredPosition");
        rt_get_sd(rtw, &vo);
        expect(vo.x == 100 && vo.y == 50, "RectTransform direct sizeDelta");
        rt_get_piv(rtw, &vo);
        expect(vo.x == 0.25f && vo.y == 0.75f, "RectTransform direct pivot");

        Rect adj_r{};
        Vector2 pt_in{1.25f, 2.75f}, pt_out{};
        rtu_rect(rtw, nullptr, &adj_r);
        rtu_pt(&pt_in, rtw, nullptr, &pt_out);
        expect(adj_r.width == 100 && pt_out.x == 1.25f && !rtu_in(&pt_in, nullptr, nullptr, nullptr),
               "RectTransformUtility direct PixelAdjustRect / PixelAdjustPoint / PointInRectangle");

        auto* sr = new render::SpriteRenderer();
        auto* srw = wrap(sr);
        r_set_sl(srw, 123);
        r_set_so(srw, 9);
        expect(r_get_sl(srw) == 123 && r_get_so(srw) == 9, "Renderer direct sortingLayerID / sortingOrder");

        auto* sp = new render::Sprite();
        sp->rect = {0, 0, 64, 32};
        sp->texture_rect = {0, 0, 64, 32};
        sp->border = {1, 2, 3, 4};
        sp->pixels_per_unit = 32.0f;
        sp->pivot_norm = {0.5f, 0.5f};
        auto* alpha_tex = new render::Texture2D();
        auto* alpha_w = wrap(alpha_tex);
        sp->alpha_texture = alpha_tex;
        sp->build_fallback_quad();
        auto* spw = wrap(sp);
        sr_set_sp(srw, spw);
        sr_set_col(srw, &col);
        Color sr_col{};
        sr_get_col(srw, &sr_col);
        expect(sr_get_sp(srw) == spw && sr_col.g == 0.4f, "SpriteRenderer direct sprite / color");

        Rect sr_r{}, sr_tr{};
        Vector4 b4{}, iuv{}, ouv{}, pad{};
        bindings::Bounds sb{};
        Vector2 spiv{};
        sp_rect(spw, &sr_r);
        sp_trect(spw, &sr_tr);
        sp_border(spw, &b4);
        sp_bounds(spw, &sb);
        sp_pivot(spw, &spiv);
        sp_inner(spw, &iuv);
        sp_outer(spw, &ouv);
        sp_pad(spw, &pad);
        expect(sp_ppu(spw) == 32.0f && sr_r.width == 64 && sr_tr.height == 32 && b4.w == 4 &&
                   spiv.x == 32.0f && sp_alpha(spw) == alpha_w && sp_packed(spw) == 0 && sp_pmode(spw) >= 0,
               "Sprite direct geometry, border, pivot and alphaSplitTexture");
    }

    // 6. m_Ptr-backed non-UnityEngine.Object types: RectOffset, AnimationCurve, Font & TextGenerator.
    // Use async_type whose mocked m_Ptr sits at offsetof(Wrapper, operation) != 0 so reading m_CachedPtr would fail!
    {
        auto ro_create = test_icall<intptr_t (*)()>("UnityEngine.RectOffset::InternalCreate()");
        auto ro_destroy = test_icall<void (*)(intptr_t)>("UnityEngine.RectOffset::InternalDestroy(System.IntPtr)");
        auto ro_sl = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RectOffset::set_left(System.Int32)");
        auto ro_gl = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RectOffset::get_left()");
        auto ro_sr = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RectOffset::set_right(System.Int32)");
        auto ro_gr = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RectOffset::get_right()");
        auto ro_st = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RectOffset::set_top(System.Int32)");
        auto ro_gt = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RectOffset::get_top()");
        auto ro_sb = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.RectOffset::set_bottom(System.Int32)");
        auto ro_gb = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RectOffset::get_bottom()");
        auto ro_gh = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RectOffset::get_horizontal()");
        auto ro_gv = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.RectOffset::get_vertical()");
        auto ro_add = test_icall<void (*)(Il2CppObject*, const Rect*, Rect*)>(
            "UnityEngine.RectOffset::Add_Injected(UnityEngine.Rect&,UnityEngine.Rect&)");
        auto ro_rem = test_icall<void (*)(Il2CppObject*, const Rect*, Rect*)>(
            "UnityEngine.RectOffset::Remove_Injected(UnityEngine.Rect&,UnityEngine.Rect&)");

        auto ac_create = test_icall<intptr_t (*)(Il2CppArray*)>(
            "UnityEngine.AnimationCurve::Internal_Create(UnityEngine.Keyframe[])");
        auto ac_destroy = test_icall<void (*)(intptr_t)>("UnityEngine.AnimationCurve::Internal_Destroy(System.IntPtr)");
        auto ac_eq = test_icall<bool (*)(Il2CppObject*, intptr_t)>(
            "UnityEngine.AnimationCurve::Internal_Equals(System.IntPtr)");
        auto ac_setk = test_icall<void (*)(Il2CppObject*, Il2CppArray*)>(
            "UnityEngine.AnimationCurve::SetKeys(UnityEngine.Keyframe[])");
        auto ac_len = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.AnimationCurve::get_length()");
        auto ac_spre = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.AnimationCurve::set_preWrapMode(UnityEngine.WrapMode)");
        auto ac_gpre = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.AnimationCurve::get_preWrapMode()");
        auto ac_spost = test_icall<void (*)(Il2CppObject*, int32_t)>(
            "UnityEngine.AnimationCurve::set_postWrapMode(UnityEngine.WrapMode)");
        auto ac_gpost = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.AnimationCurve::get_postWrapMode()");

        auto font_create = test_icall<void (*)(Il2CppObject*, Il2CppString*)>(
            "UnityEngine.Font::Internal_CreateFont(UnityEngine.Font,System.String)");
        auto font_has = test_icall<bool (*)(Il2CppObject*, int32_t)>("UnityEngine.Font::HasCharacter(System.Int32)");
        auto font_size = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Font::get_fontSize()");
        auto font_dyn = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Font::get_dynamic()");

        auto tg_create = test_icall<intptr_t (*)()>("UnityEngine.TextGenerator::Internal_Create()");
        auto tg_destroy = test_icall<void (*)(intptr_t)>("UnityEngine.TextGenerator::Internal_Destroy(System.IntPtr)");
        auto tg_pop = test_icall<bool (*)(Il2CppObject*, Il2CppString*, Il2CppObject*, const Color*, int32_t, float,
                                          float, int32_t, bool, bool, int32_t, int32_t, int32_t, int32_t, bool, int32_t,
                                          float, float, float, float, bool, bool, uint32_t*)>(
            "UnityEngine.TextGenerator::Populate_Internal_Injected(System.String,UnityEngine.Font,UnityEngine.Color&,System.Int32,System.Single,System.Single,UnityEngine.FontStyle,System.Boolean,System.Boolean,System.Int32,System.Int32,System.Int32,System.Int32,System.Boolean,UnityEngine.TextAnchor,System.Single,System.Single,System.Single,System.Single,System.Boolean,System.Boolean,System.UInt32&)");
        auto tg_rect = test_icall<void (*)(Il2CppObject*, Rect*)>(
            "UnityEngine.TextGenerator::get_rectExtents_Injected(UnityEngine.Rect&)");
        auto tg_vc = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.TextGenerator::get_vertexCount()");
        auto tg_cc = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.TextGenerator::get_characterCount()");
        auto tg_lc = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.TextGenerator::get_lineCount()");
        auto tg_bf = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.TextGenerator::get_fontSizeUsedForBestFit()");
        auto tg_gv = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.TextGenerator::GetVerticesInternal(System.Object)");
        auto tg_gc = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.TextGenerator::GetCharactersInternal(System.Object)");
        auto tg_gl = test_icall<void (*)(Il2CppObject*, Il2CppObject*)>(
            "UnityEngine.TextGenerator::GetLinesInternal(System.Object)");

        if (!ro_create || !ro_destroy || !ro_sl || !ro_gl || !ro_sr || !ro_gr || !ro_st || !ro_gt || !ro_sb ||
            !ro_gb || !ro_gh || !ro_gv || !ro_add || !ro_rem || !ac_create || !ac_destroy || !ac_eq || !ac_setk ||
            !ac_len || !ac_spre || !ac_gpre || !ac_spost || !ac_gpost || !font_create || !font_has || !font_size ||
            !font_dyn || !tg_create || !tg_destroy || !tg_pop || !tg_rect || !tg_vc || !tg_cc || !tg_lc || !tg_bf ||
            !tg_gv || !tg_gc || !tg_gl)
            return;

        // cached_ptr intentionally 0; m_Ptr lives in Wrapper::operation.
        Wrapper ro_w{0, klass(async_type), ro_create()};
        auto* ro = reinterpret_cast<Il2CppObject*>(&ro_w);
        ro_sl(ro, 4);
        ro_sr(ro, 6);
        ro_st(ro, 8);
        ro_sb(ro, 10);
        Rect base{10, 20, 100, 50}, added{}, removed{};
        ro_add(ro, &base, &added);
        ro_rem(ro, &base, &removed);
        expect(ro_gl(ro) == 4 && ro_gr(ro) == 6 && ro_gt(ro) == 8 && ro_gb(ro) == 10 && ro_gh(ro) == 10 &&
                   ro_gv(ro) == 18 && added.width == 110 && removed.width == 90 && removed.x == 14,
               "RectOffset direct bindings read m_Ptr and adjust rects");
        ro_destroy(ro_w.operation);

        Wrapper ac_w{0, klass(async_type), ac_create(nullptr)};
        auto* ac = reinterpret_cast<Il2CppObject*>(&ac_w);
        struct MockKfArr {
            uint32_t len;
            NativeKeyframe keys[2];
        } kf_arr{2, {{0.0f, 1.0f, 0, 0, 0, 0, 0}, {1.0f, 2.0f, 0, 0, 0, 0, 0}}};
        auto prev_len = il2cpp::il2cpp_array_length;
        auto prev_data = il2cpp::il2cpp_array_data_ptr;
        il2cpp::il2cpp_array_length = [](Il2CppArray* a) { return reinterpret_cast<MockKfArr*>(a)->len; };
        il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<MockKfArr*>(a)->keys; };
        ac_setk(ac, reinterpret_cast<Il2CppArray*>(&kf_arr));
        il2cpp::il2cpp_array_length = prev_len;
        il2cpp::il2cpp_array_data_ptr = prev_data;
        ac_spre(ac, 2);
        ac_spost(ac, 4);
        expect(ac_len(ac) == 2 && ac_gpre(ac) == 2 && ac_gpost(ac) == 4 && ac_eq(ac, ac_w.operation),
               "AnimationCurve direct SetKeys / wrapMode / Internal_Equals read m_Ptr");
        ac_destroy(ac_w.operation);

        Wrapper font_w{0, klass(object_type), 0};
        auto* font_obj = reinterpret_cast<Il2CppObject*>(&font_w);
        font_create(font_obj, il2cpp::il2cpp_string_new("TestFont"));
        auto* f = object_cast<text::Font>(font_w.cached_ptr);
        expect(f && f->name == "TestFont" && font_size(font_obj) == int32_t(f->font_size) && !font_dyn(font_obj) &&
                   !font_has(font_obj, 'A'),
               "Font direct Internal_CreateFont / fontSize / dynamic / HasCharacter");

        Wrapper tg_w{0, klass(async_type), tg_create()};
        auto* tg = reinterpret_cast<Il2CppObject*>(&tg_w);
        uint32_t err = 0;
        const Color white{1, 1, 1, 1};
        const bool ok = tg_pop(tg, il2cpp::il2cpp_string_new("Hi"), font_obj, &white, 0, 1.0f, 1.0f, 0, false, false,
                               10, 40, 0, 0, true, 0, 100.0f, 50.0f, 0.5f, 0.5f, false, false, &err);
        Rect ext{};
        tg_rect(tg, &ext);
        expect(ok && err == 0 && tg_lc(tg) >= 0 && tg_cc(tg) >= 0 && tg_vc(tg) >= 0 && tg_bf(tg) >= 0,
               "TextGenerator direct Populate_Internal / counts / rectExtents read m_Ptr");
        tg_destroy(tg_w.operation);
    }

    // 7. PlayerPrefs, Screen (12-byte Unity 2020 Resolution vs 16-byte Unity 6 Resolution), ImageConversion, Physics2D.
    {
        auto pp_si = test_icall<bool (*)(Il2CppString*, int32_t)>(
            "UnityEngine.PlayerPrefs::TrySetInt(System.String,System.Int32)");
        auto pp_sf = test_icall<bool (*)(Il2CppString*, float)>(
            "UnityEngine.PlayerPrefs::TrySetFloat(System.String,System.Single)");
        auto pp_ss = test_icall<bool (*)(Il2CppString*, Il2CppString*)>(
            "UnityEngine.PlayerPrefs::TrySetSetString(System.String,System.String)");
        auto pp_gi = test_icall<int32_t (*)(Il2CppString*, int32_t)>(
            "UnityEngine.PlayerPrefs::GetInt(System.String,System.Int32)");
        auto pp_gf = test_icall<float (*)(Il2CppString*, float)>(
            "UnityEngine.PlayerPrefs::GetFloat(System.String,System.Single)");
        auto pp_gs = test_icall<Il2CppString* (*)(Il2CppString*, Il2CppString*)>(
            "UnityEngine.PlayerPrefs::GetString(System.String,System.String)");
        auto pp_has = test_icall<bool (*)(Il2CppString*)>("UnityEngine.PlayerPrefs::HasKey(System.String)");
        auto pp_del = test_icall<void (*)(Il2CppString*)>("UnityEngine.PlayerPrefs::DeleteKey(System.String)");

        auto scr_set = test_icall<void (*)(int32_t, int32_t, int32_t, int32_t)>(
            "UnityEngine.Screen::SetResolution(System.Int32,System.Int32,UnityEngine.FullScreenMode,System.Int32)");
        auto scr_res = test_icall<Il2CppArray* (*)()>("UnityEngine.Screen::get_resolutions()");
        auto scr_cur = test_icall<void (*)(void*)>(
            "UnityEngine.Screen::get_currentResolution_Injected(UnityEngine.Resolution&)");
        auto scr_cap = test_icall<void (*)(Il2CppString*, int32_t, int32_t)>(
            "UnityEngine.ScreenCapture::CaptureScreenshot(System.String,System.Int32,UnityEngine.ScreenCapture/StereoScreenCaptureMode)");
        auto load_img = test_icall<bool (*)(Il2CppObject*, Il2CppArray*, bool)>(
            "UnityEngine.ImageConversion::LoadImage(UnityEngine.Texture2D,System.Byte[],System.Boolean)");
        auto cf_check = test_icall<void (*)(void*)>(
            "UnityEngine.ContactFilter2D::CheckConsistency_Injected(UnityEngine.ContactFilter2D&)");
        auto p2d_arr = test_icall<int32_t (*)(int32_t*, Vector3*, Vector3*, float, int32_t, Il2CppArray*)>(
            "UnityEngine.PhysicsScene2D::GetRayIntersectionArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32,UnityEngine.RaycastHit2D[])");
        auto p2d_all = test_icall<Il2CppArray* (*)(int32_t*, Vector3*, Vector3*, float, int32_t)>(
            "UnityEngine.Physics2D::GetRayIntersectionAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector3&,UnityEngine.Vector3&,System.Single,System.Int32)");
        if (!pp_si || !pp_sf || !pp_ss || !pp_gi || !pp_gf || !pp_gs || !pp_has || !pp_del || !scr_set || !scr_res ||
            !scr_cur || !scr_cap || !load_img || !cf_check || !p2d_arr || !p2d_all)
            return;

        Il2CppChar k1[] = {'k', '1', 0}, k2[] = {'k', '2', 0}, k3[] = {'k', '3', 0};
        Il2CppChar v3[] = {'v', 'a', 'l', 0}, defv[] = {'d', 'e', 'f', 0};
        auto* s1 = reinterpret_cast<Il2CppString*>(k1);
        auto* s2 = reinterpret_cast<Il2CppString*>(k2);
        auto* s3 = reinterpret_cast<Il2CppString*>(k3);
        auto* sv3 = reinterpret_cast<Il2CppString*>(v3);
        auto* sdef = reinterpret_cast<Il2CppString*>(defv);
        pp_si(s1, 42);
        pp_sf(s2, 1.5f);
        pp_ss(s3, sv3);
        expect(pp_has(s1) && pp_gi(s1, 0) == 42 && pp_gf(s2, 0.0f) == 1.5f && managed::to_utf8(pp_gs(s3, sdef)) == "val",
               "PlayerPrefs direct TrySet / Get / HasKey");
        pp_del(s3);
        expect(!pp_has(s3) && pp_gs(s3, sdef) == sdef, "PlayerPrefs direct DeleteKey and default string return");

        // Screen.get_currentResolution_Injected respects 12-byte Unity 2020 Resolution without overwriting sentinel.
        static int res_type = 0;
        static int32_t res_size = 12;
        auto prev_find = il2cpp::il2cpp_class_from_name;
        auto prev_vsz = il2cpp::il2cpp_class_value_size;
        il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
            if (!std::strcmp(ns, "UnityEngine") && !std::strcmp(name, "Resolution")) return klass(res_type);
            return nullptr;
        };
        il2cpp::il2cpp_class_value_size = [](Il2CppClass* k, uint32_t*) -> int32_t {
            return k == klass(res_type) ? res_size : 0;
        };
        struct GuardedLegacy {
            int32_t w, h, hz;
            uint32_t sentinel;
        } gl{0, 0, 0, 0xDEADBEEFu};
        scr_cur(&gl);
        expect(gl.sentinel == 0xDEADBEEFu, "get_currentResolution_Injected writes 12 bytes for Unity 2020 Resolution");
        res_size = 16;
        struct GuardedModern {
            int32_t w, h;
            uint32_t num, den;
            uint32_t sentinel;
        } gm{0, 0, 0, 0, 0xCAFEBABEu};
        scr_cur(&gm);
        expect(gm.sentinel == 0xCAFEBABEu && gm.den >= 1,
               "get_currentResolution_Injected writes 16 bytes for Unity 6 Resolution");
        il2cpp::il2cpp_class_from_name = prev_find;
        il2cpp::il2cpp_class_value_size = prev_vsz;

        scr_set(800, 600, 3, 60);
        auto* tex = new render::Texture2D();
        expect(!load_img(wrap(tex), nullptr, false), "ImageConversion direct LoadImage rejects null byte[]");
        int32_t scene2d = 0;
        Vector3 o{0, 0, 0}, d{0, 0, 1};
        expect(p2d_arr(&scene2d, &o, &d, 10.0f, -1, nullptr) == 0,
               "PhysicsScene2D direct GetRayIntersectionArray handles null array");
    }
}

void primitives_tags_and_mathf() {
    auto find_all = test_icall<Il2CppArray* (*)(Il2CppString*)>(
        "UnityEngine.GameObject::FindGameObjectsWithTag(System.String)");
    auto create_prim_direct = test_icall<Il2CppObject* (*)(int32_t)>(
        "UnityEngine.GameObject::CreatePrimitive(UnityEngine.PrimitiveType)");
    auto create_prim_inj = test_icall<intptr_t (*)(int32_t)>(
        "UnityEngine.GameObject::CreatePrimitive_Injected(UnityEngine.PrimitiveType)");
    auto next_pot = test_icall<int32_t (*)(int32_t)>("UnityEngine.Mathf::NextPowerOfTwo(System.Int32)");
    auto closest_pot = test_icall<int32_t (*)(int32_t)>("UnityEngine.Mathf::ClosestPowerOfTwo(System.Int32)");
    auto is_pot = test_icall<bool (*)(int32_t)>("UnityEngine.Mathf::IsPowerOfTwo(System.Int32)");
    if (g_failures) return;

    // Mathf power-of-two icalls.
    expect(next_pot(-5) == 0 && next_pot(0) == 0 && next_pot(1) == 1 && next_pot(3) == 4 && next_pot(1024) == 1024,
           "Mathf.NextPowerOfTwo icall");
    expect(closest_pot(5) == 4 && closest_pot(6) == 8 && closest_pot(0) == 0, "Mathf.ClosestPowerOfTwo icall");
    expect(is_pot(0) && is_pot(1) && is_pot(256) && !is_pot(3) && !is_pot(-2), "Mathf.IsPowerOfTwo icall");

    // GameObject.FindGameObjectsWithTag direct icall.
    struct FakeArr {
        uint32_t len;
        Il2CppObject* items[8];
    };
    static FakeArr s_arr{};
    auto prev_arr_new = il2cpp::il2cpp_array_new;
    auto prev_arr_data = il2cpp::il2cpp_array_data_ptr;
    auto prev_arr_len = il2cpp::il2cpp_array_length;
    auto prev_go_class = managed::classes.game_object;
    managed::classes.game_object = klass(object_type);
    il2cpp::il2cpp_array_new = [](Il2CppClass*, uintptr_t n) -> Il2CppArray* {
        s_arr = {};
        s_arr.len = uint32_t(n);
        return reinterpret_cast<Il2CppArray*>(&s_arr);
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* { return reinterpret_cast<FakeArr*>(a)->items; };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t { return reinterpret_cast<FakeArr*>(a)->len; };

    auto* g1 = player::create_game_object("TagTargetA");
    auto* g2 = player::create_game_object("TagTargetB");
    auto* g3 = player::create_game_object("TagTargetInactive");
    wrap(g1);
    wrap(g2);
    wrap(g3);
    g1->set_tag("TestFindAllTag");
    g2->set_tag("TestFindAllTag");
    g3->set_tag("TestFindAllTag");
    player::set_active(g3, false);

    Il2CppArray* found = find_all(il2cpp::il2cpp_string_new("TestFindAllTag"));
    expect(found && il2cpp::il2cpp_array_length(found) == 2,
           "FindGameObjectsWithTag direct returns active tagged GameObjects");
    Il2CppArray* missing = find_all(il2cpp::il2cpp_string_new("NoSuchTagAnywhere"));
    expect(missing && il2cpp::il2cpp_array_length(missing) == 0,
           "FindGameObjectsWithTag direct returns empty non-null array when no match");
    player::destroy_immediate(g1);
    player::destroy_immediate(g2);
    player::destroy_immediate(g3);

    // GameObject.CreatePrimitive (direct & injected) + primitive mesh caching & outward winding.
    const char* const expected_names[6] = {"Sphere", "Capsule", "Cylinder", "Cube", "Plane", "Quad"};
    const Vector3 expected_ext[6] = {
        {0.5f, 0.5f, 0.5f}, {0.5f, 1.0f, 0.5f}, {0.5f, 1.0f, 0.5f},
        {0.5f, 0.5f, 0.5f}, {5.0f, 0.0f, 5.0f}, {0.5f, 0.5f, 0.0f},
    };
    expect(create_prim_direct(-1) == nullptr && create_prim_direct(6) == nullptr,
           "CreatePrimitive rejects out-of-range PrimitiveType");
    for (int t = 0; t < 6; ++t) {
        Il2CppObject* w = create_prim_direct(t);
        expect(w != nullptr, "CreatePrimitive direct returns managed wrapper");
        auto* go = w ? object_cast<GameObject>(managed::cached_ptr(w)) : nullptr;
        expect(go && go->name == expected_names[t] && go->active_self(), "CreatePrimitive name and active state");
        if (!go) continue;
        render::MeshFilter* mf = nullptr;
        render::MeshRenderer* mr = nullptr;
        BoxCollider* bc = nullptr;
        for (Component* c : go->components) {
            if (auto* x = fast_object_cast<render::MeshFilter>(c)) mf = x;
            if (auto* x = fast_object_cast<render::MeshRenderer>(c)) mr = x;
            if (auto* x = fast_object_cast<BoxCollider>(c)) bc = x;
        }
        expect(mf && mf->shared_mesh && mr && mr->shared_material(0) != nullptr,
               "CreatePrimitive attaches MeshFilter, Mesh and MeshRenderer with default material");
        if (!mf || !mf->shared_mesh || !mr) {
            player::destroy_immediate(go);
            continue;
        }
        if (t == 3) expect(bc != nullptr, "CreatePrimitive(Cube) attaches BoxCollider");
        render::Mesh* mesh = mf->shared_mesh;
        expect(std::fabs(mesh->center.x) < 1e-4f && std::fabs(mesh->center.y) < 1e-4f &&
                   std::fabs(mesh->center.z) < 1e-4f &&
                   std::fabs(mesh->extents.x - expected_ext[t].x) < 1e-3f &&
                   std::fabs(mesh->extents.y - expected_ext[t].y) < 1e-3f &&
                   std::fabs(mesh->extents.z - expected_ext[t].z) < 1e-3f,
               "CreatePrimitive mesh bounds match Unity dimensions");

        // Verify outward CW winding on every non-degenerate triangle.
        std::vector<uint8_t> pos_bytes, norm_bytes;
        std::vector<uint32_t> idx;
        expect(mesh->read_channel(0, gfx::AttribFormat::Float32, 3, pos_bytes) &&
                   mesh->read_channel(1, gfx::AttribFormat::Float32, 3, norm_bytes) &&
                   mesh->read_indices(0, false, idx) && !idx.empty() && idx.size() % 3 == 0,
               "CreatePrimitive mesh channels and indices are readable");
        const auto* pos = reinterpret_cast<const Vector3*>(pos_bytes.data());
        const auto* norm = reinterpret_cast<const Vector3*>(norm_bytes.data());
        bool winding_ok = true;
        for (size_t i = 0; i + 2 < idx.size(); i += 3) {
            const Vector3 e1 = unity_math::sub(pos[idx[i + 1]], pos[idx[i]]);
            const Vector3 e2 = unity_math::sub(pos[idx[i + 2]], pos[idx[i]]);
            const Vector3 fn = unity_math::cross(e1, e2);
            if (unity_math::dot(fn, fn) < 1e-12f) continue;
            const Vector3 avg_n = unity_math::add(unity_math::add(norm[idx[i]], norm[idx[i + 1]]), norm[idx[i + 2]]);
            if (unity_math::dot(fn, avg_n) <= 0.0f) winding_ok = false;
        }
        expect(winding_ok, "CreatePrimitive mesh triangles have outward left-handed CW winding");

        // Second call via _Injected reuses the exact same cached Mesh and default Material.
        intptr_t h2 = create_prim_inj(t);
        expect(h2 != 0, "CreatePrimitive_Injected returns GCHandle");
        auto* w2 = h2 ? static_cast<Il2CppObject*>(il2cpp::il2cpp_gchandle_get_target(reinterpret_cast<void*>(h2))) : nullptr;
        auto* go2 = w2 ? object_cast<GameObject>(managed::cached_ptr(w2)) : nullptr;
        render::MeshFilter* mf2 = nullptr;
        render::MeshRenderer* mr2 = nullptr;
        if (go2) {
            for (Component* c : go2->components) {
                if (auto* x = fast_object_cast<render::MeshFilter>(c)) mf2 = x;
                if (auto* x = fast_object_cast<render::MeshRenderer>(c)) mr2 = x;
            }
        }
        expect(mf2 && mf2->shared_mesh == mesh && mr2 && mr2->shared_material(0) == mr->shared_material(0),
               "CreatePrimitive caches Mesh and Material across calls");
        player::destroy_immediate(go);
        if (go2) player::destroy_immediate(go2);
    }

    il2cpp::il2cpp_array_new = prev_arr_new;
    il2cpp::il2cpp_array_data_ptr = prev_arr_data;
    il2cpp::il2cpp_array_length = prev_arr_len;
    managed::classes.game_object = prev_go_class;
}

void game_object_scene_and_siblings() {
    auto get_scene_direct = test_icall<void (*)(Il2CppObject*, int32_t*)>(
        "UnityEngine.GameObject::get_scene_Injected(UnityEngine.SceneManagement.Scene&)");
    auto get_scene_u6 = test_icall<void (*)(intptr_t, int32_t*)>(
        "UnityEngine.GameObject::get_scene_Injected(System.IntPtr,UnityEngine.SceneManagement.Scene&)");
    auto set_active_rec = test_icall<void (*)(Il2CppObject*, bool)>(
        "UnityEngine.GameObject::SetActiveRecursively(System.Boolean)");
    auto try_get_comp = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppReflectionType*)>(
        "UnityEngine.GameObject::TryGetComponentInternal(System.Type)");
    auto get_comp_name = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppString*)>(
        "UnityEngine.GameObject::GetComponentByName(System.String)");
    auto get_child_count = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Transform::GetChildCount()");
    auto get_sibling = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.Transform::GetSiblingIndex()");
    auto set_sibling = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.Transform::SetSiblingIndex(System.Int32)");
    auto set_last_sibling = test_icall<void (*)(Il2CppObject*)>("UnityEngine.Transform::SetAsLastSibling()");
    auto get_pos_rot = test_icall<void (*)(Il2CppObject*, Vector3*, Quaternion*)>(
        "UnityEngine.Transform::GetPositionAndRotation(UnityEngine.Vector3&,UnityEngine.Quaternion&)");
    auto set_local_pos_rot = test_icall<void (*)(Il2CppObject*, const Vector3*, const Quaternion*)>(
        "UnityEngine.Transform::SetLocalPositionAndRotation_Injected(UnityEngine.Vector3&,UnityEngine.Quaternion&)");
    auto get_local_pos_rot = test_icall<void (*)(Il2CppObject*, Vector3*, Quaternion*)>(
        "UnityEngine.Transform::GetLocalPositionAndRotation(UnityEngine.Vector3&,UnityEngine.Quaternion&)");
    auto force_rect = test_icall<void (*)(Il2CppObject*)>("UnityEngine.RectTransform::ForceUpdateRectTransforms()");
    if (g_failures) return;

    // Unity 2020 GameObject.scene returns the exact owning scene handle (matching Unity 6).
    auto* go = player::create_game_object("SceneOwner");
    go->scene_handle = 73;
    auto* go_w = wrap(go);
    int32_t handle = -999;
    int32_t handle_u6 = -999;
    get_scene_direct(go_w, &handle);
    get_scene_u6(managed::cached_ptr(go_w), &handle_u6);
    expect(handle == 73 && handle_u6 == 73,
           "GameObject::get_scene_Injected direct returns exact owning scene handle");

    go->scene_handle = -1;  // DontDestroyOnLoad sentinel handle
    get_scene_direct(go_w, &handle);
    expect(handle == -1, "GameObject::get_scene_Injected direct returns DontDestroyOnLoad handle");

    int32_t null_handle = 99;
    get_scene_direct(nullptr, &null_handle);
    expect(null_handle == 0, "GameObject::get_scene_Injected direct returns 0 for null GameObject");
    get_scene_direct(go_w, nullptr);  // null out pointer is a safe no-op

    // Sibling GameObject direct bindings: SetActiveRecursively, TryGetComponentInternal, GetComponentByName.
    auto* cam = new Camera();
    go->add_component(cam);
    auto* cam_w = wrap(cam, camera_type);
    auto* cam_type = reinterpret_cast<Il2CppReflectionType*>(&camera_type);
    expect(try_get_comp(go_w, cam_type) == cam_w, "GameObject::TryGetComponentInternal direct returns wrapper");
    auto prev_class_name = il2cpp::il2cpp_class_get_name;
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) {
        return k == klass(camera_type) ? "Camera" : "Object";
    };
    expect(get_comp_name(go_w, il2cpp::il2cpp_string_new("Camera")) == cam_w,
           "GameObject::GetComponentByName direct resolves component by name");
    il2cpp::il2cpp_class_get_name = prev_class_name;
    set_active_rec(go_w, false);
    expect(!go->active_self(), "GameObject::SetActiveRecursively direct deactivates GameObject");
    set_active_rec(go_w, true);
    expect(go->active_self(), "GameObject::SetActiveRecursively direct reactivates GameObject");

    // Sibling Transform / RectTransform direct bindings.
    auto* parent = player::create_game_object("SibParent");
    auto* c0 = player::create_game_object("Sib0");
    auto* c1 = player::create_game_object("Sib1");
    auto* c2 = player::create_game_object("Sib2");
    player::set_parent(c0->transform(), parent->transform(), false);
    player::set_parent(c1->transform(), parent->transform(), false);
    player::set_parent(c2->transform(), parent->transform(), false);
    auto* pt = wrap(parent->transform());
    auto* t0 = wrap(c0->transform());
    auto* t1 = wrap(c1->transform());
    auto* t2 = wrap(c2->transform());
    expect(get_child_count(pt) == 3 && get_sibling(t0) == 0 && get_sibling(t2) == 2,
           "Transform::GetChildCount and GetSiblingIndex direct");
    set_last_sibling(t0);
    expect(get_sibling(t0) == 2 && get_sibling(t1) == 0, "Transform::SetAsLastSibling direct moves child to end");
    set_sibling(t0, 1);
    expect(get_sibling(t0) == 1 && get_sibling(t2) == 2, "Transform::SetSiblingIndex direct reorders child");

    parent->transform()->set_position({10, 0, 0});
    Vector3 lp{1, 2, 3};
    Quaternion lr{0, 0, 0, 1};
    set_local_pos_rot(t1, &lp, &lr);
    Vector3 out_lp{}, out_wp{};
    Quaternion out_lr{}, out_wr{};
    get_local_pos_rot(t1, &out_lp, &out_lr);
    get_pos_rot(t1, &out_wp, &out_wr);
    expect(out_lp.x == 1 && out_lp.y == 2 && out_lp.z == 3 && out_lr.w == 1,
           "Transform::SetLocalPositionAndRotation_Injected/GetLocalPositionAndRotation direct round-trips");
    expect(out_wp.x == 11 && out_wp.y == 2 && out_wp.z == 3 && out_wr.w == 1,
           "Transform::GetPositionAndRotation direct returns world pose");

    auto* rt = new RectTransform();
    force_rect(wrap(rt));

    player::destroy_immediate(parent);
    player::destroy_immediate(go);
    int32_t destroyed_handle = 55;
    get_scene_direct(go_w, &destroyed_handle);
    expect(destroyed_handle == 0, "GameObject::get_scene_Injected direct returns 0 for destroyed GameObject");
}

void animation_clip_and_legacy_u2020() {
    auto create_clip = test_icall<void (*)(Il2CppObject*)>(
        "UnityEngine.AnimationClip::Internal_CreateAnimationClip(UnityEngine.AnimationClip)");
    auto get_empty = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_empty()");
    auto get_fps = test_icall<float (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_frameRate()");
    auto set_fps = test_icall<void (*)(Il2CppObject*, float)>("UnityEngine.AnimationClip::set_frameRate(System.Single)");
    auto get_legacy = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_legacy()");
    auto set_legacy = test_icall<void (*)(Il2CppObject*, bool)>("UnityEngine.AnimationClip::set_legacy(System.Boolean)");
    auto set_wrap = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.AnimationClip::set_wrapMode(UnityEngine.WrapMode)");
    auto get_bounds = test_icall<void (*)(intptr_t, bindings::Bounds*)>(
        "UnityEngine.AnimationClip::get_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)");
    auto set_bounds = test_icall<void (*)(intptr_t, bindings::Bounds*)>(
        "UnityEngine.AnimationClip::set_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)");
    auto has_gen_root = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_hasGenericRootTransform()");
    auto has_motion = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_hasMotionCurves()");
    auto has_root_curves = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_hasRootCurves()");
    auto has_root_motion = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.AnimationClip::get_hasRootMotion()");
    auto is_looping = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Motion::get_isLooping()");
    auto set_curve = test_icall<void (*)(Il2CppObject*, Il2CppString*, Il2CppReflectionType*, Il2CppString*, Il2CppObject*)>(
        "UnityEngine.AnimationClip::SetCurve(System.String,System.Type,System.String,UnityEngine.AnimationCurve)");
    auto add_clip = test_icall<void (*)(Il2CppObject*, Il2CppObject*, Il2CppString*, int32_t, int32_t, bool)>(
        "UnityEngine.Animation::AddClip(UnityEngine.AnimationClip,System.String,System.Int32,System.Int32,System.Boolean)");
    auto cross_fade = test_icall<void (*)(Il2CppObject*, Il2CppString*, float, int32_t)>(
        "UnityEngine.Animation::CrossFade(System.String,System.Single,UnityEngine.PlayMode)");
    auto get_anim_phys = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Animation::get_animatePhysics()");
    auto bone_xform = test_icall<Il2CppObject* (*)(Il2CppObject*, int32_t)>("UnityEngine.Animator::GetBoneTransformInternal(System.Int32)");
    auto in_ik = test_icall<bool (*)(Il2CppObject*)>("UnityEngine.Animator::IsInIKPass()");
    auto pivot_pos = test_icall<void (*)(Il2CppObject*, Vector3*)>("UnityEngine.Animator::get_pivotPosition_Injected(UnityEngine.Vector3&)");
    auto bone_idx = test_icall<int32_t (*)(int32_t)>("UnityEngine.HumanTrait::GetBoneIndexFromMono(System.Int32)");
    auto create_mask = test_icall<void (*)(Il2CppObject*)>("UnityEngine.AvatarMask::Internal_Create(UnityEngine.AvatarMask)");
    auto mask_count = test_icall<int32_t (*)(Il2CppObject*)>("UnityEngine.AvatarMask::get_transformCount()");
    auto mask_path = test_icall<Il2CppString* (*)(Il2CppObject*, int32_t)>("UnityEngine.AvatarMask::GetTransformPath(System.Int32)");
    auto mask_weight = test_icall<float (*)(Il2CppObject*, int32_t)>("UnityEngine.AvatarMask::GetTransformWeight(System.Int32)");
    auto mask_part = test_icall<bool (*)(Il2CppObject*, int32_t)>(
        "UnityEngine.AvatarMask::GetHumanoidBodyPartActive(UnityEngine.AvatarMaskBodyPart)");
    struct HumanDesc {
        Il2CppArray* human;
        Il2CppArray* skeleton;
        float arm_twist, forearm_twist, upper_leg_twist, leg_twist, arm_stretch, leg_stretch, feet_spacing, global_scale;
        Il2CppString* root_motion_bone_name;
        uint8_t has_translation_dof, has_extra_root, skeleton_has_parents;
    };
    auto get_human_desc = test_icall<void (*)(Il2CppObject*, HumanDesc*)>(
        "UnityEngine.Avatar::get_humanDescription_Injected(UnityEngine.HumanDescription&)");
    if (g_failures) return;

    Wrapper clip_wrapper{0, klass(object_type), 0};
    auto* clip_obj = reinterpret_cast<Il2CppObject*>(&clip_wrapper);
    create_clip(clip_obj);
    auto* native_clip = object_cast<AnimationClip>(managed::cached_ptr(clip_obj));
    expect(native_clip != nullptr && get_empty(clip_obj), "Internal_CreateAnimationClip binds a new empty clip");
    if (!native_clip) return;

    bindings::Bounds bounds{{1, 2, 3}, {4, 5, 6}}, actual{};
    set_bounds(reinterpret_cast<intptr_t>(native_clip), &bounds);
    get_bounds(reinterpret_cast<intptr_t>(native_clip), &actual);
    expect(actual.center.y == 2 && actual.extents.z == 6, "AnimationClip localBounds round-trip");

    set_fps(clip_obj, 30.0f);
    set_legacy(clip_obj, true);
    set_wrap(clip_obj, 2);
    expect(get_fps(clip_obj) == 30.0f && get_legacy(clip_obj) && native_clip->wrap_mode == 2,
           "AnimationClip direct frameRate, legacy, wrapMode round-trip");
    expect(!has_gen_root(clip_obj) && !has_motion(clip_obj) && !has_root_curves(clip_obj) && !has_root_motion(clip_obj),
           "empty clip reports no root/motion curves");
    native_clip->loop_time = true;
    expect(is_looping(clip_obj), "Motion.get_isLooping reads AnimationClip.loop_time");

    // SetCurve populates ClipData with Hermite segments and updates clip length.
    static int renderer_type_tok, curve_type_tok;
    auto prev_class_name = il2cpp::il2cpp_class_get_name;
    auto prev_get_field = il2cpp::il2cpp_class_get_field_from_name;
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) {
        return k == klass(renderer_type_tok) ? "MeshRenderer" : "Object";
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        if (k == klass(curve_type_tok) && std::strcmp(name, "m_Ptr") == 0)
            return reinterpret_cast<FieldInfo*>(&ptr_field);
        return nullptr;
    };
    const NativeKeyframe keys[2] = {
        {0.0f, 0.0f, 0.0f, 1.0f, 0, 0.0f, 0.0f},
        {2.0f, 2.0f, 1.0f, 0.0f, 0, 0.0f, 0.0f},
    };
    const intptr_t curve_h = create_animation_curve(keys, 2);
    Wrapper curve_wrapper{0, klass(curve_type_tok), curve_h};
    auto* renderer_type = reinterpret_cast<Il2CppReflectionType*>(&renderer_type_tok);
    Il2CppChar empty_s[] = {0};
    char16_t prop_s[] = u"material._Color.a";
    auto* empty_str = reinterpret_cast<Il2CppString*>(empty_s);
    auto* prop_str = reinterpret_cast<Il2CppString*>(prop_s);
    set_curve(clip_obj, empty_str, renderer_type, prop_str, reinterpret_cast<Il2CppObject*>(&curve_wrapper));
    expect(!get_empty(clip_obj) && native_clip->length == 2.0f && native_clip->data &&
               native_clip->data->bindings.size() == 1 &&
               native_clip->data->bindings[0].custom_type == anim::kCustomRendererMaterial,
           "AnimationClip.SetCurve builds a material curve binding and updates length");
    if (native_clip->data) {
        float sampled = 0.0f;
        native_clip->data->sample(1.0f, &sampled);
        expect_near(sampled, 1.0, 1e-4, "AnimationClip.SetCurve Hermite sample at midpoint");
    }
    set_curve(clip_obj, empty_str, renderer_type, prop_str, nullptr);
    expect(get_empty(clip_obj), "AnimationClip.SetCurve(null) removes the curve");
    destroy_animation_curve(curve_h);
    il2cpp::il2cpp_class_get_name = prev_class_name;
    il2cpp::il2cpp_class_get_field_from_name = prev_get_field;

    // Legacy Animation AddClip, CrossFade, animatePhysics.
    auto* go = player::create_game_object("LegacyAnim");
    auto* anim_comp = new Animation();
    go->add_component(anim_comp);
    auto* anim_w = wrap(anim_comp);
    expect(!get_anim_phys(anim_w), "Animation.animatePhysics defaults false");
    anim_comp->animate_physics = true;
    expect(get_anim_phys(anim_w), "Animation.get_animatePhysics reads native field");
    add_clip(anim_w, clip_obj, il2cpp::il2cpp_string_new("FadeIn"), 0, 10, false);
    auto* fade = anim_comp->state("FadeIn");
    auto* range = fade ? fade->clip() : nullptr;
    expect(range && range != native_clip && range->name == "FadeIn" && range->legacy,
           "Animation.AddClip registers the named frame range as a separate clip");
    cross_fade(anim_w, il2cpp::il2cpp_string_new("FadeIn"), 0.25f, 0);
    expect(anim_comp->state("FadeIn") && anim_comp->state("FadeIn")->enabled,
           "Animation.CrossFade enables the target state");

    // Animator IK/pivot/bone + HumanTrait + Avatar + AvatarMask.
    auto* animator_comp = new Animator();
    go->add_component(animator_comp);
    go->transform()->set_position({3.0f, 4.0f, 5.0f});
    auto* animator_w = wrap(animator_comp);
    Vector3 pivot{};
    pivot_pos(animator_w, &pivot);
    expect(!bone_xform(animator_w, 0) && !in_ik(animator_w) && pivot.x == 3.0f && pivot.y == 4.0f && pivot.z == 5.0f,
           "Animator bone/IK/pivot direct icalls");
    expect(bone_idx(0) == 0 && bone_idx(54) == 9 && bone_idx(9) == 10 && bone_idx(53) == 54 &&
               bone_idx(-1) == -1 && bone_idx(55) == -1,
           "HumanTrait inserts UpperChest after Chest and rejects invalid indices");
    Wrapper mask_wrapper{0, klass(object_type), 0};
    auto* mask = reinterpret_cast<Il2CppObject*>(&mask_wrapper);
    create_mask(mask);
    expect(mask_count(mask) == 0 && managed::to_utf8(mask_path(mask, 0)).empty() &&
               mask_weight(mask, 0) == 0.0f && mask_part(mask, 0) && !mask_part(mask, 13) && !mask_part(nullptr, 0),
           "AvatarMask defaults on a live mask and rejects null or out-of-bounds parts");
    player::destroy_immediate(object_from_ptr(managed::cached_ptr(mask)));
    if (range && range != native_clip) player::destroy_immediate(range);
    HumanDesc desc{};
    get_human_desc(nullptr, &desc);
    expect(desc.global_scale == 1.0f && desc.arm_twist == 0.5f, "Avatar.get_humanDescription_Injected defaults");

    managed::release_wrapper(native_clip);
    player::destroy_immediate(native_clip);
    player::destroy_immediate(go);
}

void playables_u2020() {
    struct Handle {
        intptr_t handle = 0;
        uint32_t version = 0;
    };
    auto get_graph = test_icall<void (*)(intptr_t, Handle*)>(
        "UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected(System.IntPtr,UnityEngine.Playables.PlayableGraph&)");
    auto graph_valid = test_icall<bool (*)(Handle*)>(
        "UnityEngine.Playables.PlayableGraph::IsValid_Injected(UnityEngine.Playables.PlayableGraph&)");
    auto graph_count = test_icall<int32_t (*)(Handle*)>(
        "UnityEngine.Playables.PlayableGraph::GetPlayableCount_Injected(UnityEngine.Playables.PlayableGraph&)");
    auto create_node = test_icall<void (*)(Handle*, Handle*)>(
        "UnityEngine.Playables.PlayableGraph::CreatePlayableHandle_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&)");
    auto create_clip_node = test_icall<bool (*)(Handle*, Il2CppObject*, Handle*)>(
        "UnityEngine.Animations.AnimationClipPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.AnimationClip,UnityEngine.Playables.PlayableHandle&)");
    auto create_mixer = test_icall<bool (*)(Handle*, bool, Handle*)>(
        "UnityEngine.Animations.AnimationMixerPlayable::CreateHandleInternal_Injected(UnityEngine.Playables.PlayableGraph&,System.Boolean,UnityEngine.Playables.PlayableHandle&)");
    auto connect = test_icall<bool (*)(Handle*, Handle*, int32_t, Handle*, int32_t)>(
        "UnityEngine.Playables.PlayableGraph::ConnectInternal_Injected(UnityEngine.Playables.PlayableGraph&,UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&,System.Int32)");
    auto create_anim_out = test_icall<bool (*)(Handle*, Il2CppString*, Handle*)>(
        "UnityEngine.Animations.AnimationPlayableGraphExtensions::InternalCreateAnimationOutput(UnityEngine.Playables.PlayableGraph&,System.String,UnityEngine.Playables.PlayableOutputHandle&)");
    auto h_valid = test_icall<bool (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::IsValid_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_set_inputs = test_icall<void (*)(Handle*, int32_t)>(
        "UnityEngine.Playables.PlayableHandle::SetInputCount_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)");
    auto h_get_inputs = test_icall<int32_t (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetInputCount_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_get_input = test_icall<void (*)(Handle*, int32_t, Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetInputHandle_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,UnityEngine.Playables.PlayableHandle&)");
    auto h_set_weight_idx = test_icall<void (*)(Handle*, int32_t, float)>(
        "UnityEngine.Playables.PlayableHandle::SetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32,System.Single)");
    auto h_get_weight_idx = test_icall<float (*)(Handle*, int32_t)>(
        "UnityEngine.Playables.PlayableHandle::GetInputWeightFromIndex_Injected(UnityEngine.Playables.PlayableHandle&,System.Int32)");
    auto h_set_weight_handle = test_icall<void (*)(Handle*, Handle*, float)>(
        "UnityEngine.Playables.PlayableHandle::SetInputWeight_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.PlayableHandle&,System.Single)");
    auto h_set_time = test_icall<void (*)(Handle*, double)>(
        "UnityEngine.Playables.PlayableHandle::SetTime_Injected(UnityEngine.Playables.PlayableHandle&,System.Double)");
    auto h_get_time = test_icall<double (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetTime_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_set_dur = test_icall<void (*)(Handle*, double)>(
        "UnityEngine.Playables.PlayableHandle::SetDuration_Injected(UnityEngine.Playables.PlayableHandle&,System.Double)");
    auto h_get_dur = test_icall<double (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetDuration_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_is_done = test_icall<bool (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::IsDone_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_pause = test_icall<void (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::Pause_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_play = test_icall<void (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::Play_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_state = test_icall<int32_t (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetPlayState_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_set_wrap = test_icall<void (*)(Handle*, int32_t)>(
        "UnityEngine.Playables.PlayableHandle::SetTimeWrapMode_Injected(UnityEngine.Playables.PlayableHandle&,UnityEngine.Playables.DirectorWrapMode)");
    auto h_get_wrap = test_icall<int32_t (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetTimeWrapMode_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto h_set_script = test_icall<void (*)(Handle*, Il2CppObject*)>(
        "UnityEngine.Playables.PlayableHandle::SetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&,System.Object)");
    auto h_get_script = test_icall<Il2CppObject* (*)(Handle*)>(
        "UnityEngine.Playables.PlayableHandle::GetScriptInstance_Injected(UnityEngine.Playables.PlayableHandle&)");
    auto out_valid = test_icall<bool (*)(Handle*)>(
        "UnityEngine.Playables.PlayableOutputHandle::IsValid_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
    auto out_set_src = test_icall<void (*)(Handle*, Handle*, int32_t)>(
        "UnityEngine.Playables.PlayableOutputHandle::SetSourcePlayable_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&,System.Int32)");
    auto out_get_src = test_icall<void (*)(Handle*, Handle*)>(
        "UnityEngine.Playables.PlayableOutputHandle::GetSourcePlayable_Injected(UnityEngine.Playables.PlayableOutputHandle&,UnityEngine.Playables.PlayableHandle&)");
    auto out_get_port = test_icall<int32_t (*)(Handle*)>(
        "UnityEngine.Playables.PlayableOutputHandle::GetSourceOutputPort_Injected(UnityEngine.Playables.PlayableOutputHandle&)");
    if (g_failures) return;

    auto* go = player::create_game_object("Cutscene");
    auto* pd = new PlayableDirector();
    pd->duration = 5.0;
    go->add_component(pd);
    player::director_play(pd);

    Handle g{};
    get_graph(reinterpret_cast<intptr_t>(pd), &g);
    expect(graph_valid(&g) && graph_count(&g) == 1, "active director graph starts with 1 playable");

    auto* ac = new AnimationClip();
    ac->length = 3.5f;
    Handle n_script{}, n_clip{}, n_mixer{}, out_anim{};
    create_node(&g, &n_script);
    expect(h_valid(&n_script), "CreatePlayableHandle_Injected creates a valid node");
    expect(create_clip_node(&g, wrap(ac), &n_clip) && h_valid(&n_clip) && h_get_dur(&n_clip) == 3.5,
           "AnimationClipPlayable initializes duration from clip");
    expect(create_mixer(&g, true, &n_mixer) && h_valid(&n_mixer), "AnimationMixerPlayable creates a valid node");
    expect(graph_count(&g) == 4, "PlayableGraph.GetPlayableCount_Injected counts root + created nodes");

    Wrapper script_inst{0, klass(object_type), 0};
    auto* script_obj = reinterpret_cast<Il2CppObject*>(&script_inst);
    h_set_script(&n_script, script_obj);
    expect(h_get_script(&n_script) == script_obj, "PlayableHandle script instance round-trip");

    h_set_inputs(&n_mixer, 2);
    expect(h_get_inputs(&n_mixer) == 2, "SetInputCount_Injected resizes input ports");
    expect(connect(&g, &n_clip, 0, &n_mixer, 0) && connect(&g, &n_script, 0, &n_mixer, 1),
           "ConnectInternal_Injected wires playable inputs");
    Handle got{};
    h_get_input(&n_mixer, 0, &got);
    expect(got.handle == n_clip.handle && got.version == n_clip.version, "GetInputHandle_Injected returns connected input");
    h_set_weight_idx(&n_mixer, 0, 0.25f);
    h_set_weight_handle(&n_mixer, &n_script, 0.75f);
    expect(h_get_weight_idx(&n_mixer, 0) == 0.25f && h_get_weight_idx(&n_mixer, 1) == 0.75f,
           "SetInputWeight by index and by handle");

    h_set_dur(&n_mixer, 4.0);
    h_set_wrap(&n_mixer, 0);
    h_set_time(&n_mixer, 1.5);
    expect(h_get_dur(&n_mixer) == 4.0 && h_get_wrap(&n_mixer) == 0 && h_get_time(&n_mixer) == 1.5 &&
               h_get_time(&n_clip) == 1.5 && !h_is_done(&n_mixer),
           "SetTime propagates to connected inputs and tracks duration/done");
    h_set_time(&n_mixer, 4.0);
    expect(h_is_done(&n_mixer), "IsDone_Injected turns true at duration");
    h_pause(&n_mixer);
    expect(h_state(&n_mixer) == 0, "Pause_Injected sets Paused state");
    h_play(&n_mixer);
    expect(h_state(&n_mixer) == 1, "Play_Injected sets Playing state");

    expect(create_anim_out(&g, il2cpp::il2cpp_string_new("AnimOut"), &out_anim) && out_valid(&out_anim),
           "InternalCreateAnimationOutput creates a valid PlayableOutputHandle");
    out_set_src(&out_anim, &n_mixer, 2);
    Handle src{};
    out_get_src(&out_anim, &src);
    expect(src.handle == n_mixer.handle && src.version == n_mixer.version && out_get_port(&out_anim) == 2,
           "PlayableOutputHandle source playable and port round-trip");

    player::director_stop(pd);
    expect(!graph_valid(&g) && !h_valid(&n_clip) && !h_valid(&n_mixer) && !out_valid(&out_anim),
           "stopping director invalidates all created playable nodes and outputs");

    player::destroy_immediate(ac);
    player::destroy_immediate(go);
}

void particles_u2020_minmax() {
    struct ManagedMinMaxCurve {
        int32_t mode;
        float curve_multiplier;
        Il2CppObject* curve_min;
        Il2CppObject* curve_max;
        float constant_min;
        float constant_max;
    };
    struct ManagedMinMaxGradient {
        int32_t mode;
        Il2CppObject* gradient_min;
        Il2CppObject* gradient_max;
        Color color_min;
        Color color_max;
    };
    auto emit = test_icall<void (*)(Il2CppObject*, int32_t)>("UnityEngine.ParticleSystem::Emit_Internal(System.Int32)");
    auto set_prewarm = test_icall<void (*)(Il2CppObject**, bool)>(
        "UnityEngine.ParticleSystem/MainModule::set_prewarm_Injected(UnityEngine.ParticleSystem/MainModule&,System.Boolean)");
    auto get_life = test_icall<void (*)(Il2CppObject**, ManagedMinMaxCurve*)>(
        "UnityEngine.ParticleSystem/MainModule::get_startLifetime_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxCurve&)");
    auto set_life = test_icall<void (*)(Il2CppObject**, ManagedMinMaxCurve*)>(
        "UnityEngine.ParticleSystem/MainModule::set_startLifetime_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxCurve&)");
    auto get_color = test_icall<void (*)(Il2CppObject**, ManagedMinMaxGradient*)>(
        "UnityEngine.ParticleSystem/MainModule::get_startColor_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxGradient&)");
    auto set_color = test_icall<void (*)(Il2CppObject**, ManagedMinMaxGradient*)>(
        "UnityEngine.ParticleSystem/MainModule::set_startColor_Injected(UnityEngine.ParticleSystem/MainModule&,UnityEngine.ParticleSystem/MinMaxGradient&)");
    auto set_emit_en = test_icall<void (*)(Il2CppObject**, bool)>(
        "UnityEngine.ParticleSystem/EmissionModule::set_enabled_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Boolean)");
    auto set_rate_mul = test_icall<void (*)(Il2CppObject**, float)>(
        "UnityEngine.ParticleSystem/EmissionModule::set_rateOverTimeMultiplier_Injected(UnityEngine.ParticleSystem/EmissionModule&,System.Single)");
    auto get_rate = test_icall<void (*)(Il2CppObject**, ManagedMinMaxCurve*)>(
        "UnityEngine.ParticleSystem/EmissionModule::get_rateOverTime_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurve&)");
    auto set_rate = test_icall<void (*)(Il2CppObject**, ManagedMinMaxCurve*)>(
        "UnityEngine.ParticleSystem/EmissionModule::set_rateOverTime_Injected(UnityEngine.ParticleSystem/EmissionModule&,UnityEngine.ParticleSystem/MinMaxCurve&)");
    auto set_shape_len = test_icall<void (*)(Il2CppObject**, float)>(
        "UnityEngine.ParticleSystem/ShapeModule::set_length_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)");
    auto set_shape_rad = test_icall<void (*)(Il2CppObject**, float)>(
        "UnityEngine.ParticleSystem/ShapeModule::set_radius_Injected(UnityEngine.ParticleSystem/ShapeModule&,System.Single)");
    auto get_col_en = test_icall<bool (*)(Il2CppObject**)>(
        "UnityEngine.ParticleSystem/CollisionModule::get_enabled_Injected(UnityEngine.ParticleSystem/CollisionModule&)");
    auto set_col_en = test_icall<void (*)(Il2CppObject**, bool)>(
        "UnityEngine.ParticleSystem/CollisionModule::set_enabled_Injected(UnityEngine.ParticleSystem/CollisionModule&,System.Boolean)");
    auto get_col_msg = test_icall<bool (*)(Il2CppObject**)>(
        "UnityEngine.ParticleSystem/CollisionModule::get_sendCollisionMessages_Injected(UnityEngine.ParticleSystem/CollisionModule&)");
    auto get_col_events = test_icall<int32_t (*)(Il2CppObject*, Il2CppObject*, Il2CppObject*)>(
        "UnityEngine.ParticleSystemExtensionsImpl::GetCollisionEvents(UnityEngine.ParticleSystem,UnityEngine.GameObject,System.Collections.Generic.List_UnityEngine_ParticleCollisionEvent)");
    if (g_failures) return;

    auto* go = player::create_game_object("Particles2020");
    auto* ps = new particles::ParticleSystem();
    go->add_component(ps);
    Il2CppObject* ps_w = wrap(ps);

    set_prewarm(&ps_w, true);
    set_emit_en(&ps_w, false);
    set_rate_mul(&ps_w, 25.0f);
    set_shape_len(&ps_w, 7.5f);
    set_shape_rad(&ps_w, 3.25f);
    expect(ps->cfg().main.prewarm && !ps->cfg().emission.enabled &&
               ps->cfg().emission.rate_over_time.scalar == 25.0f &&
               ps->cfg().shape.length == 7.5f && ps->cfg().shape.radius.value == 3.25f,
           "Unity 2020 module setters update ParticleSystem config");

    // Constant & Curve MinMaxCurve round-trip with managed AnimationCurve pointers.
    static int anim_curve_tok, grad_tok;
    auto prev_from_name = il2cpp::il2cpp_class_from_name;
    auto prev_get_field = il2cpp::il2cpp_class_get_field_from_name;
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
        if (std::strcmp(ns, "UnityEngine") == 0) {
            if (std::strcmp(name, "AnimationCurve") == 0) return klass(anim_curve_tok);
            if (std::strcmp(name, "Gradient") == 0) return klass(grad_tok);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        if ((k == klass(anim_curve_tok) || k == klass(grad_tok)) && std::strcmp(name, "m_Ptr") == 0)
            return reinterpret_cast<FieldInfo*>(&ptr_field);
        return nullptr;
    };

    const NativeKeyframe keys[2] = {
        {0.0f, 0.25f, 0.0f, 0.0f, 0, 0.0f, 0.0f},
        {1.0f, 1.0f, 0.0f, 0.0f, 0, 0.0f, 0.0f},
    };
    const intptr_t curve_h = create_animation_curve(keys, 2);
    Wrapper curve_w{0, klass(anim_curve_tok), curve_h};
    ManagedMinMaxCurve in_curve{particles::kCurve, 4.0f, nullptr, reinterpret_cast<Il2CppObject*>(&curve_w), 0.0f, 0.0f};
    set_life(&ps_w, &in_curve);
    ManagedMinMaxCurve out_curve{};
    get_life(&ps_w, &out_curve);
    expect(out_curve.mode == particles::kCurve && out_curve.curve_multiplier == 4.0f && out_curve.curve_max != nullptr,
           "MainModule.startLifetime MinMaxCurve curve mode round-trip");
    if (out_curve.curve_max) {
        auto* got_w = reinterpret_cast<Wrapper*>(out_curve.curve_max);
        expect_near(evaluate_animation_curve(got_w->operation, 0.0f), 0.25, 1e-4, "returned AnimationCurve start key");
        expect_near(evaluate_animation_curve(got_w->operation, 1.0f), 1.0, 1e-4, "returned AnimationCurve end key");
        destroy_animation_curve(got_w->operation);
        delete got_w;
    }
    destroy_animation_curve(curve_h);

    ManagedMinMaxCurve in_const{particles::kTwoConstants, 0.0f, nullptr, nullptr, 5.0f, 15.0f};
    set_rate(&ps_w, &in_const);
    ManagedMinMaxCurve out_const{};
    get_rate(&ps_w, &out_const);
    expect(out_const.mode == particles::kTwoConstants && out_const.constant_min == 5.0f && out_const.constant_max == 15.0f,
           "EmissionModule.rateOverTime TwoConstants round-trip");

    // Gradient MinMaxGradient round-trip with managed Gradient pointers.
    NativeGradient ng;
    const GradientColorKey ckeys[2] = {{{1.0f, 0.0f, 0.0f, 1.0f}, 0.0f}, {{0.0f, 0.0f, 1.0f, 1.0f}, 1.0f}};
    ng.set_color_keys(ckeys, 2);
    const intptr_t grad_h = create_gradient(ng);
    Wrapper grad_w{0, klass(grad_tok), grad_h};
    ManagedMinMaxGradient in_grad{particles::kGradient, nullptr, reinterpret_cast<Il2CppObject*>(&grad_w),
                                  {1, 1, 1, 1}, {1, 1, 1, 1}};
    set_color(&ps_w, &in_grad);
    ManagedMinMaxGradient out_grad{};
    get_color(&ps_w, &out_grad);
    expect(out_grad.mode == particles::kGradient && out_grad.gradient_max != nullptr,
           "MainModule.startColor MinMaxGradient gradient mode round-trip");
    if (out_grad.gradient_max) {
        auto* got_w = reinterpret_cast<Wrapper*>(out_grad.gradient_max);
        const Color c0 = evaluate_gradient(got_w->operation, 0.0f);
        const Color c1 = evaluate_gradient(got_w->operation, 1.0f);
        expect_near(c0.r, 1.0, 1e-4, "returned Gradient start color r");
        expect_near(c1.b, 1.0, 1e-4, "returned Gradient end color b");
        destroy_gradient(got_w->operation);
        delete got_w;
    }
    destroy_gradient(grad_h);

    il2cpp::il2cpp_class_from_name = prev_from_name;
    il2cpp::il2cpp_class_get_field_from_name = prev_get_field;

    // CollisionModule + Emit_Internal + GetCollisionEvents.
    expect(!get_col_en(&ps_w) && !get_col_msg(&ps_w), "CollisionModule defaults disabled");
    set_col_en(&ps_w, true);
    expect(get_col_en(&ps_w), "CollisionModule.set_enabled_Injected updates config");
    emit(ps_w, 3);
    expect(ps->particle_count() == 3, "ParticleSystem.Emit_Internal emits particles");
    expect(get_col_events(ps_w, wrap(go), nullptr) == 0, "GetCollisionEvents returns 0 safely");

    // Unity 2020-2022 vs Unity 6 return-type ABI dispatch on module *_Injected object getters:
    // ShapeModule getters return Il2CppObject* wrappers when the managed return type is IL2CPP_TYPE_CLASS
    // (Unity 2020-2022), while MainModule::get_customSimulationSpace_Injected returns a GCHandle when
    // the managed return type is IL2CPP_TYPE_I (Unity 6).
    {
        auto get_mesh_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/ShapeModule::get_mesh_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
        auto get_mr_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/ShapeModule::get_meshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
        auto get_smr_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/ShapeModule::get_skinnedMeshRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
        auto get_sp_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/ShapeModule::get_sprite_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
        auto get_sr_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/ShapeModule::get_spriteRenderer_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
        auto get_tex_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/ShapeModule::get_texture_Injected(UnityEngine.ParticleSystem/ShapeModule&)");
        auto get_cspace_inj = test_icall<intptr_t (*)(Il2CppObject**)>(
            "UnityEngine.ParticleSystem/MainModule::get_customSimulationSpace_Injected(UnityEngine.ParticleSystem/MainModule&)");

        static int ps_tok, shape_tok, main_tok, ps_img_tok, class_ret_tok, intptr_ret_tok;
        auto prev_from_name2 = il2cpp::il2cpp_class_from_name;
        auto prev_get_image = il2cpp::il2cpp_class_get_image;
        auto prev_img_count = il2cpp::il2cpp_image_get_class_count;
        auto prev_img_cls = il2cpp::il2cpp_image_get_class;
        auto prev_decl = il2cpp::il2cpp_class_get_declaring_type;
        auto prev_cls_name = il2cpp::il2cpp_class_get_name;
        auto prev_get_method = il2cpp::il2cpp_class_get_method_from_name;
        auto prev_ret_type = il2cpp::il2cpp_method_get_return_type;
        auto prev_type_enum = il2cpp::il2cpp_type_get_type;

        // Only expose top-level ParticleSystem via il2cpp_class_from_name so the nested-class
        // scan over il2cpp_image_get_class / il2cpp_class_get_declaring_type is exercised directly.
        il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char* ns, const char* name) -> Il2CppClass* {
            if (std::strcmp(ns, "UnityEngine") == 0 && std::strcmp(name, "ParticleSystem") == 0) return klass(ps_tok);
            return nullptr;
        };
        il2cpp::il2cpp_class_get_image = [](Il2CppClass* k) -> const Il2CppImage* {
            return k == klass(ps_tok) ? reinterpret_cast<const Il2CppImage*>(&ps_img_tok) : nullptr;
        };
        il2cpp::il2cpp_image_get_class_count = [](const Il2CppImage* img) -> size_t {
            return img == reinterpret_cast<const Il2CppImage*>(&ps_img_tok) ? 3u : 0u;
        };
        il2cpp::il2cpp_image_get_class = [](const Il2CppImage* img, size_t idx) -> const Il2CppClass* {
            if (img != reinterpret_cast<const Il2CppImage*>(&ps_img_tok)) return nullptr;
            if (idx == 0) return klass(ps_tok);
            if (idx == 1) return klass(shape_tok);
            if (idx == 2) return klass(main_tok);
            return nullptr;
        };
        il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass* k) -> Il2CppClass* {
            return (k == klass(shape_tok) || k == klass(main_tok)) ? klass(ps_tok) : nullptr;
        };
        il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* {
            if (k == klass(ps_tok)) return "ParticleSystem";
            if (k == klass(shape_tok)) return "ShapeModule";
            if (k == klass(main_tok)) return "MainModule";
            return "";
        };
        il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
            if (argc != 1 || !name) return nullptr;
            if (k == klass(shape_tok)) return reinterpret_cast<const MethodInfo*>(&class_ret_tok);
            if (k == klass(main_tok)) return reinterpret_cast<const MethodInfo*>(&intptr_ret_tok);
            return nullptr;
        };
        il2cpp::il2cpp_method_get_return_type = [](const MethodInfo* m) -> const Il2CppType* {
            return reinterpret_cast<const Il2CppType*>(m);
        };
        il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
            if (t == reinterpret_cast<const Il2CppType*>(&class_ret_tok)) return IL2CPP_TYPE_CLASS;
            return IL2CPP_TYPE_I;
        };

        auto* mesh = new render::Mesh();
        auto* mr = new render::MeshRenderer();
        auto* smr = new render::SkinnedMeshRenderer();
        auto* sp = new render::Sprite();
        auto* sr = new render::SpriteRenderer();
        auto* tex = new render::Texture2D();
        go->add_component(mr);
        go->add_component(smr);
        go->add_component(sr);
        Il2CppObject* mesh_w = wrap(mesh);
        Il2CppObject* mr_w = wrap(mr);
        Il2CppObject* smr_w = wrap(smr);
        Il2CppObject* sp_w = wrap(sp);
        Il2CppObject* sr_w = wrap(sr);
        Il2CppObject* tex_w = wrap(tex);
        Il2CppObject* tf_w = wrap(go->transform());

        ps->edit().shape.mesh_id = mesh->instance_id;
        ps->edit().shape.mesh_renderer_id = mr->instance_id;
        ps->edit().shape.skinned_mesh_renderer_id = smr->instance_id;
        ps->edit().shape.sprite_id = sp->instance_id;
        ps->edit().shape.sprite_renderer_id = sr->instance_id;
        ps->edit().shape.texture_id = tex->instance_id;
        ps->edit().main.custom_space_id = go->transform()->instance_id;

        const int handles_before = handles;
        expect(get_mesh_inj(&ps_w) == reinterpret_cast<intptr_t>(mesh_w) &&
                   get_mr_inj(&ps_w) == reinterpret_cast<intptr_t>(mr_w) &&
                   get_smr_inj(&ps_w) == reinterpret_cast<intptr_t>(smr_w) &&
                   get_sp_inj(&ps_w) == reinterpret_cast<intptr_t>(sp_w) &&
                   get_sr_inj(&ps_w) == reinterpret_cast<intptr_t>(sr_w) &&
                   get_tex_inj(&ps_w) == reinterpret_cast<intptr_t>(tex_w) && handles == handles_before,
               "Unity 2020-2022 ShapeModule *_Injected object getters return managed wrappers directly");

        const intptr_t cspace_h = get_cspace_inj(&ps_w);
        expect(cspace_h != 0 && cspace_h != reinterpret_cast<intptr_t>(tf_w) && handles == handles_before + 1,
               "Unity 6 IL2CPP_TYPE_I module *_Injected object getter returns GCHandle");

        il2cpp::il2cpp_class_from_name = prev_from_name2;
        il2cpp::il2cpp_class_get_image = prev_get_image;
        il2cpp::il2cpp_image_get_class_count = prev_img_count;
        il2cpp::il2cpp_image_get_class = prev_img_cls;
        il2cpp::il2cpp_class_get_declaring_type = prev_decl;
        il2cpp::il2cpp_class_get_name = prev_cls_name;
        il2cpp::il2cpp_class_get_method_from_name = prev_get_method;
        il2cpp::il2cpp_method_get_return_type = prev_ret_type;
        il2cpp::il2cpp_type_get_type = prev_type_enum;

        retire_object(mesh);
        retire_object(sp);
        retire_object(tex);
    }

    player::destroy_immediate(go);
}

}  // namespace

RADICAL_TEST_MAIN() {
    install_runtime();
    hide_flags();
    layers_and_tags();
    scene_name();
    hierarchy();
    child_lookup();
    parent_lookup();
    camera();
    camera_viewport();
    camera_projection();
    device_identifier();
    light_properties();
    animator();
    resource_request();
    screen_and_mask_bindings();
    sprite_override_geometry();
    canvas_layout();
    ui_assets();
    canvas_renderer();
    scene_bindings();
    transform_detach_and_gl();
    unity2020_direct_sweep();
    primitives_tags_and_mathf();
    game_object_scene_and_siblings();
    animation_clip_and_legacy_u2020();
    playables_u2020();
    particles_u2020_minmax();
    return summary("direct bindings");
}

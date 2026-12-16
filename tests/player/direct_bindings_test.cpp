// Older Unity icalls receive managed wrappers even on methods named *_Injected.
// Exercise their real signatures independently of Unity 6's span and handle bindings.
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "animation/data.h"
#include "animation/objects.h"
#include "gfx/caps.h"
#include "particles/particles.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "text/font.h"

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
    expect(find(wrap(middle), type, false) == near_camera, "parent lookup always includes the receiver");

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
    cr->cull = true;
    expect(cull(self), "renderer cull flag");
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
    Vector3 vertices[8] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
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
    upload(wrap(source), 0, 0, 3, array, 8, 0, list.size, 0);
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

    auto* abandoned = reinterpret_cast<Wrapper*>(load(nullptr, nullptr));
    expect(abandoned && abandoned->operation, "a second request owns its own operation");
    if (!abandoned) return;
    player::async_op_destroy(abandoned->operation);
    player::tick_async_scene_ops("frame 1");
    expect(handles == before, "a request destroyed while pending releases both handles exactly once");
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

}  // namespace

int main() {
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
    sprite_override_geometry();
    canvas_layout();
    ui_assets();
    canvas_renderer();
    scene_bindings();
    transform_detach_and_gl();
    return summary("direct bindings");
}

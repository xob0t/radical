// Headless player-side tests for Camera.onPreCull / onPreRender / onPostRender dispatch (player.cpp):
// 1. Static callbacks fire in Unity's per-camera order (onPreCull -> OnPreCull -> onPreRender -> OnPreRender ->
//    OnRenderObject -> onPostRender -> OnPostRender) with the camera's managed wrapper;
// 2. Null delegate fields skip managed::invoke, and UnityEngine.Camera class/field/method lookups are cached once;
// 3. Both the IL2CPP FireOn* path and the dn2cpp multicast-delegate chain path dispatch properly;
// 4. A subscriber destroying the Camera (or its GameObject) mid-dispatch stops all remaining events for that camera
//    without affecting other cameras.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "core/object.h"
#include "render/camera.h"
#include "test_env.h"
#include "player/player.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using radical::test::expect;
using radical::test::expect_eq;

void push_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x >> 24));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x));
}
void push_be64(std::vector<uint8_t>& v, uint64_t x) {
    push_be32(v, uint32_t(x >> 32));
    push_be32(v, uint32_t(x));
}
void push_le32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(uint8_t(x));
    v.push_back(uint8_t(x >> 8));
    v.push_back(uint8_t(x >> 16));
    v.push_back(uint8_t(x >> 24));
}

std::vector<uint8_t> build_empty_v22_serialized_file() {
    std::vector<uint8_t> meta;
    const char* ver = "6000.0.60f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 19);
    meta.push_back(0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    push_le32(meta, 0);
    meta.push_back(0);

    const uint64_t data_offset = 48 + meta.size();
    std::vector<uint8_t> out;
    push_be32(out, 0);
    push_be32(out, 0);
    push_be32(out, 22);
    push_be32(out, 0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    push_be32(out, uint32_t(meta.size()));
    push_be64(out, data_offset);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    return out;
}

bool write_bytes(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return f.good();
}

// ---- minimal fake IL2CPP / dn2cpp runtime ----

struct FakeClass;
struct FakeType {
    int type_enum = IL2CPP_TYPE_CLASS;
    FakeClass* klass = nullptr;
    bool byref = false;
};
struct FakeMethod {
    const char* name = "";
    FakeClass* owner = nullptr;
    bool is_instance = true;
    std::vector<const FakeType*> params;
    std::function<Il2CppObject*(void* self, void** args)> impl;
};
struct FakeField {
    const char* name = "";
    size_t offset = 0;
    Il2CppObject** static_slot = nullptr;
};
struct FakeClass {
    const char* ns = "Game";
    const char* name = "";
    const char* image_name = "Assembly-CSharp.dll";
    FakeClass* parent = nullptr;
    int32_t instance_size = 64;
    std::vector<FakeMethod> methods;
    std::vector<FakeField> fields;
};
struct FakeImage {
    const char* name = "";
};
struct FakeAssembly {
    const FakeImage* image = nullptr;
};

FakeImage g_unity_img{"UnityEngine.CoreModule.dll"};
FakeImage g_game_img{"Assembly-CSharp.dll"};
FakeImage g_mscorlib_img{"mscorlib.dll"};
FakeAssembly g_asms[3] = {{&g_unity_img}, {&g_game_img}, {&g_mscorlib_img}};
const Il2CppAssembly* g_asm_ptrs[3] = {
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[0]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[1]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[2]),
};

std::vector<FakeClass*> g_all_classes;
std::unordered_map<void*, FakeClass*> g_object_class;
std::vector<Il2CppObject*> g_gc_handles;

FakeClass g_sys_object;
FakeClass g_ue_object;
FakeClass g_ue_game_object;
FakeClass g_ue_component;
FakeClass g_ue_transform;
FakeClass g_ue_behaviour;
FakeClass g_ue_mono_behaviour;
FakeClass g_ue_camera;
FakeClass g_ue_renderer;
FakeClass g_ue_audio_listener;
FakeClass g_cam_listener;
FakeClass g_driver_script;

FakeType g_cam_param_type{IL2CPP_TYPE_CLASS, &g_ue_camera, false};

Il2CppClass* as_il2cpp(FakeClass* c) { return reinterpret_cast<Il2CppClass*>(c); }
FakeClass* as_fake(const Il2CppClass* c) { return reinterpret_cast<FakeClass*>(const_cast<Il2CppClass*>(c)); }
FakeMethod* as_method(const MethodInfo* m) { return reinterpret_cast<FakeMethod*>(const_cast<MethodInfo*>(m)); }
FakeField* as_field(FieldInfo* f) { return reinterpret_cast<FakeField*>(f); }

void register_class(FakeClass& c, const char* ns, const char* name, const char* img, FakeClass* parent = nullptr) {
    c.ns = ns;
    c.name = name;
    c.image_name = img;
    c.parent = parent;
    g_all_classes.push_back(&c);
}

void add_method(FakeClass& c, const char* name, bool is_instance, std::vector<const FakeType*> params,
                std::function<Il2CppObject*(void*, void**)> fn) {
    FakeMethod m;
    m.name = name;
    m.owner = &c;
    m.is_instance = is_instance;
    m.params = std::move(params);
    m.impl = std::move(fn);
    c.methods.push_back(std::move(m));
}

bool fake_is_subclass(const FakeClass* c, const FakeClass* base) {
    for (const FakeClass* cur = c; cur; cur = cur->parent)
        if (cur == base) return true;
    return false;
}

// ---- test state ----

constexpr int kFrames = 5;
std::vector<std::string> g_events[kFrames];
int g_camera_class_lookups = 0;
int g_camera_class_lookups_after_f0 = 0;

Il2CppObject* g_static_on_pre_cull = nullptr;
Il2CppObject* g_static_on_pre_render = nullptr;
Il2CppObject* g_static_on_post_render = nullptr;

// Non-null sentinel objects for the IL2CPP path (non-null means subscribed).
uint8_t g_sentinel_pre_cull[64] = {};
uint8_t g_sentinel_pre_render[64] = {};
uint8_t g_sentinel_post_render[64] = {};

// Fake dn2cpp MulticastDelegate layout: [object_header_size() bytes][void* target][void* method][Il2CppObject* prev].
struct FakeDn2cppDelegate {
    alignas(16) uint8_t bytes[64] = {};
    Il2CppObject* as_obj() { return reinterpret_cast<Il2CppObject*>(bytes); }
    void init(void* target, void* method_fn, Il2CppObject* prev) {
        const size_t hdr = managed::object_header_size();
        *reinterpret_cast<void**>(bytes + hdr) = target;
        *reinterpret_cast<void**>(bytes + hdr + sizeof(void*)) = method_fn;
        *reinterpret_cast<Il2CppObject**>(bytes + hdr + 2 * sizeof(void*)) = prev;
    }
};

FakeDn2cppDelegate g_del_pre_cull_1, g_del_pre_cull_2;
FakeDn2cppDelegate g_del_pre_render_1, g_del_post_render_1;

Camera* g_cam_a = nullptr;
Camera* g_cam_b = nullptr;
int g_frame_idx = -1;

std::string cam_name_of_wrapper(void* wrapper) {
    Object* o = object_from_ptr(managed::cached_ptr(static_cast<Il2CppObject*>(wrapper)));
    auto* cam = dynamic_cast<Camera*>(o);
    if (!cam || cam->is_destroyed()) return "destroyed";
    return cam->game_object ? std::string(cam->game_object->name) : std::string("(no-go)");
}

std::string mb_go_name(void* self) {
    Object* o = object_from_ptr(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
    auto* mb = dynamic_cast<MonoBehaviour*>(o);
    return (mb && mb->game_object) ? std::string(mb->game_object->name) : std::string("?");
}

void record(const std::string& ev) {
    if (g_frame_idx >= 0 && g_frame_idx < kFrames) g_events[g_frame_idx].push_back(ev);
}

std::string join(const std::vector<std::string>& v) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += ",";
        out += v[i];
    }
    return out;
}

// dn2cpp static delegate targets: f_method takes the (unused, null) target first, as dn2cpp's dgadap_* adapters do.
void dn2cpp_pre_cull_sub1(void* /*target*/, Il2CppObject* cam_wrapper) {
    const std::string name = cam_name_of_wrapper(cam_wrapper);
    record(name + ":dn.onPreCull1");
    if (g_frame_idx == 3 && name == "CamA") {
        // Destroy CamA component mid-PreCull: must stop remaining callbacks for CamA only.
        player::destroy_immediate(g_cam_a);
    }
}

void dn2cpp_pre_cull_sub2(void* /*target*/, Il2CppObject* cam_wrapper) {
    record(cam_name_of_wrapper(cam_wrapper) + ":dn.onPreCull2");
}

void dn2cpp_pre_render_sub1(void* /*target*/, Il2CppObject* cam_wrapper) {
    record(cam_name_of_wrapper(cam_wrapper) + ":dn.onPreRender");
    // Direct dn2cpp delegates throw through C++. Both cameras on frame 2 and CamB on frame 3
    // must contribute to the same report entry without preventing the next camera message.
    throw 1;
}

void dn2cpp_post_render_sub1(void* /*target*/, Il2CppObject* cam_wrapper) {
    record(cam_name_of_wrapper(cam_wrapper) + ":dn.onPostRender");
}

void* fake_array_data_ptr(Il2CppArray*) { return nullptr; }

void on_driver_update() {
    g_frame_idx = player::state.frame_count - 1;
    if (g_frame_idx == 0) {
        // Frame 0: IL2CPP path, all three delegates subscribed.
        il2cpp::il2cpp_array_data_ptr = nullptr;
        g_static_on_pre_cull = reinterpret_cast<Il2CppObject*>(g_sentinel_pre_cull);
        g_static_on_pre_render = reinterpret_cast<Il2CppObject*>(g_sentinel_pre_render);
        g_static_on_post_render = reinterpret_cast<Il2CppObject*>(g_sentinel_post_render);
    } else if (g_frame_idx == 1) {
        // Frame 1: IL2CPP path, all delegates null (FireOn* must be skipped; lookups must stay cached).
        g_camera_class_lookups_after_f0 = g_camera_class_lookups;
        il2cpp::il2cpp_array_data_ptr = nullptr;
        g_static_on_pre_cull = nullptr;
        g_static_on_pre_render = nullptr;
        g_static_on_post_render = nullptr;
    } else if (g_frame_idx == 2 || g_frame_idx == 3) {
        // Frames 2 & 3: dn2cpp multicast delegate path. Frame 3 destroys CamA inside dn.onPreCull1.
        il2cpp::il2cpp_array_data_ptr = fake_array_data_ptr;
        g_del_pre_cull_1.init(nullptr, reinterpret_cast<void*>(&dn2cpp_pre_cull_sub1), nullptr);
        g_del_pre_cull_2.init(nullptr, reinterpret_cast<void*>(&dn2cpp_pre_cull_sub2), g_del_pre_cull_1.as_obj());
        g_del_pre_render_1.init(nullptr, reinterpret_cast<void*>(&dn2cpp_pre_render_sub1), nullptr);
        g_del_post_render_1.init(nullptr, reinterpret_cast<void*>(&dn2cpp_post_render_sub1), nullptr);
        g_static_on_pre_cull = g_del_pre_cull_2.as_obj();
        g_static_on_pre_render = g_del_pre_render_1.as_obj();
        g_static_on_post_render = g_del_post_render_1.as_obj();
    } else if (g_frame_idx == 4) {
        // Frame 4: IL2CPP path, subscriber destroys CamB's GameObject inside FireOnPreRender.
        il2cpp::il2cpp_array_data_ptr = nullptr;
        g_static_on_pre_cull = reinterpret_cast<Il2CppObject*>(g_sentinel_pre_cull);
        g_static_on_pre_render = reinterpret_cast<Il2CppObject*>(g_sentinel_pre_render);
        g_static_on_post_render = reinterpret_cast<Il2CppObject*>(g_sentinel_post_render);
    }
}

GameObject* make_go(const char* name) {
    auto* go = new GameObject();
    go->name = name;
    go->managed_class = as_il2cpp(&g_ue_game_object);
    go->scene_handle = player::active_scene_handle();
    auto* t = new Transform();
    t->managed_class = as_il2cpp(&g_ue_transform);
    go->add_component(t);
    go->set_active_self(true);
    return go;
}

Camera* spawn_camera_with_listener(const char* name, float depth) {
    GameObject* go = make_go(name);
    auto* cam = new Camera();
    cam->managed_class = as_il2cpp(&g_ue_camera);
    cam->depth = depth;
    go->add_component(cam);
    MonoBehaviour* mb = player::create_script(go, as_il2cpp(&g_cam_listener));
    mb->enabled = false;
    player::set_behaviour_enabled(mb, true);
    return cam;
}

void on_scene_loaded(int32_t) {
    static bool built = false;
    if (built) return;
    built = true;

    GameObject* driver_go = make_go("Driver");
    MonoBehaviour* driver = player::create_script(driver_go, as_il2cpp(&g_driver_script));
    driver->enabled = false;
    player::set_behaviour_enabled(driver, true);

    g_cam_a = spawn_camera_with_listener("CamA", 0.0f);
    g_cam_b = spawn_camera_with_listener("CamB", 1.0f);
}

void install_fake_runtime() {
    register_class(g_sys_object, "System", "Object", "mscorlib.dll", nullptr);
    register_class(g_ue_object, "UnityEngine", "Object", "UnityEngine.CoreModule.dll", &g_sys_object);
    register_class(g_ue_game_object, "UnityEngine", "GameObject", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_component, "UnityEngine", "Component", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_transform, "UnityEngine", "Transform", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_behaviour, "UnityEngine", "Behaviour", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_mono_behaviour, "UnityEngine", "MonoBehaviour", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_camera, "UnityEngine", "Camera", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_renderer, "UnityEngine", "Renderer", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_audio_listener, "UnityEngine", "AudioListener", "UnityEngine.CoreModule.dll", &g_ue_behaviour);

    g_ue_object.fields.push_back({"m_CachedPtr", 16, nullptr});

    g_ue_camera.fields.push_back({"onPreCull", 0, &g_static_on_pre_cull});
    g_ue_camera.fields.push_back({"onPreRender", 0, &g_static_on_pre_render});
    g_ue_camera.fields.push_back({"onPostRender", 0, &g_static_on_post_render});

    add_method(g_ue_camera, "FireOnPreCull", false, {&g_cam_param_type}, [](void*, void** args) -> Il2CppObject* {
        record(cam_name_of_wrapper(args[0]) + ":cb.onPreCull");
        return nullptr;
    });
    add_method(g_ue_camera, "FireOnPreRender", false, {&g_cam_param_type}, [](void*, void** args) -> Il2CppObject* {
        const std::string name = cam_name_of_wrapper(args[0]);
        record(name + ":cb.onPreRender");
        if (g_frame_idx == 4 && name == "CamB" && g_cam_b && g_cam_b->game_object) {
            player::destroy_immediate(g_cam_b->game_object);
        }
        return nullptr;
    });
    add_method(g_ue_camera, "FireOnPostRender", false, {&g_cam_param_type}, [](void*, void** args) -> Il2CppObject* {
        record(cam_name_of_wrapper(args[0]) + ":cb.onPostRender");
        return nullptr;
    });

    register_class(g_cam_listener, "Game", "CamListener", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_cam_listener, "OnPreCull", true, {}, [](void* self, void**) -> Il2CppObject* {
        record(mb_go_name(self) + ":mb.OnPreCull");
        return nullptr;
    });
    add_method(g_cam_listener, "OnPreRender", true, {}, [](void* self, void**) -> Il2CppObject* {
        record(mb_go_name(self) + ":mb.OnPreRender");
        return nullptr;
    });
    add_method(g_cam_listener, "OnRenderObject", true, {}, [](void* self, void**) -> Il2CppObject* {
        record(mb_go_name(self) + ":mb.OnRenderObject");
        return nullptr;
    });
    add_method(g_cam_listener, "OnPostRender", true, {}, [](void* self, void**) -> Il2CppObject* {
        record(mb_go_name(self) + ":mb.OnPostRender");
        return nullptr;
    });

    register_class(g_driver_script, "Game", "Driver", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_driver_script, "Update", true, {}, [](void*, void**) -> Il2CppObject* {
        on_driver_update();
        return nullptr;
    });

    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* {
        static int d = 0;
        return reinterpret_cast<Il2CppDomain*>(&d);
    };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        if (size) *size = 3;
        return g_asm_ptrs;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly* a) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(reinterpret_cast<const FakeAssembly*>(a)->image);
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage* img) -> const char* {
        return img ? reinterpret_cast<const FakeImage*>(img)->name : "";
    };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage* img, const char* ns, const char* name) -> Il2CppClass* {
        if (ns && name && std::strcmp(ns, "UnityEngine") == 0 && std::strcmp(name, "Camera") == 0)
            g_camera_class_lookups++;
        const char* iname = reinterpret_cast<const FakeImage*>(img)->name;
        for (FakeClass* c : g_all_classes)
            if (std::strcmp(c->image_name, iname) == 0 && std::strcmp(c->ns, ns) == 0 &&
                std::strcmp(c->name, name) == 0)
                return as_il2cpp(c);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->name : ""; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->ns : ""; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_il2cpp(as_fake(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t ? as_il2cpp(reinterpret_cast<const FakeType*>(t)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_get_image = [](Il2CppClass* k) -> const Il2CppImage* {
        if (!k) return nullptr;
        const char* n = as_fake(k)->image_name;
        if (std::strcmp(n, g_unity_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_unity_img);
        if (std::strcmp(n, g_mscorlib_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_mscorlib_img);
        return reinterpret_cast<const Il2CppImage*>(&g_game_img);
    };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
        return fake_is_subclass(as_fake(k), as_fake(base));
    };
    il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
        return k ? as_fake(k)->instance_size : 16;
    };
    il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
        const uintptr_t i = reinterpret_cast<uintptr_t>(*iter);
        if (!k || i >= as_fake(k)->methods.size()) return nullptr;
        *iter = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<const MethodInfo*>(&as_fake(k)->methods[i]);
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
        if (!k) return nullptr;
        for (FakeMethod& m : as_fake(k)->methods)
            if (std::strcmp(m.name, name) == 0 && (argc < 0 || int(m.params.size()) == argc))
                return reinterpret_cast<const MethodInfo*>(&m);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
        const uintptr_t i = reinterpret_cast<uintptr_t>(*iter);
        if (!k || i >= as_fake(k)->fields.size()) return nullptr;
        *iter = reinterpret_cast<void*>(i + 1);
        return reinterpret_cast<FieldInfo*>(&as_fake(k)->fields[i]);
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        if (!k) return nullptr;
        for (FakeField& f : as_fake(k)->fields)
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        return nullptr;
    };
    il2cpp::il2cpp_field_get_name = [](FieldInfo* f) -> const char* { return f ? as_field(f)->name : ""; };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t { return f ? as_field(f)->offset : 0; };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo*) -> int { return 0; };
    il2cpp::il2cpp_field_get_type = [](FieldInfo*) -> const Il2CppType* { return nullptr; };
    il2cpp::il2cpp_field_static_get_value = [](FieldInfo* f, void* out) {
        if (!out) return;
        Il2CppObject* val = (f && as_field(f)->static_slot) ? *as_field(f)->static_slot : nullptr;
        *reinterpret_cast<Il2CppObject**>(out) = val;
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const FakeType*>(t)->type_enum : IL2CPP_TYPE_CLASS;
    };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) -> bool {
        return t && reinterpret_cast<const FakeType*>(t)->byref;
    };
    il2cpp::il2cpp_type_get_name = [](const Il2CppType*) -> char* {
        char* s = static_cast<char*>(std::malloc(2));
        s[0] = '?';
        s[1] = 0;
        return s;
    };
    il2cpp::il2cpp_free = [](void* p) { std::free(p); };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* { return m ? as_method(m)->name : ""; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
        return m ? as_il2cpp(as_method(m)->owner) : nullptr;
    };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
        return m ? uint32_t(as_method(m)->params.size()) : 0;
    };
    il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t i) -> const Il2CppType* {
        return reinterpret_cast<const Il2CppType*>(as_method(m)->params[i]);
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo* m) -> bool { return m && as_method(m)->is_instance; };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) -> Il2CppObject* {
        const size_t sz = (k && as_fake(k)->instance_size > 0) ? size_t(as_fake(k)->instance_size) : 64;
        void* o = std::calloc(1, sz);
        g_object_class[o] = const_cast<FakeClass*>(as_fake(k));
        return static_cast<Il2CppObject*>(o);
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) -> Il2CppClass* {
        auto it = g_object_class.find(o);
        return it == g_object_class.end() ? nullptr : as_il2cpp(it->second);
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t sz) -> void* { return std::calloc(1, sz); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> void* {
        g_gc_handles.push_back(obj);
        return reinterpret_cast<void*>(g_gc_handles.size());
    };
    il2cpp::il2cpp_gchandle_free = [](void* h) {
        const size_t idx = reinterpret_cast<size_t>(h);
        if (idx > 0 && idx <= g_gc_handles.size()) g_gc_handles[idx - 1] = nullptr;
    };
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** args,
                                       Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        const FakeMethod* fm = as_method(m);
        return (fm && fm->impl) ? fm->impl(obj, args) : nullptr;
    };

    expect(managed::init(), "managed::init succeeds with fake IL2CPP table");
}

}  // namespace

RADICAL_TEST_MAIN() {
    radical::test::set_env("RADICAL_FIXED_DT", "1");
    radical::test::set_env("RADICAL_AUDIO", "null");
    radical::test::set_env("RADICAL_WINDOW", "hidden");

    install_fake_runtime();

    radical::test::TempDir tmp("camera_events_test");
    const std::vector<uint8_t> empty_sf = build_empty_v22_serialized_file();
    expect(write_bytes((tmp.path() / "globalgamemanagers").string(), empty_sf), "wrote synthetic globalgamemanagers");
    expect(write_bytes((tmp.path() / "level0").string(), empty_sf), "wrote synthetic level0");
    expect(assets::open(tmp.string(), ""), "assets::open opens synthetic empty scene");

    player::set_scene_loaded_observer_for_test(on_scene_loaded);
    player::Options opts;
    opts.frames = kFrames;
    opts.data_dir = tmp.string();
    opts.work_dir = tmp.string();
    opts.sandbox_dir = tmp.string();
    opts.report_path = (tmp.path() / "icall-report.txt").string();
    const int rc = player::run(opts);
    player::set_scene_loaded_observer_for_test(nullptr);
    expect_eq(rc, 0, "player::run completed 5 deterministic frames");

    // Frame 0: IL2CPP static callbacks fire in exact Unity order with camera wrapper, interleaved with MonoBehaviour hooks.
    expect_eq(join(g_events[0]),
              std::string("CamA:cb.onPreCull,CamA:mb.OnPreCull,CamA:cb.onPreRender,CamA:mb.OnPreRender,"
                          "CamA:mb.OnRenderObject,CamB:mb.OnRenderObject,CamA:cb.onPostRender,CamA:mb.OnPostRender,"
                          "CamB:cb.onPreCull,CamB:mb.OnPreCull,CamB:cb.onPreRender,CamB:mb.OnPreRender,"
                          "CamA:mb.OnRenderObject,CamB:mb.OnRenderObject,CamB:cb.onPostRender,CamB:mb.OnPostRender"),
              "frame 0 IL2CPP Camera.onPreCull/onPreRender/onPostRender fire in Unity order for both cameras");

    // Frame 1: null static delegates skip FireOn* managed::invoke completely, while MonoBehaviour messages still fire.
    expect_eq(join(g_events[1]),
              std::string("CamA:mb.OnPreCull,CamA:mb.OnPreRender,CamA:mb.OnRenderObject,CamB:mb.OnRenderObject,"
                          "CamA:mb.OnPostRender,CamB:mb.OnPreCull,CamB:mb.OnPreRender,CamA:mb.OnRenderObject,"
                          "CamB:mb.OnRenderObject,CamB:mb.OnPostRender"),
              "frame 1 null Camera.onPreCull/onPreRender/onPostRender skip FireOn* invocation");

    // UnityEngine.Camera lookup must be cached across frames (no per-camera / per-frame il2cpp_class_from_name scan).
    expect_eq(g_camera_class_lookups, g_camera_class_lookups_after_f0,
              "UnityEngine.Camera class lookup is cached after first frame");

    // Frame 2: dn2cpp multicast delegate chain dispatches subscribers in chain order.
    expect_eq(join(g_events[2]),
              std::string("CamA:dn.onPreCull1,CamA:dn.onPreCull2,CamA:mb.OnPreCull,CamA:dn.onPreRender,"
                          "CamA:mb.OnPreRender,CamA:mb.OnRenderObject,CamB:mb.OnRenderObject,CamA:dn.onPostRender,"
                          "CamA:mb.OnPostRender,"
                          "CamB:dn.onPreCull1,CamB:dn.onPreCull2,CamB:mb.OnPreCull,CamB:dn.onPreRender,"
                          "CamB:mb.OnPreRender,CamA:mb.OnRenderObject,CamB:mb.OnRenderObject,CamB:dn.onPostRender,"
                          "CamB:mb.OnPostRender"),
              "frame 2 dn2cpp multicast Camera callbacks fire in order for both cameras");

    // Frame 3: dn.onPreCull1 destroys CamA -> CamA's MB.OnPreCull, PreRender, RenderObject, PostRender do not run;
    // CamB still renders normally. (dn.onPreCull2 is in the same C# multicast chain and sees the destroyed wrapper.)
    expect_eq(join(g_events[3]),
              std::string("CamA:dn.onPreCull1,destroyed:dn.onPreCull2,"
                          "CamB:dn.onPreCull1,CamB:dn.onPreCull2,CamB:mb.OnPreCull,CamB:dn.onPreRender,"
                          "CamB:mb.OnPreRender,CamA:mb.OnRenderObject,CamB:mb.OnRenderObject,CamB:dn.onPostRender,"
                          "CamB:mb.OnPostRender"),
              "frame 3 destroying CamA in Camera.onPreCull stops remaining dispatch for CamA while CamB runs");

    // Frame 4: CamA is gone; CamB's GameObject is destroyed in Camera.onPreRender -> stops remaining CamB dispatch.
    expect_eq(join(g_events[4]),
              std::string("CamB:cb.onPreCull,CamB:mb.OnPreCull,CamB:cb.onPreRender"),
              "frame 4 destroying CamB's GameObject in Camera.onPreRender stops remaining dispatch for CamB");

    const auto& errors = managed::exceptions();
    expect(errors.size() == 1 && errors[0].first_where == "Camera.FireOnPreRender" && errors[0].count == 3,
           "direct delegate exceptions are counted by callback across cameras and frames");
    return radical::test::summary("camera_events");
}

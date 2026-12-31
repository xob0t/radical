// Headless tests of Object.Instantiate, [RequireComponent] and graveyard deferral during nested callbacks,
// linked against the whole runtime with a minimal fake IL2CPP table (no managed binary loaded):
// - deep hierarchy cloning: "(Clone)" only on root, Transform/RectTransform/Camera/PlayableDirector/MonoBehaviour
//   properties, child links, Instantiate(Component), destroyed source returns null;
// - internal reference remapping: managed ObjectRef fields and arrays remap internal hierarchy references while
//   leaving external references pointing to originals; PlayableDirector native scene bindings & exposed references
//   remap internal instance IDs; Awake/OnEnable execution order and inactive-hierarchy suppression;
// - worldPositionStays (instantiateInWorldSpace) true vs false and explicit world position/rotation overloads;
// - [RequireComponent]: direct, inherited, already-present no-duplicate, transitive chain, cycle termination,
//   abstract requirement skip, duplicate-singleton Awake self-destroy, Transform -> RectTransform upgrade;
// - graveyard deferral: DestroyImmediate re-entrancy safety, OnDisable-before-OnDestroy ordering, objects staying
//   alive in the graveyard during nested managed callbacks (including scene unload at dispatch_depth > 0) until
//   flush_graveyard(), Instantiate self-destroy in Awake, deferred Destroy vs DestroyImmediate, persistent asset guard.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "assets/managed_fields.h"
#include "core/object.h"
#include "particles/particles.h"
#include "physics2d/physics2d.h"
#include "player/director.h"
#include "player/player.h"
#include "render/camera.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/io.h"
#include "test_assert.h"
#include "test_runner.h"

namespace radical::assets {
void reset_engine_class_cache_for_test();
}  // namespace radical::assets

namespace {

using namespace radical;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;

// ---- minimal fake IL2CPP runtime ----

struct FakeClass;

struct FakeType {
    int type_enum = IL2CPP_TYPE_CLASS;
    FakeClass* klass = nullptr;
    bool byref = false;
};

struct FakeMethod {
    const char* name = "";
    FakeClass* owner = nullptr;
    std::vector<const FakeType*> params;
    std::function<Il2CppObject*(void* self, void** args)> impl;
};

struct FakeField {
    const char* name = "";
    size_t offset = 0;
    int flags = 0x0006;  // FIELD_ATTRIBUTE_PUBLIC
    const FakeType* type = nullptr;
};

struct FakeClass {
    const char* ns = "Game";
    const char* name = "";
    const char* image_name = "Assembly-CSharp.dll";
    FakeClass* parent = nullptr;
    FakeClass* element_class = nullptr;
    bool is_valuetype = false;
    bool is_abstract = false;
    int flags = 0;
    int32_t instance_size = 128;
    int32_t array_elem_size = int32_t(sizeof(void*));
    FakeType self_type{};
    std::vector<FakeMethod> methods;
    std::vector<FakeField> fields;
    std::vector<FakeClass*> require_components;
};

struct FakeArray {
    FakeClass* klass = nullptr;
    uintptr_t length = 0;
    void* elems[1];  // flexible
};

struct FakeImage {
    const char* name = "";
};

FakeImage g_unity_image{"UnityEngine.CoreModule.dll"};
FakeImage g_game_image{"Assembly-CSharp.dll"};
FakeImage g_mscorlib_image{"mscorlib.dll"};

struct FakeAssembly {
    const FakeImage* image = nullptr;
};
FakeAssembly g_assemblies_arr[3] = {{&g_unity_image}, {&g_game_image}, {&g_mscorlib_image}};
const Il2CppAssembly* g_assembly_ptrs[3] = {
    reinterpret_cast<const Il2CppAssembly*>(&g_assemblies_arr[0]),
    reinterpret_cast<const Il2CppAssembly*>(&g_assemblies_arr[1]),
    reinterpret_cast<const Il2CppAssembly*>(&g_assemblies_arr[2]),
};

std::vector<FakeClass*> g_all_classes;
std::unordered_map<const void*, FakeClass*> g_object_class;
std::vector<void*> g_gc_handles;  // index + 1 == handle

FakeClass* as_fake(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
const FakeClass* as_fake(const Il2CppClass* k) { return reinterpret_cast<const FakeClass*>(k); }
Il2CppClass* as_il2cpp(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }
const FakeMethod* as_method(const MethodInfo* m) { return reinterpret_cast<const FakeMethod*>(m); }
FakeField* as_field(FieldInfo* f) { return reinterpret_cast<FakeField*>(f); }

// Core engine fake classes
FakeClass g_sys_object;
FakeClass g_sys_int32;
FakeClass g_ue_object;
FakeClass g_ue_game_object;
FakeClass g_ue_game_object_array;
FakeClass g_ue_component;
FakeClass g_ue_transform;
FakeClass g_ue_rect_transform;
FakeClass g_ue_behaviour;
FakeClass g_ue_mono_behaviour;
FakeClass g_ue_scriptable_object;
FakeClass g_ue_camera;
FakeClass g_ue_audio_listener;
FakeClass g_ue_renderer;
FakeClass g_ue_particle_system;
FakeClass g_ue_particle_system_renderer;
FakeClass g_ue_require_component;
FakeClass g_ue_serialize_field;

// Layout for RequireComponent fake instances: m_Type0/1/2 at offsets 16, 24, 32 (each holds FakeClass*).
struct FakeRequireAttr {
    uint8_t header[16];
    FakeClass* type0;
    FakeClass* type1;
    FakeClass* type2;
};

// Layout for NodeScript managed instances (m_CachedPtr at offset 0 via UnityEngine.Object).
struct NodeScriptData {
    intptr_t cached_ptr;       // offset 0 (m_CachedPtr)
    intptr_t pad;              // offset 8
    int32_t value;             // offset 16
    int32_t pad2;              // offset 20
    Il2CppObject* sibling_go;  // offset 24
    Il2CppObject* self_ref;    // offset 32
    Il2CppObject* child_comp;  // offset 40
    Il2CppObject* external_go; // offset 48
    Il2CppArray* refs_array;   // offset 56
};

FakeClass g_node_script;
FakeClass g_req_a;
FakeClass g_req_b;
FakeClass g_needs_a;
FakeClass g_derived_needs_a;
FakeClass g_needs_b;
FakeClass g_cycle_a;
FakeClass g_cycle_b;
FakeClass g_abstract_req;
FakeClass g_needs_abstract;
FakeClass g_self_destroy_awake;
FakeClass g_destroy_observer;
FakeClass g_unload_in_callback;
FakeClass g_reparent_and_destroy_on_enable;
FakeClass g_destroy_ps_and_enable_child_on_enable;
FakeClass g_trigger_stay_listener;
FakeClass g_trigger_enter_adds_stay;
FakeClass g_trigger_stay_adds_stay;

std::vector<std::string> g_events;
bool g_needs_a_saw_req_a_in_awake = false;
GameObject* g_nested_destroy_target = nullptr;
int32_t g_nested_unload_scene = 0;
size_t g_graveyard_during_nested_unload = 0;
int g_dispatch_depth_during_nested_unload = 0;
GameObject* g_reparent_child = nullptr;
GameObject* g_reparent_target = nullptr;
PlayableDirector* g_unrelated_director = nullptr;
particles::ParticleSystem* g_sub_emitter_root_ps = nullptr;
GameObject* g_sub_emitter_child = nullptr;
bool g_sub_emitter_reconciled_before_on_enable = false;
int g_trigger_stay_calls = 0;
int g_trigger_enter_calls = 0;
int g_trigger_exit_calls = 0;
GameObject* g_add_stay_target_in_enter = nullptr;

FakeArray* make_fake_array(FakeClass* arr_class, size_t len) {
    size_t bytes = sizeof(FakeArray) + (len > 0 ? (len - 1) * sizeof(void*) : 0);
    auto* a = static_cast<FakeArray*>(std::calloc(1, bytes));
    a->klass = arr_class;
    a->length = len;
    g_object_class[a] = arr_class;
    return a;
}

void register_class(FakeClass& c, const char* ns, const char* name, const char* img, FakeClass* parent,
                    int type_enum = IL2CPP_TYPE_CLASS) {
    c.ns = ns;
    c.name = name;
    c.image_name = img;
    c.parent = parent;
    c.self_type.type_enum = type_enum;
    c.self_type.klass = &c;
    g_all_classes.push_back(&c);
}

void add_method(FakeClass& c, const char* name, std::function<Il2CppObject*(void*, void**)> impl) {
    FakeMethod m;
    m.name = name;
    m.owner = &c;
    m.impl = std::move(impl);
    c.methods.push_back(std::move(m));
}

bool fake_is_subclass(const FakeClass* k, const FakeClass* base) {
    for (const FakeClass* cur = k; cur; cur = cur->parent)
        if (cur == base) return true;
    return false;
}

void install_fake_runtime() {
    register_class(g_sys_object, "System", "Object", "mscorlib.dll", nullptr);
    g_sys_object.instance_size = 16;
    register_class(g_sys_int32, "System", "Int32", "mscorlib.dll", nullptr, IL2CPP_TYPE_I4);
    g_sys_int32.is_valuetype = true;

    register_class(g_ue_object, "UnityEngine", "Object", "UnityEngine.CoreModule.dll", &g_sys_object);
    g_ue_object.fields.push_back({"m_CachedPtr", 0, 0x0001, nullptr});

    register_class(g_ue_game_object, "UnityEngine", "GameObject", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_game_object_array, "UnityEngine", "GameObject[]", "UnityEngine.CoreModule.dll", &g_sys_object,
                   IL2CPP_TYPE_SZARRAY);
    g_ue_game_object_array.element_class = &g_ue_game_object;

    register_class(g_ue_component, "UnityEngine", "Component", "UnityEngine.CoreModule.dll", &g_ue_object);
    register_class(g_ue_transform, "UnityEngine", "Transform", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_rect_transform, "UnityEngine", "RectTransform", "UnityEngine.CoreModule.dll", &g_ue_transform);
    register_class(g_ue_behaviour, "UnityEngine", "Behaviour", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_mono_behaviour, "UnityEngine", "MonoBehaviour", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_scriptable_object, "UnityEngine", "ScriptableObject", "UnityEngine.CoreModule.dll",
                   &g_ue_object);
    register_class(g_ue_camera, "UnityEngine", "Camera", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_audio_listener, "UnityEngine", "AudioListener", "UnityEngine.CoreModule.dll", &g_ue_behaviour);
    register_class(g_ue_renderer, "UnityEngine", "Renderer", "UnityEngine.CoreModule.dll", &g_ue_component);
    register_class(g_ue_particle_system, "UnityEngine", "ParticleSystem", "UnityEngine.CoreModule.dll",
                   &g_ue_component);
    register_class(g_ue_particle_system_renderer, "UnityEngine", "ParticleSystemRenderer",
                   "UnityEngine.CoreModule.dll", &g_ue_renderer);

    register_class(g_ue_require_component, "UnityEngine", "RequireComponent", "UnityEngine.CoreModule.dll",
                   &g_sys_object);
    g_ue_require_component.fields.push_back({"m_Type0", offsetof(FakeRequireAttr, type0), 0x0006, nullptr});
    g_ue_require_component.fields.push_back({"m_Type1", offsetof(FakeRequireAttr, type1), 0x0006, nullptr});
    g_ue_require_component.fields.push_back({"m_Type2", offsetof(FakeRequireAttr, type2), 0x0006, nullptr});

    register_class(g_ue_serialize_field, "UnityEngine", "SerializeField", "UnityEngine.CoreModule.dll", &g_sys_object);

    // NodeScript: serialized fields + Awake/OnEnable logging
    register_class(g_node_script, "Game", "NodeScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_node_script.instance_size = sizeof(NodeScriptData);
    g_node_script.fields.push_back({"value", offsetof(NodeScriptData, value), 0x0006, &g_sys_int32.self_type});
    g_node_script.fields.push_back(
        {"sibling_go", offsetof(NodeScriptData, sibling_go), 0x0006, &g_ue_game_object.self_type});
    g_node_script.fields.push_back(
        {"self_ref", offsetof(NodeScriptData, self_ref), 0x0006, &g_node_script.self_type});
    g_node_script.fields.push_back(
        {"child_comp", offsetof(NodeScriptData, child_comp), 0x0006, &g_node_script.self_type});
    g_node_script.fields.push_back(
        {"external_go", offsetof(NodeScriptData, external_go), 0x0006, &g_ue_game_object.self_type});
    g_node_script.fields.push_back(
        {"refs_array", offsetof(NodeScriptData, refs_array), 0x0006, &g_ue_game_object_array.self_type});
    add_method(g_node_script, "Awake", [](void* self, void**) -> Il2CppObject* {
        auto* mb = object_cast<MonoBehaviour>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        if (mb && mb->game_object) g_events.push_back("Awake:" + mb->game_object->name);
        return nullptr;
    });
    add_method(g_node_script, "OnEnable", [](void* self, void**) -> Il2CppObject* {
        auto* mb = object_cast<MonoBehaviour>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        if (mb && mb->game_object) g_events.push_back("OnEnable:" + mb->game_object->name);
        return nullptr;
    });

    // [RequireComponent] test classes
    register_class(g_req_a, "Game", "ReqA", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_req_a, "Awake", [](void*, void**) -> Il2CppObject* {
        g_events.push_back("Awake:ReqA");
        return nullptr;
    });

    register_class(g_req_b, "Game", "ReqB", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_req_b.require_components = {&g_req_a};
    add_method(g_req_b, "Awake", [](void*, void**) -> Il2CppObject* {
        g_events.push_back("Awake:ReqB");
        return nullptr;
    });

    register_class(g_needs_a, "Game", "NeedsA", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_needs_a.require_components = {&g_req_a};
    add_method(g_needs_a, "Awake", [](void* self, void**) -> Il2CppObject* {
        g_events.push_back("Awake:NeedsA");
        auto* mb = object_cast<MonoBehaviour>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        if (mb && mb->game_object)
            g_needs_a_saw_req_a_in_awake = player::get_component(mb->game_object, as_il2cpp(&g_req_a)) != nullptr;
        return nullptr;
    });

    register_class(g_derived_needs_a, "Game", "DerivedNeedsA", "Assembly-CSharp.dll", &g_needs_a);

    register_class(g_needs_b, "Game", "NeedsB", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_needs_b.require_components = {&g_req_b};
    add_method(g_needs_b, "Awake", [](void*, void**) -> Il2CppObject* {
        g_events.push_back("Awake:NeedsB");
        return nullptr;
    });

    register_class(g_cycle_a, "Game", "CycleA", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    register_class(g_cycle_b, "Game", "CycleB", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_cycle_a.require_components = {&g_cycle_b};
    g_cycle_b.require_components = {&g_cycle_a};

    register_class(g_abstract_req, "Game", "AbstractReq", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_abstract_req.is_abstract = true;
    register_class(g_needs_abstract, "Game", "NeedsAbstract", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    g_needs_abstract.require_components = {&g_abstract_req};

    // Self-destroying Awake (duplicate singleton pattern)
    register_class(g_self_destroy_awake, "Game", "SelfDestroyAwake", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_self_destroy_awake, "Awake", [](void* self, void**) -> Il2CppObject* {
        auto* mb = object_cast<MonoBehaviour>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        g_events.push_back("SelfDestroy:Awake");
        if (mb) player::destroy_immediate(mb);
        return nullptr;
    });
    add_method(g_self_destroy_awake, "OnDestroy", [](void*, void**) -> Il2CppObject* {
        g_events.push_back("SelfDestroy:OnDestroy");
        return nullptr;
    });

    // Observer for DestroyImmediate re-entrancy and OnDisable-before-OnDestroy ordering
    register_class(g_destroy_observer, "Game", "DestroyObserver", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_destroy_observer, "OnDisable", [](void* self, void**) -> Il2CppObject* {
        auto* mb = object_cast<MonoBehaviour>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        if (mb && mb->game_object) {
            g_events.push_back("OnDisable:" + mb->game_object->name);
            // Attempt re-entrant DestroyImmediate on self, parent, and an external target during OnDisable.
            player::destroy_immediate(mb);
            player::destroy_immediate(mb->game_object);
            if (g_nested_destroy_target) {
                GameObject* t = g_nested_destroy_target;
                g_nested_destroy_target = nullptr;
                player::destroy_immediate(t);
            }
        }
        return nullptr;
    });
    add_method(g_destroy_observer, "OnDestroy", [](void* self, void**) -> Il2CppObject* {
        auto* mb = object_cast<MonoBehaviour>(managed::cached_ptr(static_cast<Il2CppObject*>(self)));
        if (mb && mb->game_object) {
            g_events.push_back("OnDestroy:" + mb->game_object->name);
            player::destroy_immediate(mb->game_object);
        }
        return nullptr;
    });

    // Triggers scene unload inside a managed callback to verify graveyard deferral at dispatch_depth > 0.
    register_class(g_unload_in_callback, "Game", "UnloadInCallback", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_unload_in_callback, "Awake", [](void*, void**) -> Il2CppObject* {
        g_dispatch_depth_during_nested_unload = managed::dispatch_depth();
        if (g_nested_unload_scene > 0) {
            player::unload_scene_runtime(g_nested_unload_scene);
            g_graveyard_during_nested_unload = graveyard_size();
        }
        return nullptr;
    });

    // Reparents a director child to an active parent and destroys an unrelated PlayableDirector inside OnEnable.
    register_class(g_reparent_and_destroy_on_enable, "Game", "ReparentAndDestroyOnEnable", "Assembly-CSharp.dll",
                   &g_ue_mono_behaviour);
    add_method(g_reparent_and_destroy_on_enable, "OnEnable", [](void*, void**) -> Il2CppObject* {
        if (g_reparent_child && g_reparent_target)
            player::set_parent(g_reparent_child->transform(), g_reparent_target->transform(), false);
        if (g_unrelated_director) {
            PlayableDirector* d = g_unrelated_director;
            g_unrelated_director = nullptr;
            player::destroy_immediate(d);
        }
        return nullptr;
    });

    // Destroys a parent ParticleSystem and activates its inactive sub-emitter child inside OnEnable.
    register_class(g_destroy_ps_and_enable_child_on_enable, "Game", "DestroyPsAndEnableChildOnEnable",
                   "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_destroy_ps_and_enable_child_on_enable, "OnEnable", [](void*, void**) -> Il2CppObject* {
        if (g_sub_emitter_child) {
            for (Component* c : g_sub_emitter_child->components) {
                if (c && c->class_id == ClassID::ParticleSystem) {
                    auto* ps = static_cast<particles::ParticleSystem*>(c);
                    g_sub_emitter_reconciled_before_on_enable = ps->reconciled && ps->sub_emitter;
                }
            }
        }
        if (g_sub_emitter_root_ps) {
            particles::ParticleSystem* ps = g_sub_emitter_root_ps;
            g_sub_emitter_root_ps = nullptr;
            player::destroy_immediate(ps);
        }
        if (g_sub_emitter_child) player::set_active(g_sub_emitter_child, true);
        return nullptr;
    });

    // Physics2D OnTriggerStay2D listener and OnTriggerEnter2D script that adds a Stay listener mid-step.
    register_class(g_trigger_stay_listener, "Game", "TriggerStayListener", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(g_trigger_stay_listener, "OnTriggerStay2D", [](void*, void**) -> Il2CppObject* {
        g_trigger_stay_calls++;
        return nullptr;
    });
    add_method(g_trigger_stay_listener, "OnTriggerExit2D", [](void*, void**) -> Il2CppObject* {
        g_trigger_exit_calls++;
        return nullptr;
    });

    register_class(g_trigger_enter_adds_stay, "Game", "TriggerEnterAddsStay", "Assembly-CSharp.dll",
                   &g_ue_mono_behaviour);
    add_method(g_trigger_enter_adds_stay, "OnTriggerEnter2D", [](void*, void**) -> Il2CppObject* {
        g_trigger_enter_calls++;
        if (g_add_stay_target_in_enter) {
            GameObject* target = g_add_stay_target_in_enter;
            g_add_stay_target_in_enter = nullptr;
            player::add_component(target, as_il2cpp(&g_trigger_stay_listener));
        }
        return nullptr;
    });

    register_class(g_trigger_stay_adds_stay, "Game", "TriggerStayAddsStay", "Assembly-CSharp.dll",
                   &g_ue_mono_behaviour);
    add_method(g_trigger_stay_adds_stay, "OnTriggerStay2D", [](void*, void**) -> Il2CppObject* {
        if (GameObject* target = g_add_stay_target_in_enter) {
            g_add_stay_target_in_enter = nullptr;
            player::add_component(target, as_il2cpp(&g_trigger_stay_listener));
        }
        return nullptr;
    });

    // Wire IL2CPP function pointers
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* {
        static int dummy = 0;
        return reinterpret_cast<Il2CppDomain*>(&dummy);
    };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        if (size) *size = 3;
        return g_assembly_ptrs;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly* a) -> const Il2CppImage* {
        return reinterpret_cast<const Il2CppImage*>(reinterpret_cast<const FakeAssembly*>(a)->image);
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage* img) -> const char* {
        return img ? reinterpret_cast<const FakeImage*>(img)->name : "";
    };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage* img, const char* ns, const char* name) -> Il2CppClass* {
        const char* iname = reinterpret_cast<const FakeImage*>(img)->name;
        for (FakeClass* c : g_all_classes)
            if (std::strcmp(c->image_name, iname) == 0 && std::strcmp(c->ns, ns) == 0 &&
                std::strcmp(c->name, name) == 0)
                return as_il2cpp(c);
        return nullptr;
    };
    il2cpp::il2cpp_class_get_image = [](Il2CppClass* k) -> const Il2CppImage* {
        if (!k) return nullptr;
        const char* n = as_fake(k)->image_name;
        if (std::strcmp(n, g_unity_image.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_unity_image);
        if (std::strcmp(n, g_mscorlib_image.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_mscorlib_image);
        return reinterpret_cast<const Il2CppImage*>(&g_game_image);
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->name : ""; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->ns : ""; };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_il2cpp(as_fake(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_get_type = [](Il2CppClass* k) -> const Il2CppType* {
        return k ? reinterpret_cast<const Il2CppType*>(&as_fake(k)->self_type) : nullptr;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t ? as_il2cpp(reinterpret_cast<const FakeType*>(t)->klass) : nullptr;
    };
    il2cpp::il2cpp_class_from_system_type = [](Il2CppReflectionType* t) -> Il2CppClass* {
        return reinterpret_cast<Il2CppClass*>(t);
    };
    il2cpp::il2cpp_class_get_element_class = [](Il2CppClass* k) -> Il2CppClass* {
        return k ? as_il2cpp(as_fake(k)->element_class) : nullptr;
    };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
        return fake_is_subclass(as_fake(k), as_fake(base));
    };
    il2cpp::il2cpp_class_is_valuetype = [](const Il2CppClass* k) -> bool {
        return k && as_fake(k)->is_valuetype;
    };
    il2cpp::il2cpp_class_is_enum = [](const Il2CppClass*) -> bool { return false; };
    il2cpp::il2cpp_class_is_abstract = [](const Il2CppClass* k) -> bool { return k && as_fake(k)->is_abstract; };
    il2cpp::il2cpp_class_get_flags = [](const Il2CppClass* k) -> int { return k ? as_fake(k)->flags : 0; };
    il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
        return k ? as_fake(k)->instance_size : 16;
    };
    il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int {
        return k ? as_fake(k)->array_elem_size : int(sizeof(void*));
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
    il2cpp::il2cpp_field_get_flags = [](FieldInfo* f) -> int { return f ? as_field(f)->flags : 0; };
    il2cpp::il2cpp_field_get_type = [](FieldInfo* f) -> const Il2CppType* {
        return f ? reinterpret_cast<const Il2CppType*>(as_field(f)->type) : nullptr;
    };
    il2cpp::il2cpp_field_has_attribute = [](FieldInfo*, Il2CppClass*) -> bool { return false; };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* obj, FieldInfo* f, void* out) {
        std::memcpy(out, reinterpret_cast<const uint8_t*>(obj) + as_field(f)->offset, sizeof(void*));
    };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const FakeType*>(t)->type_enum : IL2CPP_TYPE_CLASS;
    };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) -> bool {
        return t && reinterpret_cast<const FakeType*>(t)->byref;
    };
    il2cpp::il2cpp_type_get_name = [](const Il2CppType* t) -> char* {
        const char* n = (t && reinterpret_cast<const FakeType*>(t)->klass)
                            ? reinterpret_cast<const FakeType*>(t)->klass->name
                            : "?";
        char* copy = static_cast<char*>(std::malloc(std::strlen(n) + 1));
        std::strcpy(copy, n);
        return copy;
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
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };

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
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem, uintptr_t len) -> Il2CppArray* {
        FakeClass* arr_cls = (elem == as_il2cpp(&g_ue_game_object)) ? &g_ue_game_object_array : &g_sys_object;
        return reinterpret_cast<Il2CppArray*>(make_fake_array(arr_cls, size_t(len)));
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray* a) -> uint32_t {
        return a ? uint32_t(reinterpret_cast<FakeArray*>(a)->length) : 0;
    };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray* a) -> void* {
        return a ? reinterpret_cast<FakeArray*>(a)->elems : nullptr;
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* { return std::calloc(1, size); };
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
        if (fm && fm->impl) return fm->impl(obj, args);
        return nullptr;
    };
    il2cpp::radical_custom_attrs_of_type = [](Il2CppClass* klass, Il2CppClass* attr_class) -> Il2CppArray* {
        if (attr_class != as_il2cpp(&g_ue_require_component) || !klass)
            return reinterpret_cast<Il2CppArray*>(make_fake_array(&g_sys_object, 0));
        FakeClass* fc = as_fake(klass);
        // Pack up to 3 required types per RequireComponent attribute, matching Unity's m_Type0/1/2 layout.
        std::vector<Il2CppObject*> attrs;
        for (size_t i = 0; i < fc->require_components.size(); i += 3) {
            auto* a = static_cast<FakeRequireAttr*>(std::calloc(1, sizeof(FakeRequireAttr)));
            g_object_class[a] = &g_ue_require_component;
            a->type0 = fc->require_components[i];
            if (i + 1 < fc->require_components.size()) a->type1 = fc->require_components[i + 1];
            if (i + 2 < fc->require_components.size()) a->type2 = fc->require_components[i + 2];
            attrs.push_back(reinterpret_cast<Il2CppObject*>(a));
        }
        FakeArray* arr = make_fake_array(&g_sys_object, attrs.size());
        for (size_t i = 0; i < attrs.size(); ++i) arr->elems[i] = attrs[i];
        return reinterpret_cast<Il2CppArray*>(arr);
    };

    expect(managed::init(), "managed::init succeeds with fake IL2CPP table");
}

GameObject* make_go(const char* name, Transform* parent = nullptr, bool active = true) {
    auto* go = new GameObject();
    go->name = name;
    go->managed_class = as_il2cpp(&g_ue_game_object);
    auto* t = new Transform();
    t->managed_class = as_il2cpp(&g_ue_transform);
    go->add_component(t);
    go->set_active_self(active);
    if (parent) t->set_parent(parent, false);
    return go;
}

bool vec3_near(const Vector3& a, const Vector3& b, float eps = 1e-4f) {
    return std::fabs(a.x - b.x) <= eps && std::fabs(a.y - b.y) <= eps && std::fabs(a.z - b.z) <= eps;
}

bool quat_same(const Quaternion& a, const Quaternion& b, float eps = 1e-3f) {
    const float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    return std::fabs(std::fabs(dot) - 1.0f) < eps;
}

// ---- Test 1: Deep hierarchy clone ----

void test_deep_hierarchy_clone() {
    GameObject* root = make_go("Hero");
    root->layer = 7;
    root->set_tag_id(3);
    root->hide_flags = 4;
    root->transform()->local_position = {1.0f, 2.0f, 3.0f};
    root->transform()->local_scale = {2.0f, 3.0f, 4.0f};

    auto* cam = new Camera();
    cam->managed_class = as_il2cpp(&g_ue_camera);
    cam->depth = 5.0f;
    cam->orthographic = true;
    cam->orthographic_size = 6.5f;
    cam->field_of_view = 42.0f;
    root->add_component(cam);

    GameObject* child = make_go("Weapon", root->transform(), true);
    child->transform()->local_position = {0.5f, -0.5f, 0.25f};
    GameObject* grandchild = make_go("Tip", child->transform(), false);
    grandchild->transform()->local_position = {0.0f, 1.0f, 0.0f};

    // Sibling with RectTransform
    auto* ui = new GameObject();
    ui->name = "HUD";
    ui->managed_class = as_il2cpp(&g_ue_game_object);
    auto* rt = new RectTransform();
    rt->managed_class = as_il2cpp(&g_ue_rect_transform);
    rt->anchor_min = {0.1f, 0.2f};
    rt->anchor_max = {0.9f, 0.8f};
    rt->anchored_position = {12.0f, -18.0f};
    rt->size_delta = {100.0f, 50.0f};
    rt->pivot = {0.25f, 0.75f};
    ui->add_component(rt);
    ui->set_active_self(true);
    rt->set_parent(root->transform(), false);

    Object* cloned_obj = player::instantiate(root);
    auto* clone = dynamic_cast<GameObject*>(cloned_obj);
    expect(clone != nullptr && clone != root, "Instantiate(GameObject) returns a new GameObject");
    expect_eq(clone->name.str(), std::string("Hero(Clone)"), "root clone gets '(Clone)' suffix");
    expect_eq(clone->layer, 7, "clone copies layer");
    expect_eq(clone->tag_id(), 3, "clone copies tag_id");
    expect_eq(clone->hide_flags, 4, "clone copies hide_flags");
    expect(clone->instance_id != root->instance_id, "clone has fresh instance_id");
    expect(vec3_near(clone->transform()->local_position, {1.0f, 2.0f, 3.0f}), "clone copies root local_position");
    expect(vec3_near(clone->transform()->local_scale, {2.0f, 3.0f, 4.0f}), "clone copies root local_scale");

    // Camera component cloned with fields
    auto* clone_cam = dynamic_cast<Camera*>(player::get_component(clone, as_il2cpp(&g_ue_camera)));
    expect(clone_cam != nullptr && clone_cam != cam, "Camera component is cloned");
    expect_near(clone_cam->depth, 5.0f, 1e-6f, "cloned Camera copies depth");
    expect(clone_cam->orthographic && std::fabs(clone_cam->orthographic_size - 6.5f) < 1e-6f,
           "cloned Camera copies orthographic settings");

    // Hierarchy structure: Weapon -> Tip and HUD (RectTransform)
    expect_eq(clone->transform()->children.size(), size_t(2), "cloned root has 2 children");
    GameObject* c_weapon = clone->transform()->children[0]->game_object;
    GameObject* c_hud = clone->transform()->children[1]->game_object;
    expect(c_weapon != child && c_hud != ui, "cloned children are distinct GameObjects");
    expect_eq(c_weapon->name.str(), std::string("Weapon"), "child clone keeps original name (no '(Clone)' suffix)");
    expect_eq(c_hud->name.str(), std::string("HUD"), "sibling clone keeps original name");
    expect(c_weapon->transform()->parent == clone->transform(), "cloned child parent points to cloned root");
    expect_eq(c_weapon->transform()->children.size(), size_t(1), "cloned child has grandchild");
    GameObject* c_tip = c_weapon->transform()->children[0]->game_object;
    expect(c_tip != grandchild, "grandchild is a distinct GameObject");
    expect_eq(c_tip->name.str(), std::string("Tip"), "grandchild keeps original name");
    expect(!c_tip->active_self() && !c_tip->active_in_hierarchy(), "inactive grandchild active state preserved");

    auto* c_rt = dynamic_cast<RectTransform*>(c_hud->transform());
    expect(c_rt != nullptr && c_rt != rt, "RectTransform is cloned as RectTransform");
    expect_near(c_rt->anchor_min.x, 0.1f, 1e-6f, "RectTransform anchor_min copied");
    expect_near(c_rt->size_delta.x, 100.0f, 1e-6f, "RectTransform size_delta copied");
    expect_near(c_rt->pivot.y, 0.75f, 1e-6f, "RectTransform pivot copied");

    // Instantiate(Component) clones the owning GameObject hierarchy and returns the cloned Component.
    Object* cloned_cam_obj = player::instantiate(cam);
    auto* cloned_cam2 = dynamic_cast<Camera*>(cloned_cam_obj);
    expect(cloned_cam2 != nullptr && cloned_cam2 != cam, "Instantiate(Component) returns cloned Component");
    expect(cloned_cam2->game_object != nullptr && cloned_cam2->game_object != root,
           "Instantiate(Component) creates a new owning GameObject");
    expect_eq(cloned_cam2->game_object->name.str(), std::string("Hero(Clone)"),
              "Instantiate(Component) appends '(Clone)' to owning GameObject");
    expect_eq(cloned_cam2->game_object->transform()->children.size(), size_t(2),
              "Instantiate(Component) clones full child hierarchy");

    // Instantiate on a destroyed object returns nullptr.
    GameObject* doomed = make_go("Doomed");
    player::destroy_immediate(doomed);
    expect(player::instantiate(doomed) == nullptr, "Instantiate(destroyed) returns null");

    player::destroy_immediate(clone);
    player::destroy_immediate(cloned_cam2->game_object);
    player::destroy_immediate(root);
    flush_graveyard();
}

// ---- Test 2: Internal reference remapping & Awake/OnEnable order ----

void test_internal_reference_remapping() {
    GameObject* external = make_go("ExternalTarget");
    GameObject* root = make_go("PrefabRoot");
    GameObject* child = make_go("PrefabChild", root->transform(), true);
    GameObject* inactive_child = make_go("PrefabInactiveChild", root->transform(), false);

    // Attach NodeScript to root, child, and inactive_child without waking them yet (prefab-like setup).
    auto make_node_script = [&](GameObject* go, int32_t exec_order) {
        MonoBehaviour* mb = player::create_script(go, as_il2cpp(&g_node_script));
        mb->execution_order = exec_order;
        return mb;
    };
    MonoBehaviour* root_mb = make_node_script(root, 20);
    MonoBehaviour* child_mb = make_node_script(child, -10);  // smaller execution_order -> wakes first
    MonoBehaviour* off_mb = make_node_script(inactive_child, -50);
    (void)off_mb;

    auto* root_data = reinterpret_cast<NodeScriptData*>(managed::wrapper_of(root_mb));
    auto* child_data = reinterpret_cast<NodeScriptData*>(managed::wrapper_of(child_mb));
    root_data->value = 777;
    root_data->sibling_go = managed::wrapper_of(child);
    root_data->self_ref = managed::wrapper_of(root_mb);
    root_data->child_comp = managed::wrapper_of(child_mb);
    root_data->external_go = managed::wrapper_of(external);
    FakeArray* arr = make_fake_array(&g_ue_game_object_array, 2);
    arr->elems[0] = managed::wrapper_of(child);
    arr->elems[1] = managed::wrapper_of(external);
    root_data->refs_array = reinterpret_cast<Il2CppArray*>(arr);

    child_data->value = 42;
    child_data->sibling_go = managed::wrapper_of(root);
    child_data->self_ref = managed::wrapper_of(child_mb);

    // Native PlayableDirector with one internal binding/exposed ref and one external binding/exposed ref.
    auto* pd = new PlayableDirector();
    pd->scene_bindings.push_back({101, child->instance_id});
    pd->scene_bindings.push_back({102, external->instance_id});
    pd->exposed_references.push_back({201, child_mb->instance_id});
    pd->exposed_references.push_back({202, external->instance_id});
    root->add_component(pd);

    g_events.clear();
    auto* clone = dynamic_cast<GameObject*>(player::instantiate(root));
    expect(clone != nullptr, "Instantiate(prefab with scripts) succeeds");
    GameObject* c_child = clone->transform()->children[0]->game_object;
    GameObject* c_off = clone->transform()->children[1]->game_object;
    auto* c_root_mb = dynamic_cast<MonoBehaviour*>(player::get_component(clone, as_il2cpp(&g_node_script)));
    auto* c_child_mb = dynamic_cast<MonoBehaviour*>(player::get_component(c_child, as_il2cpp(&g_node_script)));
    auto* c_off_mb = dynamic_cast<MonoBehaviour*>(player::get_component(c_off, as_il2cpp(&g_node_script)));
    expect(c_root_mb != nullptr && c_child_mb != nullptr && c_off_mb != nullptr, "all 3 NodeScripts cloned");

    // Verify managed fields remapped
    auto* c_root_data = reinterpret_cast<NodeScriptData*>(managed::wrapper_of(c_root_mb));
    auto* c_child_data = reinterpret_cast<NodeScriptData*>(managed::wrapper_of(c_child_mb));
    expect_eq(c_root_data->value, 777, "primitive int field copied to root clone");
    expect_eq(c_child_data->value, 42, "primitive int field copied to child clone");
    expect(object_from_ptr(managed::cached_ptr(c_root_data->sibling_go)) == c_child,
           "internal GameObject reference remapped to cloned child");
    expect(object_from_ptr(managed::cached_ptr(c_root_data->self_ref)) == c_root_mb,
           "internal self MonoBehaviour reference remapped to cloned script");
    expect(object_from_ptr(managed::cached_ptr(c_root_data->child_comp)) == c_child_mb,
           "internal child MonoBehaviour reference remapped to cloned child script");
    expect(object_from_ptr(managed::cached_ptr(c_root_data->external_go)) == external,
           "external GameObject reference stays pointed at original external object");
    expect(object_from_ptr(managed::cached_ptr(c_child_data->sibling_go)) == clone,
           "child's upward reference to root remapped to cloned root");

    // Verify array of ObjectRefs: internal remapped, external preserved, distinct array instance.
    expect(c_root_data->refs_array != nullptr && c_root_data->refs_array != root_data->refs_array,
           "ObjectRef array deep-cloned into new array");
    auto* c_arr = reinterpret_cast<FakeArray*>(c_root_data->refs_array);
    expect_eq(c_arr->length, uintptr_t(2), "cloned ObjectRef array preserves length");
    expect(object_from_ptr(managed::cached_ptr(static_cast<Il2CppObject*>(c_arr->elems[0]))) == c_child,
           "internal array element remapped to cloned child");
    expect(object_from_ptr(managed::cached_ptr(static_cast<Il2CppObject*>(c_arr->elems[1]))) == external,
           "external array element stays pointed at external object");

    // Verify native PlayableDirector bindings and exposed references.
    PlayableDirector* c_pd = nullptr;
    for (Component* c : clone->components)
        if (c->class_id == ClassID::PlayableDirector) c_pd = static_cast<PlayableDirector*>(c);
    expect(c_pd != nullptr && c_pd != pd, "PlayableDirector cloned");
    expect_eq(c_pd->scene_bindings[0].value_id, c_child->instance_id,
              "PlayableDirector internal scene binding remapped");
    expect_eq(c_pd->scene_bindings[1].value_id, external->instance_id,
              "PlayableDirector external scene binding preserved");
    expect_eq(c_pd->exposed_references[0].value_id, c_child_mb->instance_id,
              "PlayableDirector internal exposed reference remapped");
    expect_eq(c_pd->exposed_references[1].value_id, external->instance_id,
              "PlayableDirector external exposed reference preserved");

    // Verify Awake/OnEnable execution order and inactive suppression.
    const std::vector<std::string> want_events = {
        "Awake:PrefabChild", "OnEnable:PrefabChild", "Awake:PrefabRoot(Clone)", "OnEnable:PrefabRoot(Clone)"};
    expect(g_events == want_events,
           "Instantiate wakes active clones in execution_order and skips inactive descendants");
    expect(!c_off_mb->did_awake, "inactive child did_awake remains false after Instantiate");

    // Instantiating an active prefab under an INACTIVE parent must NOT run Awake/OnEnable.
    GameObject* off_parent = make_go("OffParent", nullptr, false);
    g_events.clear();
    auto* clone_under_off = dynamic_cast<GameObject*>(player::instantiate(root, off_parent->transform(), false));
    expect(clone_under_off != nullptr, "Instantiate under inactive parent succeeds");
    expect(clone_under_off->active_self() && !clone_under_off->active_in_hierarchy(),
           "clone under inactive parent keeps activeSelf=true, activeInHierarchy=false");
    expect(g_events.empty(), "Instantiate under inactive parent fires no Awake/OnEnable");

    player::destroy_immediate(clone_under_off);
    player::destroy_immediate(off_parent);
    player::destroy_immediate(clone);
    player::destroy_immediate(root);
    player::destroy_immediate(external);
    flush_graveyard();
}

void test_direct_instantiation() {
    using radical::test::test_icall;
    auto clone = test_icall<Il2CppObject* (*)(Il2CppObject*)>(
        "UnityEngine.Object::Internal_CloneSingle(UnityEngine.Object)");
    auto clone_under = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppObject*, bool)>(
        "UnityEngine.Object::Internal_CloneSingleWithParent(UnityEngine.Object,UnityEngine.Transform,System.Boolean)");
    auto pose = test_icall<Il2CppObject* (*)(Il2CppObject*, Vector3*, Quaternion*)>(
        "UnityEngine.Object::Internal_InstantiateSingle_Injected(UnityEngine.Object,UnityEngine.Vector3&,UnityEngine.Quaternion&)");
    auto pose_under = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppObject*, Vector3*, Quaternion*)>(
        "UnityEngine.Object::Internal_InstantiateSingleWithParent_Injected(UnityEngine.Object,UnityEngine.Transform,UnityEngine.Vector3&,UnityEngine.Quaternion&)");
    if (!clone || !clone_under || !pose || !pose_under) return;

    auto* prefab = make_go("Prefab");
    prefab->persistent_asset = prefab->transform()->persistent_asset = true;
    prefab->transform()->local_position = {1, 2, 3};
    auto* source = managed::wrapper_of(prefab);
    auto* component = managed::wrapper_of(prefab->transform());
    auto* result = clone(source);
    auto* copy = object_cast<GameObject>(managed::cached_ptr(result));
    expect(copy && copy != prefab && !copy->persistent_asset && managed::wrapper_of(copy) == result &&
               copy->name.str() == "Prefab(Clone)",
           "direct clone returns the new scene object's wrapper");

    Vector3 pos{4, -5, 6};
    Quaternion rot{0.5f, -0.5f, 0.5f, 0.5f};
    auto has_pose = [pos, rot](Transform* t) {
        return t && vec3_near(t->position(), pos) && quat_same(t->rotation(), rot);
    };
    auto* posed = pose(component, &pos, &rot);
    auto* t = object_cast<Transform>(managed::cached_ptr(posed));
    expect(t && t->game_object != prefab && !t->parent && managed::wrapper_of(t->game_object->transform()) == posed &&
               has_pose(t),
           "direct instantiate returns the cloned component at the byref world pose");

    auto* parent = make_go("Parent");
    parent->transform()->local_position = {10, 20, 30};
    parent->transform()->local_rotation = {0, 0, 1, 0};
    auto* parent_wrapper = managed::wrapper_of(parent->transform());
    for (bool world : {false, true}) {
        auto* child = object_cast<Transform>(managed::cached_ptr(clone_under(component, parent_wrapper, world)));
        expect(child && child->parent == parent->transform() &&
                   vec3_near(world ? child->position() : child->local_position, {1, 2, 3}),
               "direct parented clone respects worldPositionStays");
    }
    auto* placed = object_cast<GameObject>(managed::cached_ptr(pose_under(source, parent_wrapper, &pos, &rot)));
    expect(placed && placed->transform()->parent == parent->transform() && has_pose(placed->transform()),
           "direct parented instantiate applies a world pose under a transformed parent");

    prefab->persistent_asset = prefab->transform()->persistent_asset = false;
    player::destroy_immediate(prefab);
    expect(!clone(nullptr) && !pose(component, &pos, &rot) && !clone_under(source, parent_wrapper, false) &&
               !pose_under(nullptr, parent_wrapper, &pos, &rot),
           "direct instantiation rejects null and retired originals");
    player::destroy_immediate(parent);
    if (t) player::destroy_immediate(t->game_object);
    player::destroy_immediate(copy);
    flush_graveyard();
}

// ---- Test 3: worldPositionStays and explicit world pose ----

void test_world_position_stays() {
    GameObject* parent = make_go("Container");
    parent->transform()->local_position = {10.0f, 20.0f, 30.0f};
    parent->transform()->local_scale = {2.0f, 2.0f, 2.0f};

    GameObject* prefab = make_go("Item");
    prefab->transform()->local_position = {2.0f, 3.0f, 4.0f};
    prefab->transform()->local_scale = {1.0f, 1.0f, 1.0f};

    // worldPositionStays = false: keep prefab's local position/scale relative to parent.
    auto* local_clone = dynamic_cast<GameObject*>(player::instantiate(prefab, parent->transform(), false));
    expect(local_clone != nullptr, "Instantiate(parent, worldPositionStays=false) succeeds");
    expect(local_clone->transform()->parent == parent->transform(), "parent is set");
    expect(vec3_near(local_clone->transform()->local_position, {2.0f, 3.0f, 4.0f}),
           "worldPositionStays=false keeps local_position");
    expect(vec3_near(local_clone->transform()->local_scale, {1.0f, 1.0f, 1.0f}),
           "worldPositionStays=false keeps local_scale");
    expect(vec3_near(local_clone->transform()->position(), {14.0f, 26.0f, 38.0f}),
           "worldPositionStays=false applies parent's transform to world position");

    // worldPositionStays = true: preserve world position/scale.
    auto* world_clone = dynamic_cast<GameObject*>(player::instantiate(prefab, parent->transform(), true));
    expect(world_clone != nullptr, "Instantiate(parent, worldPositionStays=true) succeeds");
    expect(vec3_near(world_clone->transform()->position(), {2.0f, 3.0f, 4.0f}),
           "worldPositionStays=true preserves world position");
    expect(vec3_near(world_clone->transform()->local_position, {-4.0f, -8.5f, -13.0f}),
           "worldPositionStays=true computes parent-relative local_position");
    expect(vec3_near(world_clone->transform()->local_scale, {0.5f, 0.5f, 0.5f}),
           "worldPositionStays=true compensates parent scale in local_scale");

    // Explicit world position + rotation with parent.
    const Vector3 want_pos{100.0f, 200.0f, 300.0f};
    const Quaternion want_rot{0.0f, 0.70710678f, 0.0f, 0.70710678f};  // 90 deg Y
    auto* posed =
        dynamic_cast<GameObject*>(player::instantiate(prefab, parent->transform(), false, &want_pos, &want_rot));
    expect(posed != nullptr, "Instantiate(parent, pos, rot) succeeds");
    expect(vec3_near(posed->transform()->position(), want_pos, 1e-3f),
           "Instantiate(parent, pos, rot) sets world position");
    expect(std::fabs(posed->transform()->rotation().y - want_rot.y) < 1e-4f &&
               std::fabs(posed->transform()->rotation().w - want_rot.w) < 1e-4f,
           "Instantiate(parent, pos, rot) sets world rotation");

    // Scene child under a transformed parent:
    // - Instantiate(sceneChild, newParent, true) preserves world position, rotation, and scale.
    // - Plain Instantiate(sceneChild) (no parent) preserves world position, rotation, and scale.
    // - Instantiate(sceneChild, newParent, false) applies local position, rotation, and scale relative to newParent.
    {
        GameObject* old_parent = make_go("OldParent");
        old_parent->transform()->local_position = {100.0f, 10.0f, -5.0f};
        old_parent->transform()->local_rotation = {0.0f, 0.0f, 0.70710678f, 0.70710678f};  // 90 deg Z
        old_parent->transform()->local_scale = {2.0f, 2.0f, 2.0f};

        GameObject* scene_child = make_go("SceneChild", old_parent->transform());
        scene_child->transform()->local_position = {5.0f, 0.0f, 0.0f};
        scene_child->transform()->local_rotation = {0.0f, 0.0f, 0.38268343f, 0.92387953f};  // 45 deg Z
        scene_child->transform()->local_scale = {1.5f, 0.5f, 1.0f};

        GameObject* grand = make_go("SceneGrand", scene_child->transform());
        grand->transform()->local_position = {2.0f, 1.0f, 0.0f};

        const Vector3 orig_world_pos = scene_child->transform()->position();
        const Quaternion orig_world_rot = scene_child->transform()->rotation();
        const Vector3 orig_world_scale = scene_child->transform()->lossy_scale();
        const Vector3 grand_world_pos = grand->transform()->position();

        // 1. Instantiate(sceneChild, newParent, instantiateInWorldSpace=true)
        auto* child_world_clone =
            dynamic_cast<GameObject*>(player::instantiate(scene_child, parent->transform(), true));
        expect(child_world_clone != nullptr, "Instantiate(sceneChild, newParent, true) succeeds");
        if (child_world_clone) {
            expect(child_world_clone->transform()->parent == parent->transform(),
                   "Instantiate(sceneChild, newParent, true) attaches newParent");
            expect(vec3_near(child_world_clone->transform()->position(), orig_world_pos, 1e-3f),
                   "Instantiate(sceneChild, newParent, true) preserves world position");
            expect(quat_same(child_world_clone->transform()->rotation(), orig_world_rot),
                   "Instantiate(sceneChild, newParent, true) preserves world rotation");
            expect(vec3_near(child_world_clone->transform()->lossy_scale(), orig_world_scale, 1e-3f),
                   "Instantiate(sceneChild, newParent, true) preserves world scale");
            expect(!child_world_clone->transform()->children.empty() &&
                       vec3_near(child_world_clone->transform()->children[0]->position(), grand_world_pos, 1e-3f),
                   "Instantiate(sceneChild, newParent, true) preserves descendant world position");
            player::destroy_immediate(child_world_clone);
        }

        // 2. Plain Instantiate(sceneChild) with no parent
        auto* detached_clone = dynamic_cast<GameObject*>(player::instantiate(scene_child));
        expect(detached_clone != nullptr, "Instantiate(sceneChild) succeeds");
        if (detached_clone) {
            expect(detached_clone->transform()->parent == nullptr, "Instantiate(sceneChild) has null parent");
            expect(vec3_near(detached_clone->transform()->position(), orig_world_pos, 1e-3f),
                   "Instantiate(sceneChild) preserves world position");
            expect(quat_same(detached_clone->transform()->rotation(), orig_world_rot),
                   "Instantiate(sceneChild) preserves world rotation");
            expect(vec3_near(detached_clone->transform()->lossy_scale(), orig_world_scale, 1e-3f),
                   "Instantiate(sceneChild) preserves world scale");
            expect(!detached_clone->transform()->children.empty() &&
                       vec3_near(detached_clone->transform()->children[0]->position(), grand_world_pos, 1e-3f),
                   "Instantiate(sceneChild) preserves descendant world position");
            player::destroy_immediate(detached_clone);
        }

        // 3. Instantiate(sceneChild, newParent, instantiateInWorldSpace=false)
        auto* child_local_clone =
            dynamic_cast<GameObject*>(player::instantiate(scene_child, parent->transform(), false));
        expect(child_local_clone != nullptr, "Instantiate(sceneChild, newParent, false) succeeds");
        if (child_local_clone) {
            expect(child_local_clone->transform()->parent == parent->transform(),
                   "Instantiate(sceneChild, newParent, false) attaches newParent");
            expect(vec3_near(child_local_clone->transform()->local_position, {5.0f, 0.0f, 0.0f}, 1e-4f),
                   "Instantiate(sceneChild, newParent, false) keeps local position relative to newParent");
            expect(quat_same(child_local_clone->transform()->local_rotation,
                             scene_child->transform()->local_rotation),
                   "Instantiate(sceneChild, newParent, false) keeps local rotation relative to newParent");
            expect(vec3_near(child_local_clone->transform()->local_scale, {1.5f, 0.5f, 1.0f}, 1e-4f),
                   "Instantiate(sceneChild, newParent, false) keeps local scale relative to newParent");
            // parent is at (10,20,30) with scale (2,2,2), so local (5,0,0) -> world (20,20,30).
            expect(vec3_near(child_local_clone->transform()->position(), {20.0f, 20.0f, 30.0f}, 1e-3f),
                   "Instantiate(sceneChild, newParent, false) transforms local position by newParent only");
            player::destroy_immediate(child_local_clone);
        }
        player::destroy_immediate(old_parent);
    }

    player::destroy_immediate(posed);
    player::destroy_immediate(world_clone);
    player::destroy_immediate(local_clone);
    player::destroy_immediate(prefab);
    player::destroy_immediate(parent);
    flush_graveyard();
}

// Unity 2020 calls these directly, without the span and GCHandle marshallers in the Unity 6 player.
void test_direct_game_object_bindings() {
    using radical::test::test_icall;
    using WithName = void (*)(Il2CppObject*, Il2CppString*);
    auto create = test_icall<WithName>(
        "UnityEngine.GameObject::Internal_CreateGameObject(UnityEngine.GameObject,System.String)");
    auto add = test_icall<Il2CppObject* (*)(Il2CppObject*, Il2CppReflectionType*)>(
        "UnityEngine.GameObject::Internal_AddComponentWithType(System.Type)");
    auto add_injected = test_icall<intptr_t (*)(intptr_t, Il2CppReflectionType*)>(
        "UnityEngine.GameObject::Internal_AddComponentWithType_Injected(System.IntPtr,System.Type)");
    auto get_name = test_icall<Il2CppString* (*)(Il2CppObject*)>("UnityEngine.Object::GetName(UnityEngine.Object)");
    auto set_name = test_icall<WithName>("UnityEngine.Object::SetName(UnityEngine.Object,System.String)");
    if (!create || !add || !add_injected || !get_name || !set_name) return;

    il2cpp::il2cpp_string_length = [](Il2CppString* s) { return int32_t(reinterpret_cast<std::u16string*>(s)->size()); };
    il2cpp::il2cpp_string_chars = [](Il2CppString* s) {
        return reinterpret_cast<Il2CppChar*>(reinterpret_cast<std::u16string*>(s)->data());
    };
    il2cpp::il2cpp_string_new_len = [](const char* s, uint32_t len) {
        static std::u16string result;
        result = managed::utf8_to_utf16({s, len});
        return reinterpret_cast<Il2CppString*>(&result);
    };
    auto type = [](FakeClass& k) { return reinterpret_cast<Il2CppReflectionType*>(&k); };
    auto wrapper = [] { return il2cpp::il2cpp_object_new(as_il2cpp(&g_ue_game_object)); };
    auto* self = wrapper();
    std::u16string name = u"Panel \u2605";
    create(self, reinterpret_cast<Il2CppString*>(&name));
    auto* go = object_cast<GameObject>(managed::cached_ptr(self));
    expect(go && managed::wrapper_of(go) == self, "direct creation binds the caller's wrapper");
    if (!go) return;
    auto* transform = add(self, type(g_ue_transform));
    expect(transform && go->components.size() == 1 && transform == managed::wrapper_of(go->transform()),
           "direct creation installs the canonical Transform before AddComponent");
    const auto handle = size_t(add_injected(managed::cached_ptr(self), type(g_ue_transform)));
    expect(handle && handle <= g_gc_handles.size() && g_gc_handles[handle - 1] == transform,
           "injected AddComponent returns a handle to the same wrapper");
    g_events.clear();
    auto* script = add(self, type(g_node_script));
    expect(script && script == managed::wrapper_of(player::get_component(go, as_il2cpp(&g_node_script))),
           "direct AddComponent returns the attached script wrapper");
    expect(g_events == std::vector<std::string>{u8"Awake:Panel \u2605", u8"OnEnable:Panel \u2605"},
           "Awake and OnEnable see the constructor name in order");
    expect(managed::to_utf8(get_name(script)) == u8"Panel \u2605", "direct GetName reads the component owner's name");
    name = u"Renamed";
    set_name(script, reinterpret_cast<Il2CppString*>(&name));
    expect(managed::to_utf8(get_name(self)) == "Renamed", "direct SetName on a component renames its owner");
    set_name(self, nullptr);
    expect(go->name.empty(), "direct SetName treats null as an empty name");
    expect(!add(self, nullptr) && !add(nullptr, type(g_node_script)), "direct AddComponent rejects null inputs");
    expect(!add(self, type(g_self_destroy_awake)), "direct AddComponent returns null after self-destruction in Awake");
    player::destroy_immediate(go);
    expect(!add(self, type(g_node_script)), "direct AddComponent rejects a retired wrapper");

    auto* unnamed = wrapper();
    create(unnamed, nullptr);
    expect(managed::to_utf8(get_name(unnamed)) == "New Game Object", "null constructor name requests the default");
    player::destroy_immediate(object_from_ptr(managed::cached_ptr(unnamed)));
    auto* empty = wrapper();
    name.clear();
    create(empty, reinterpret_cast<Il2CppString*>(&name));
    auto* empty_name = get_name(empty);
    expect(empty_name && managed::to_utf8(empty_name).empty(), "explicit empty constructor name stays empty");
    player::destroy_immediate(object_from_ptr(managed::cached_ptr(empty)));
    flush_graveyard();
}

void test_direct_object_lifetime() {
    using radical::test::test_icall;
    auto destroy = test_icall<void (*)(Il2CppObject*, float)>(
        "UnityEngine.Object::Destroy(UnityEngine.Object,System.Single)");
    auto immediate = test_icall<void (*)(Il2CppObject*, bool)>(
        "UnityEngine.Object::DestroyImmediate(UnityEngine.Object,System.Boolean)");
    auto lookup = test_icall<void (*)(Il2CppObject*, Il2CppReflectionType*, intptr_t)>(
        "UnityEngine.GameObject::TryGetComponentFastPath(System.Type,System.IntPtr)");
    if (!destroy || !immediate || !lookup) return;

    auto* go = make_go("Lookup");
    auto* self = managed::wrapper_of(go);
    auto* script = managed::wrapper_of(player::add_component(go, as_il2cpp(&g_node_script)));
    auto* type = reinterpret_cast<Il2CppReflectionType*>(&g_node_script);
    // CastHelper<T> passes the address of the field immediately after T.
    auto find = [&](Il2CppObject* receiver, Il2CppReflectionType* requested) {
        Il2CppObject* slots[] = {self, self, self};
        lookup(receiver, requested, reinterpret_cast<intptr_t>(&slots[2]));
        expect(slots[0] == self && slots[2] == self, "TryGetComponent writes only the result slot");
        return slots[1];
    };
    destroy(nullptr, 0.0f);
    immediate(nullptr, false);
    expect(!find(nullptr, type) && !find(self, nullptr), "TryGetComponent clears the result on null input");
    expect(script && find(self, type) == script, "TryGetComponent writes the attached script's wrapper");
    immediate(script, false);
    expect(!managed::cached_ptr(script) && !find(self, type), "DestroyImmediate removes the component from lookup");
    destroy(script, 0.0f);
    immediate(script, false);
    destroy(self, 0.0f);
    expect(managed::cached_ptr(self) && find_object(go->instance_id) == go, "Destroy defers GameObject retirement");
    immediate(self, true);
    expect(!managed::cached_ptr(self) && !find(self, type), "TryGetComponent clears the result on a retired receiver");
    flush_graveyard();
}

// ---- Test 4: [RequireComponent] and AddComponent ----

void test_require_component() {
    // Direct [RequireComponent(typeof(ReqA))]: ReqA added before NeedsA so NeedsA.Awake sees it.
    {
        GameObject* go = make_go("ReqDirect");
        g_events.clear();
        g_needs_a_saw_req_a_in_awake = false;
        Component* added = player::add_component(go, as_il2cpp(&g_needs_a));
        expect(added != nullptr, "AddComponent<NeedsA> succeeds");
        expect(player::get_component(go, as_il2cpp(&g_req_a)) != nullptr, "ReqA was auto-added");
        expect(g_needs_a_saw_req_a_in_awake, "NeedsA.Awake saw ReqA already attached");
        const std::vector<std::string> want = {"Awake:ReqA", "Awake:NeedsA"};
        expect(g_events == want, "ReqA woke before NeedsA");

        // Adding a second NeedsA must NOT duplicate ReqA.
        size_t req_a_count = 0;
        player::add_component(go, as_il2cpp(&g_needs_a));
        for (Component* c : go->components)
            if (c->managed_class.load() == as_il2cpp(&g_req_a)) req_a_count++;
        expect_eq(req_a_count, size_t(1), "existing required component is not duplicated");
        player::destroy_immediate(go);
    }

    // Inherited [RequireComponent] from base class.
    {
        GameObject* go = make_go("ReqInherited");
        Component* added = player::add_component(go, as_il2cpp(&g_derived_needs_a));
        expect(added != nullptr, "AddComponent<DerivedNeedsA> succeeds");
        expect(player::get_component(go, as_il2cpp(&g_req_a)) != nullptr,
               "inherited [RequireComponent] from base class adds ReqA");
        player::destroy_immediate(go);
    }

    // Transitive requirement chain: NeedsB -> ReqB -> ReqA.
    {
        GameObject* go = make_go("ReqTransitive");
        g_events.clear();
        Component* added = player::add_component(go, as_il2cpp(&g_needs_b));
        expect(added != nullptr, "AddComponent<NeedsB> succeeds");
        const std::vector<std::string> want = {"Awake:ReqA", "Awake:ReqB", "Awake:NeedsB"};
        expect(g_events == want, "transitive requirements wake in dependency order ReqA -> ReqB -> NeedsB");
        player::destroy_immediate(go);
    }

    // Mutual cycle: CycleA <-> CycleB terminates cleanly and attaches each once.
    {
        GameObject* go = make_go("ReqCycle");
        Component* added = player::add_component(go, as_il2cpp(&g_cycle_a));
        expect(added != nullptr, "cyclic [RequireComponent] terminates cleanly");
        size_t count_a = 0, count_b = 0;
        for (Component* c : go->components) {
            if (c->managed_class.load() == as_il2cpp(&g_cycle_a)) count_a++;
            if (c->managed_class.load() == as_il2cpp(&g_cycle_b)) count_b++;
        }
        expect(count_a == 1 && count_b == 1, "cyclic [RequireComponent] adds each component exactly once");
        player::destroy_immediate(go);
    }

    // Abstract required component is skipped safely; requested component still attaches.
    {
        GameObject* go = make_go("ReqAbstract");
        Component* added = player::add_component(go, as_il2cpp(&g_needs_abstract));
        expect(added != nullptr, "abstract [RequireComponent] is skipped and requested component attaches");
        expect(player::get_component(go, as_il2cpp(&g_abstract_req)) == nullptr, "abstract component not created");
        player::destroy_immediate(go);
    }

    // Self-destroying Awake (duplicate singleton pattern): AddComponent returns null.
    {
        GameObject* go = make_go("Singleton");
        g_events.clear();
        Component* added = player::add_component(go, as_il2cpp(&g_self_destroy_awake));
        expect(added == nullptr, "AddComponent returns null if Awake destroys the new component");
        const std::vector<std::string> want = {"SelfDestroy:Awake", "SelfDestroy:OnDestroy"};
        expect(g_events == want, "self-destroyed component runs Awake then OnDestroy");
        player::destroy_immediate(go);
    }

    // Transform -> RectTransform upgrade preserves pose & children and retires old Transform to graveyard.
    {
        GameObject* parent = make_go("UiParent");
        GameObject* go = make_go("UiNode", parent->transform());
        go->transform()->local_position = {3.0f, 4.0f, 5.0f};
        GameObject* child = make_go("UiLeaf", go->transform());
        Transform* old_t = go->transform();
        const int32_t old_id = old_t->instance_id;
        Component* upgraded = player::add_component(go, as_il2cpp(&g_ue_rect_transform));
        auto* rt = dynamic_cast<RectTransform*>(upgraded);
        expect(rt != nullptr && go->transform() == rt, "AddComponent<RectTransform> upgrades Transform in place");
        expect(vec3_near(rt->local_position, {3.0f, 4.0f, 5.0f}), "RectTransform upgrade preserves local_position");
        expect(rt->parent == parent->transform() && rt->children.size() == 1 && rt->children[0] == child->transform(),
               "RectTransform upgrade preserves parent and children links");
        expect(old_t->is_destroyed() && find_object(old_id) == nullptr && graveyard_size() > 0,
               "old Transform is retired to graveyard rather than immediately freed");
        player::destroy_immediate(parent);
    }

    // AddComponent<ParticleSystem>() natively auto-adds a paired ParticleSystemRenderer when missing.
    {
        GameObject* go = make_go("ParticleHost");
        Component* ps = player::add_component(go, as_il2cpp(&g_ue_particle_system));
        expect(ps != nullptr && ps->class_id == ClassID::ParticleSystem, "AddComponent<ParticleSystem> succeeds");
        Component* psr = player::get_component(go, as_il2cpp(&g_ue_particle_system_renderer));
        expect(psr != nullptr && psr->class_id == ClassID::ParticleSystemRenderer,
               "GetComponent<ParticleSystemRenderer> finds auto-added renderer");
        int psr_count = 0;
        for (Component* c : go->components)
            if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystemRenderer) psr_count++;
        expect_eq(psr_count, 1, "AddComponent<ParticleSystem> auto-adds one ParticleSystemRenderer");
        Component* ps2 = player::add_component(go, as_il2cpp(&g_ue_particle_system));
        int psr_count_after = 0;
        for (Component* c : go->components)
            if (c && !c->is_destroyed() && c->class_id == ClassID::ParticleSystemRenderer) psr_count_after++;
        expect(ps2 != nullptr && psr_count_after == 1,
               "adding a second ParticleSystem reuses the existing ParticleSystemRenderer");
        player::destroy_immediate(go);
    }

    // Stripped ParticleSystemRenderer fallback: even when UnityEngine.ParticleSystemRenderer is absent
    // (engine_class falls back to UnityEngine.Object), AddComponent<ParticleSystem> still creates the native renderer
    // and assigns Renderer as its managed_class so GetComponent<Renderer>() finds it.
    {
        const char* saved_name = g_ue_particle_system_renderer.name;
        g_ue_particle_system_renderer.name = "ParticleSystemRenderer_Stripped";
        assets::reset_engine_class_cache_for_test();
        GameObject* go = make_go("ParticleStrippedHost");
        Component* ps = player::add_component(go, as_il2cpp(&g_ue_particle_system));
        Component* renderer = player::get_component(go, as_il2cpp(&g_ue_renderer));
        expect(ps != nullptr && renderer != nullptr && renderer->class_id == ClassID::ParticleSystemRenderer,
               "stripped ParticleSystemRenderer still auto-adds native renderer discoverable via Renderer");
        player::destroy_immediate(go);
        g_ue_particle_system_renderer.name = saved_name;
        assets::reset_engine_class_cache_for_test();
    }

    flush_graveyard();
    expect_eq(graveyard_size(), size_t(0), "graveyard empty after flush");
}

// ---- Test 5: Graveyard deferral during nested callbacks ----

void test_graveyard_deferral() {
    flush_graveyard();

    // Subtree DestroyImmediate: re-entrant DestroyImmediate inside OnDisable/OnDestroy is safe,
    // all OnDisables run before OnDestroys, each OnDestroy fires once, and memory stays in graveyard.
    {
        GameObject* root = make_go("TreeRoot");
        GameObject* child = make_go("TreeChild", root->transform());
        GameObject* bystander = make_go("Bystander");
        g_nested_destroy_target = bystander;

        auto attach_obs = [&](GameObject* go) {
            MonoBehaviour* mb = player::create_script(go, as_il2cpp(&g_destroy_observer));
            mb->did_awake = true;
            mb->enabled = true;
            mb->enabled_active = true;
            return mb;
        };
        MonoBehaviour* root_obs = attach_obs(root);
        MonoBehaviour* child_obs = attach_obs(child);
        MonoBehaviour* bys_obs = attach_obs(bystander);
        const int32_t root_id = root->instance_id;
        const int32_t bys_id = bystander->instance_id;

        g_events.clear();
        player::destroy_immediate(root);

        // Expect root's OnDisable to trigger nested DestroyImmediate(bystander), completing bystander's
        // OnDisable + OnDestroy before continuing to TreeChild's OnDisable and finally TreeRoot/TreeChild OnDestroy.
        const std::vector<std::string> want = {
            "OnDisable:TreeRoot", "OnDisable:Bystander", "OnDestroy:Bystander",
            "OnDisable:TreeChild", "OnDestroy:TreeRoot", "OnDestroy:TreeChild"};
        expect(g_events == want,
               "DestroyImmediate fires OnDisable before OnDestroy, handles nested destroys, and runs OnDestroy once");
        expect(root->is_destroyed() && child->is_destroyed() && bystander->is_destroyed(),
               "retired GameObjects remain safe to inspect via is_destroyed() while in graveyard");
        expect(root_obs->is_destroyed() && child_obs->is_destroyed() && bys_obs->is_destroyed(),
               "retired MonoBehaviours remain safe to inspect while in graveyard");
        expect(find_object(root_id) == nullptr && find_object(bys_id) == nullptr,
               "retired objects removed from registry immediately");
        expect(managed::wrapper_of(root) == nullptr, "wrapper_of(retired) returns null");
        expect(graveyard_size() >= 6, "all retired objects wait in graveyard before flush");

        flush_graveyard();
        expect_eq(graveyard_size(), size_t(0), "flush_graveyard reclaims all retired subtree objects");
    }

    // Scene unload teardown: disable_children_first runs OnDisable bottom-up (reverse-preorder, preserving
    // component order per GameObject), then OnDestroy top-down.
    {
        GameObject* root = make_go("UnloadRoot");
        GameObject* child_a = make_go("UnloadChildA", root->transform());
        GameObject* grand_a = make_go("UnloadGrandA", child_a->transform());
        GameObject* child_b = make_go("UnloadChildB", root->transform());
        g_nested_destroy_target = nullptr;
        auto attach_obs = [&](GameObject* go) {
            MonoBehaviour* mb = player::create_script(go, as_il2cpp(&g_destroy_observer));
            mb->did_awake = true;
            mb->enabled = true;
            mb->enabled_active = true;
            return mb;
        };
        attach_obs(root);
        attach_obs(child_a);
        attach_obs(grand_a);
        attach_obs(child_b);

        g_events.clear();
        player::destroy_immediate(root, false, /*disable_children_first=*/true);
        const std::vector<std::string> want = {
            "OnDisable:UnloadChildB", "OnDisable:UnloadGrandA", "OnDisable:UnloadChildA", "OnDisable:UnloadRoot",
            "OnDestroy:UnloadRoot", "OnDestroy:UnloadChildA", "OnDestroy:UnloadGrandA", "OnDestroy:UnloadChildB"};
        expect(g_events == want,
               "destroy_immediate(disable_children_first=true) runs OnDisable bottom-up and OnDestroy top-down");
        flush_graveyard();
    }

    // Instantiate where Awake destroys the clone: Instantiate returns null and clone waits in graveyard.
    {
        GameObject* prefab = make_go("AutoKillPrefab");
        player::create_script(prefab, as_il2cpp(&g_self_destroy_awake));
        g_events.clear();
        Object* cloned = player::instantiate(prefab);
        expect(cloned != nullptr, "destroying only the script in Awake leaves the GameObject clone alive");
        // Clean up; now test destroying the GameObject itself via DestroyObserver-like flow or check script absent.
        auto* cloned_go = dynamic_cast<GameObject*>(cloned);
        expect(player::get_component(cloned_go, as_il2cpp(&g_self_destroy_awake)) == nullptr,
               "self-destroyed script is detached from clone");
        expect(graveyard_size() > 0, "self-destroyed script waits in graveyard until flush");
        player::destroy_immediate(cloned_go);
        player::destroy_immediate(prefab);
        flush_graveyard();
    }

    // Scene unload called inside a managed callback (managed::dispatch_depth() > 0) must NOT flush graveyard.
    {
        auto* lonely = new Placeholder();
        const int32_t scene_h = player::add_empty_scene_for_test("NestedUnload", {lonely});
        g_nested_unload_scene = scene_h;
        g_graveyard_during_nested_unload = 0;
        g_dispatch_depth_during_nested_unload = 0;

        GameObject* trigger = make_go("Trigger");
        player::add_component(trigger, as_il2cpp(&g_unload_in_callback));
        expect(g_dispatch_depth_during_nested_unload > 0, "Awake ran at managed::dispatch_depth() > 0");
        expect(lonely->is_destroyed(), "unloaded standalone object was retired");
        expect(g_graveyard_during_nested_unload > 0 && graveyard_size() > 0,
               "unload_scene_runtime defers flush_graveyard while managed::dispatch_depth() > 0");

        g_nested_unload_scene = 0;
        player::destroy_immediate(trigger);
        flush_graveyard();
        expect_eq(graveyard_size(), size_t(0), "safe-point flush_graveyard frees deferred scene objects");
    }

    // Deferred Destroy(obj) keeps object alive until frame-end flush; DestroyImmediate ignores persistent_asset.
    {
        GameObject* deferred = make_go("Deferred");
        const int32_t def_id = deferred->instance_id;
        player::destroy(deferred, 0.0f);
        expect(!deferred->is_destroyed() && find_object(def_id) == deferred,
               "Object.Destroy(obj) defers destruction rather than retiring immediately");
        player::destroy_immediate(deferred);

        GameObject* asset = make_go("AssetPrefab");
        asset->persistent_asset = true;
        player::destroy_immediate(asset);
        expect(!asset->is_destroyed() && find_object(asset->instance_id) == asset,
               "DestroyImmediate ignores persistent_asset objects");
        asset->persistent_asset = false;
        player::destroy_immediate(asset);
        flush_graveyard();
    }
}

// ---- Test 6: ObjectRemap, FieldReadLabel, ByteReader::aligned_string_view ----

void test_object_remap_and_string_view() {
    // ObjectRemap: insert, update, lookup, and rehash across 200 entries.
    {
        assets::ObjectRemap map;
        map.scene_objects_only = true;
        std::vector<Object*> keys;
        std::vector<Object*> vals;
        keys.reserve(200);
        vals.reserve(200);
        for (int i = 0; i < 200; i++) {
            auto* k = new Placeholder();
            auto* v = new Placeholder();
            keys.push_back(k);
            vals.push_back(v);
            map.insert(k, v);
        }
        expect_eq(map.used, size_t(200), "ObjectRemap tracks 200 distinct entries after rehash");
        bool all_ok = true;
        for (int i = 0; i < 200; i++) {
            Object* found = nullptr;
            if (!map.lookup(keys[i], found) || found != vals[i]) all_ok = false;
        }
        expect(all_ok, "ObjectRemap resolves all 200 keys after multiple rehashes");

        // Update existing key and verify absent key misses.
        map.insert(keys[0], vals[1]);
        expect_eq(map.used, size_t(200), "ObjectRemap update does not inflate entry count");
        expect(map.find_or_null(keys[0]) == vals[1], "ObjectRemap update overwrites value");
        auto* absent = new Placeholder();
        Object* out = vals[0];
        expect(!map.lookup(absent, out) && map.find_or_null(absent) == nullptr,
               "ObjectRemap returns false/null for absent keys");

        player::destroy_immediate(absent);
        for (Object* o : keys) player::destroy_immediate(o);
        for (Object* o : vals) player::destroy_immediate(o);
        flush_graveyard();
    }

    // FieldReadLabel::format
    {
        std::string full = "CustomLabel";
        assets::FieldReadLabel l1;
        l1.full = &full;
        expect(l1.format() == "CustomLabel", "FieldReadLabel prefers explicit full string");

        assets::FieldReadLabel l2;
        l2.class_name = "MyScript";
        l2.file_name = "resources.assets";
        l2.path_id = 42;
        expect(l2.format() == "MyScript (resources.assets path id 42)",
               "FieldReadLabel lazily formats class, file, and path id");
    }

    // ByteReader::aligned_string_view
    {
        // len=5 ("hello") + 3 padding bytes, then len=0 (""), then len=4 ("test").
        const uint8_t buf[] = {
            5, 0, 0, 0, 'h', 'e', 'l', 'l', 'o', 0, 0, 0,
            0, 0, 0, 0,
            4, 0, 0, 0, 't', 'e', 's', 't',
        };
        serialize::ByteReader r(buf, sizeof buf);
        const char* p = nullptr;
        uint32_t n = 0;
        expect(r.aligned_string_view(p, n) && n == 5 && std::string_view(p, n) == "hello" && r.pos() == 12,
               "aligned_string_view reads non-aligned string and advances to 4-byte boundary");
        expect(r.aligned_string_view(p, n) && n == 0 && r.pos() == 16,
               "aligned_string_view reads empty string");
        expect(r.aligned_string_view(p, n) && n == 4 && std::string_view(p, n) == "test" && r.pos() == 24,
               "aligned_string_view reads 4-byte aligned string");

        // Truncated string must fail cleanly.
        const uint8_t bad[] = {10, 0, 0, 0, 'a', 'b', 'c', 'd'};
        serialize::ByteReader rb(bad, sizeof bad);
        expect(!rb.aligned_string_view(p, n) && !rb.ok(),
               "aligned_string_view fails on out-of-bounds length");
    }
}

// ---- Test 7: SetActive edge cases (PlayableDirector reparent/inactive reset, sub-emitter reconciliation) ----

void test_set_active_director_and_sub_emitter_edge_cases() {
    // 1. Reparenting a director child onto an active parent + destroying an unrelated director during OnEnable
    //    must still trigger Play On Awake on the moved child's PlayableDirector.
    {
        GameObject* other_parent = make_go("ActiveOtherParent", nullptr, true);
        GameObject* unrelated_go = make_go("UnrelatedDirectorGo", nullptr, true);
        auto* unrelated_pd = new PlayableDirector();
        unrelated_go->add_component(unrelated_pd);

        GameObject* root = make_go("ReparentRoot", nullptr, false);
        player::create_script(root, as_il2cpp(&g_reparent_and_destroy_on_enable));
        GameObject* dir_child = make_go("DirChild", root->transform(), true);
        auto* pd = new PlayableDirector();
        pd->enabled = true;
        pd->initial_state = 1;
        pd->play_state = 0;
        pd->graph_active = false;
        pd->started_initial = false;
        dir_child->add_component(pd);

        g_reparent_child = dir_child;
        g_reparent_target = other_parent;
        g_unrelated_director = unrelated_pd;

        player::set_active(root, true);

        expect(dir_child->transform()->parent == other_parent->transform(),
               "OnEnable reparented director child onto active other parent");
        expect(unrelated_pd->is_destroyed(), "OnEnable destroyed unrelated PlayableDirector");
        expect(pd->started_initial && pd->play_state == 1 && pd->graph_active,
               "moved director child still plays on awake after director generation bump");

        g_reparent_child = nullptr;
        g_reparent_target = nullptr;
        g_unrelated_director = nullptr;
        player::destroy_immediate(dir_child);
        player::destroy_immediate(root);
        player::destroy_immediate(other_parent);
        player::destroy_immediate(unrelated_go);
        flush_graveyard();
    }

    // 2. Activating a parent must still clear playback state/graph on still-inactive descendant PlayableDirectors.
    {
        GameObject* root = make_go("ActivateRoot", nullptr, false);
        GameObject* inactive_child = make_go("InactiveDirChild", root->transform(), false);
        auto* pd_child = new PlayableDirector();
        pd_child->play_state = 1;
        pd_child->graph_active = true;
        pd_child->started_initial = true;
        inactive_child->add_component(pd_child);

        GameObject* inactive_mid = make_go("InactiveMid", root->transform(), false);
        GameObject* grand = make_go("ActiveSelfUnderInactiveMid", inactive_mid->transform(), true);
        auto* pd_grand = new PlayableDirector();
        pd_grand->play_state = 1;
        pd_grand->graph_active = true;
        pd_grand->started_initial = true;
        grand->add_component(pd_grand);

        player::set_active(root, true);

        expect(root->active_in_hierarchy(), "root activated");
        expect(!inactive_child->active_in_hierarchy() && !grand->active_in_hierarchy(),
               "descendants under inactive branches remain inactive");
        expect(pd_child->play_state == 0 && !pd_child->graph_active && !pd_child->started_initial,
               "activating parent clears inactive child PlayableDirector playback state and graph");
        expect(pd_grand->play_state == 0 && !pd_grand->graph_active && !pd_grand->started_initial,
               "activating parent clears activeSelf descendant under inactive intermediate PlayableDirector");

        player::destroy_immediate(root);
        flush_graveyard();
    }

    // 3. First-time ParticleSystem sub-emitter reconciliation under inactive branches must run on parent activation
    //    before script callbacks and before particles::update(), so destroying the parent PS and activating the child
    //    leaves the child marked as a sub-emitter (emitting nothing on its own).
    {
        // Drain any prior pending systems first.
        particles::update(0.016f, 0.016f, 0.05f);
        expect(!particles::has_unreconciled(), "no pending particle systems before sub-emitter test");

        // 3a. Parent PS destroyed and inactive child activated inside root's OnEnable (before particles::update).
        GameObject* root = make_go("SubEmitterRootCb", nullptr, false);
        auto* root_ps = new particles::ParticleSystem();
        root->add_component(root_ps);
        player::create_script(root, as_il2cpp(&g_destroy_ps_and_enable_child_on_enable));

        GameObject* child = make_go("SubEmitterChildCb", root->transform(), false);
        auto* child_ps = new particles::ParticleSystem();
        child_ps->edit().main.play_on_awake = true;
        child_ps->edit().emission.rate_over_time = particles::MinMaxCurve{100.0f};
        child->add_component(child_ps);
        auto& subs = root_ps->edit().sub_emitters.ensure();
        subs.enabled = true;
        subs.emitters.push_back({child_ps->instance_id, 0, 0, 1.0f});

        expect(particles::has_unreconciled() && !child_ps->reconciled,
               "newly created inactive sub-emitter starts unreconciled");
        g_sub_emitter_root_ps = root_ps;
        g_sub_emitter_child = child;
        g_sub_emitter_reconciled_before_on_enable = false;

        player::set_active(root, true);

        expect(g_sub_emitter_reconciled_before_on_enable,
               "inactive child sub-emitter reconciled before root OnEnable callback");
        expect(root_ps->is_destroyed() && child->active_in_hierarchy(),
               "OnEnable destroyed root PS and activated sub-emitter child");
        expect(child_ps->reconciled && child_ps->sub_emitter,
               "sub-emitter child retains sub_emitter=true after root PS destroyed");
        particles::update(0.1f, 0.1f, 0.05f);
        expect_eq(child_ps->particle_count(), 0,
                  "sub-emitter child does not emit on its own after root PS destroyed in OnEnable");

        g_sub_emitter_root_ps = nullptr;
        g_sub_emitter_child = nullptr;
        player::destroy_immediate(root);
        flush_graveyard();

        // 3b. Direct sequence without callbacks: activate root -> destroy root PS -> activate child -> update.
        GameObject* root2 = make_go("SubEmitterRootDirect", nullptr, false);
        auto* root_ps2 = new particles::ParticleSystem();
        root2->add_component(root_ps2);
        GameObject* child2 = make_go("SubEmitterChildDirect", root2->transform(), false);
        auto* child_ps2 = new particles::ParticleSystem();
        child_ps2->edit().main.play_on_awake = true;
        child_ps2->edit().emission.rate_over_time = particles::MinMaxCurve{100.0f};
        child2->add_component(child_ps2);
        auto& subs2 = root_ps2->edit().sub_emitters.ensure();
        subs2.enabled = true;
        subs2.emitters.push_back({child_ps2->instance_id, 0, 0, 1.0f});

        player::set_active(root2, true);
        expect(child_ps2->reconciled && child_ps2->sub_emitter,
               "activating root reconciles inactive child sub-emitter immediately");
        player::destroy_immediate(root_ps2);
        player::set_active(child2, true);
        particles::update(0.1f, 0.1f, 0.05f);
        expect(child_ps2->sub_emitter && child_ps2->particle_count() == 0,
               "activating sub-emitter child after destroying root PS emits nothing on its own");

        player::destroy_immediate(root2);
        flush_graveyard();
    }

    // 4. Director reconciliation order: inactive earlier sibling must be cleared BEFORE a later active sibling's
    //    Play On Awake Timeline activates it (so the earlier sibling restarts from initial_time, matching main). The
    //    played Timeline applies in its first directors' pass, which director_evaluate stands for here.
    {
        GameObject* root = make_go("TimelineOrderRoot", nullptr, false);
        GameObject* first_child = make_go("InactiveFirst", root->transform(), false);
        GameObject* second_child = make_go("ActiveSecond", root->transform(), true);

        auto* first = new PlayableDirector();
        first_child->add_component(first);
        first->enabled = true;
        first->initial_state = 1;
        first->initial_time = 1.0;
        player::director_play(first);
        first->time = 10.0;

        auto* second = new PlayableDirector();
        second_child->add_component(second);
        second->enabled = true;
        second->initial_state = 1;
        second->tracks_parsed = true;
        auto& track = second->activation_tracks.emplace_back();
        track.target_id = first_child->instance_id;
        track.clips.push_back({0.0, 5.0});

        player::set_active(root, true);
        player::director_evaluate(second);
        expect(first_child->active_in_hierarchy(), "later sibling Play On Awake Timeline activates earlier sibling");
        expect_near(float(first->time), 1.0f, 1e-4f,
                    "earlier inactive sibling director cleared before later sibling activates it (restarts at initial_time)");

        player::destroy_immediate(root);
        flush_graveyard();
    }

    // 5. Toggling activeSelf under an inactive ancestor must NOT reconcile ParticleSystems early.
    {
        GameObject* root = make_go("InactiveAncestorRoot", nullptr, false);
        auto* parent_ps = new particles::ParticleSystem();
        root->add_component(parent_ps);
        GameObject* child = make_go("InactiveChildToggle", root->transform(), false);
        auto* child_ps = new particles::ParticleSystem();
        child_ps->edit().main.play_on_awake = true;
        child_ps->edit().emission.rate_over_time = particles::MinMaxCurve{100.0f};
        child->add_component(child_ps);
        auto& sub = parent_ps->edit().sub_emitters.ensure();
        sub.enabled = true;
        sub.emitters.push_back({child_ps->instance_id, 0, 0, 1.0f});

        player::set_active(child, true);
        expect(!child_ps->reconciled,
               "changing activeSelf under an inactive ancestor leaves particle reconciliation pending");
        player::destroy_immediate(parent_ps);
        player::set_active(root, true);
        particles::update(0.1f, 0.1f, 0.05f);
        expect(!child_ps->sub_emitter && child_ps->particle_count() > 0,
               "child emits independently when parent PS is destroyed before hierarchy activation");

        player::destroy_immediate(root);
        flush_graveyard();
    }

    // 6. Worker-thread ParticleSystem constructed before attachment stays pending across particles::update()
    //    and decrements cleanly on destroy/graveyard flush.
    {
        particles::update(0.1f, 0.1f, 0.05f);
        particles::ParticleSystem* ps = nullptr;
        std::thread loader([&] { ps = new particles::ParticleSystem(); });
        loader.join();
        expect(particles::has_unreconciled(), "worker construction increments pending count");
        player::destroy_immediate(ps);
        expect(!particles::has_unreconciled(), "destroying pending worker system decrements count");
        flush_graveyard();
        expect(!particles::has_unreconciled(), "graveyard flush does not decrement twice");

        GameObject* root = make_go("LateAttachRoot", nullptr, false);
        auto* parent_ps = new particles::ParticleSystem();
        root->add_component(parent_ps);
        GameObject* child = make_go("LateAttachChild", root->transform(), false);
        particles::ParticleSystem* child_ps = nullptr;
        std::thread loader2([&] { child_ps = new particles::ParticleSystem(); });
        loader2.join();
        particles::update(0.1f, 0.1f, 0.05f);
        expect(!child_ps->reconciled && particles::has_unreconciled(),
               "update leaves unattached worker ParticleSystem pending for late attachment");
        child->add_component(child_ps);
        auto& sub = parent_ps->edit().sub_emitters.ensure();
        sub.enabled = true;
        sub.emitters.push_back({child_ps->instance_id, 0, 0, 1.0f});

        player::set_active(root, true);
        expect(child_ps->reconciled && child_ps->sub_emitter,
               "late-attached worker ParticleSystem under inactive branch is classified on parent activation");
        player::destroy_immediate(parent_ps);
        player::set_active(child, true);
        expect(child_ps->sub_emitter, "late-attached sub-emitter retains classification after parent PS destroyed");

        player::destroy_immediate(root);
        flush_graveyard();
    }
}

// ---- Test 8: Physics2D TriggerStay fast-path + mid-contact handler add/remove/reparent ----

void test_physics2d_trigger_stay_handler_lifecycle() {
    physics2d::reset_for_test();
    physics2d::set_event_sink(nullptr);  // use default send_event sink

    auto add_trig_box = [](GameObject* go, Vector2 sz) {
        auto* c = new physics2d::Collider2D(ClassID::BoxCollider2D);
        c->size = sz;
        c->is_trigger = true;
        go->add_component(c);
        return c;
    };
    auto add_kin_body = [](GameObject* go) {
        auto* rb = new physics2d::Rigidbody2D();
        rb->body_type = 1;  // Kinematic
        go->add_component(rb);
        return rb;
    };

    GameObject* zone = make_go("StayZone", nullptr, true);
    physics2d::Collider2D* zone_c = add_trig_box(zone, {2, 2});

    GameObject* mover = make_go("StayMover", nullptr, true);
    add_kin_body(mover);
    GameObject* mover_child = make_go("MoverColChild", mover->transform(), true);
    physics2d::Collider2D* mover_c = add_trig_box(mover_child, {1, 1});

    g_trigger_stay_calls = 0;
    g_trigger_enter_calls = 0;
    g_trigger_exit_calls = 0;
    g_add_stay_target_in_enter = nullptr;

    // Step 1: Enter (no Stay handler on either side).
    physics2d::simulate(0.02f);
    expect(physics2d::touching(zone_c, mover_c), "overlapping triggers are recorded in pair state");
    expect_eq(g_trigger_stay_calls, 0, "no Stay calls on Enter step");

    // Step 2: Continuing overlap with NO OnTriggerStay2D handler -> TriggerStay skipped from g_events, pair kept.
    physics2d::simulate(0.02f);
    expect(physics2d::touching(zone_c, mover_c), "pair state stays exact when unlistened TriggerStay is skipped");
    if (!std::getenv("RADICAL_REVIEW_BASELINE"))
        expect(physics2d::last_events().empty(), "unlistened TriggerStay is skipped from generated events");

    // Step 3: Add an OnTriggerStay2D handler mid-contact on zone -> fires on next step.
    Component* stay_comp = player::add_component(zone, as_il2cpp(&g_trigger_stay_listener));
    expect(stay_comp != nullptr, "added TriggerStayListener mid-contact");
    physics2d::simulate(0.02f);
    expect_eq(g_trigger_stay_calls, 1, "adding OnTriggerStay2D handler mid-contact receives TriggerStay");

    // Step 4: Remove the handler mid-contact -> TriggerStay stops and is skipped again.
    player::destroy_immediate(stay_comp);
    physics2d::simulate(0.02f);
    expect_eq(g_trigger_stay_calls, 1, "removing OnTriggerStay2D handler mid-contact stops TriggerStay");
    if (!std::getenv("RADICAL_REVIEW_BASELINE"))
        expect(physics2d::last_events().empty() && physics2d::touching(zone_c, mover_c),
               "after removing handler, unlistened TriggerStay is skipped while pair stays touching");

    // Step 5: Add OnTriggerStay2D handler on attached Rigidbody2D parent GameObject -> receives TriggerStay.
    Component* rb_stay = player::add_component(mover, as_il2cpp(&g_trigger_stay_listener));
    physics2d::simulate(0.02f);
    expect_eq(g_trigger_stay_calls, 2, "OnTriggerStay2D on attached Rigidbody2D parent receives TriggerStay");
    player::destroy_immediate(rb_stay);
    physics2d::simulate(0.02f);
    expect_eq(g_trigger_stay_calls, 2, "removing RB parent OnTriggerStay2D stops TriggerStay");

    // Step 6: Second pair enters and its OnTriggerEnter2D adds TriggerStayListener to `zone` mid-step ->
    //         first continuing pair MUST receive TriggerStay in that very same step!
    GameObject* zone2 = make_go("EnterZone2", nullptr, true);
    zone2->transform()->set_position({10, 0, 0});
    add_trig_box(zone2, {2, 2});
    player::add_component(zone2, as_il2cpp(&g_trigger_enter_adds_stay));
    GameObject* mover2 = make_go("EnterMover2", nullptr, true);
    mover2->transform()->set_position({10, 0, 0});
    add_kin_body(mover2);
    add_trig_box(mover2, {1, 1});
    g_add_stay_target_in_enter = zone;

    physics2d::simulate(0.02f);
    expect_eq(g_trigger_enter_calls, 1, "second pair OnTriggerEnter2D fired");
    expect_eq(g_trigger_stay_calls, 3,
              "OnTriggerStay2D handler added inside OnTriggerEnter2D fires on continuing pair in the same step");

    // Step 7: Move mover out of zone -> TriggerExit fires and touching() clears.
    mover->transform()->set_position({50, 0, 0});
    physics2d::simulate(0.02f);
    expect(!physics2d::touching(zone_c, mover_c), "moving apart clears touching() pair state");
    expect_eq(g_trigger_exit_calls, 1, "TriggerExit fires when overlapping triggers separate");

    // Review repro: arm an earlier Stay to install a receiver on a later continuing
    // pair. Arrange explicit positive IDs so zone2/mover2 sort before zone/mover.
    auto* zone2_c = static_cast<physics2d::Collider2D*>(zone2->components[1]);
    auto* mover2_c = static_cast<physics2d::Collider2D*>(mover2->components[2]);
    expect(set_instance_id(zone2_c, 1000001) && set_instance_id(mover2_c, 1000002) &&
               set_instance_id(zone_c, 1000003) && set_instance_id(mover_c, 1000004),
           "review: installer event sorts before newly listening event");
    for (Component* c : std::vector<Component*>(zone->components))
        if (c->managed_class.load() == as_il2cpp(&g_trigger_stay_listener)) player::destroy_immediate(c);
    mover->transform()->set_position({0, 0, 0});
    physics2d::reset_for_test();
    physics2d::simulate(0.02f);  // Both pairs enter and no handler target is armed.
    player::add_component(zone2, as_il2cpp(&g_trigger_stay_adds_stay));
    g_add_stay_target_in_enter = zone;
    const int stays_before = g_trigger_stay_calls;
    physics2d::simulate(0.02f);
    expect(g_add_stay_target_in_enter == nullptr && physics2d::touching(zone_c, mover_c),
           "review: earlier Stay added the handler while the later pair stayed touching");
    expect_eq(g_trigger_stay_calls, stays_before + 1,
              "review: listener added by an earlier Stay receives its later Stay immediately");

    g_add_stay_target_in_enter = nullptr;
    player::destroy_immediate(mover2);
    player::destroy_immediate(zone2);
    player::destroy_immediate(mover);
    player::destroy_immediate(zone);
    flush_graveyard();
    physics2d::reset_for_test();
}

}  // namespace

RADICAL_TEST_MAIN() {
    install_fake_runtime();
    test_deep_hierarchy_clone();
    test_direct_instantiation();
    test_internal_reference_remapping();
    test_world_position_stays();
    test_direct_game_object_bindings();
    test_direct_object_lifetime();
    test_require_component();
    test_graveyard_deferral();
    test_object_remap_and_string_view();
    test_set_active_director_and_sub_emitter_edge_cases();
    test_physics2d_trigger_stay_handler_lifecycle();
    return radical::test::summary("instantiate");
}

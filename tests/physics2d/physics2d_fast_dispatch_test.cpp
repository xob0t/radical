// Unit tests for generic Physics2D fast-dispatch and single-walk zero-alloc query optimizations:
// 1. Listener-mask skipping for Stay/Enter/Exit in world.cpp (dynamic AddComponent between steps and mid-dispatch,
//    custom g_sink preservation, RADICAL_PHYSICS2D_EVENT_HASH preservation, and no-managed-runtime preservation).
// 2. Zero-alloc send_physics_message fast path in player.cpp (exact delivery order including >16-component overflow,
//    disabled MonoBehaviour delivery, parameterless vs 1-arg overload, IEnumerator coroutine start, mid-dispatch
//    DestroyImmediate & SetActive(false) safety) and Physics2D.reuseCollisionCallbacks on vs off (including re-entrant
//    nested CollisionExit isolation).
// 3. Single-walk BVH & zero-alloc SmallBuf queries in query.cpp and bindings/physics2d.cpp (LinecastAll, LinecastArray
//    including length==1 fast path, RaycastAll/RaycastArray, OverlapPoint/Circle/Box/Capsule with >32 hit/collider
//    overflow, depth/normal/layer/trigger filtering, queriesStartInColliders, and zero-distance/zero-length edge cases).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "bindings/marshal.h"
#include "core/object.h"
#include "core/profile.h"
#include "physics2d/physics2d.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "test_assert.h"

namespace {

using namespace radical;
using namespace radical::physics2d;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);
    if (!ok) g_failures++;
}

// ---- Minimal fake IL2CPP runtime (supports Collision2D/ContactPoint2D, arrays, IEnumerator coroutines) ----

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
    const FakeType* ret = nullptr;
    std::function<Il2CppObject*(void* self, void** args)> impl;
};
struct FakeField {
    const char* name = "";
    size_t offset = 0;
};
struct FakeClass {
    const char* ns = "Game";
    const char* name = "";
    const char* image_name = "Assembly-CSharp.dll";
    FakeClass* parent = nullptr;
    int32_t instance_size = 64;
    int32_t array_elem_size = 0;
    std::vector<FakeMethod> methods;
    std::vector<FakeField> fields;
};
struct FakeImage {
    const char* name = "";
};
struct FakeAssembly {
    const FakeImage* image = nullptr;
};

struct FakeContactPoint2D {
    Vector2 m_Point{0, 0};
    Vector2 m_Normal{0, 0};
    Vector2 m_RelativeVelocity{0, 0};
    float m_Friction = 0;
    float m_Bounciness = 0;
    float m_Separation = 0;
    float m_NormalImpulse = 0;
    float m_TangentImpulse = 0;
    int32_t m_Collider = 0;
    int32_t m_OtherCollider = 0;
    int32_t m_Rigidbody = 0;
    int32_t m_OtherRigidbody = 0;
    int32_t m_Enabled = 0;
};

struct FakeCollision2D {
    uint8_t header[16] = {};
    int32_t m_Collider = 0;
    int32_t m_OtherCollider = 0;
    int32_t m_Rigidbody = 0;
    int32_t m_OtherRigidbody = 0;
    Vector2 m_RelativeVelocity{0, 0};
    int32_t m_Enabled = 0;
    int32_t m_ContactCount = 0;
    Il2CppArray* m_ReusedContacts = nullptr;
    Il2CppArray* m_LegacyContacts = nullptr;
};

struct FakeArrayHeader {
    FakeClass* klass = nullptr;
    void* monitor = nullptr;
    void* bounds = nullptr;
    uintptr_t length = 0;
};

struct FakeBoxedBool {
    uint8_t header[16] = {};
    uint8_t value = 0;
};
FakeBoxedBool g_box_true{{}, 1};
FakeBoxedBool g_box_false{{}, 0};

struct FakeEnumerator {
    uint8_t header[16] = {};
    int move_next_calls = 0;
};

FakeImage g_unity_img{"UnityEngine.CoreModule.dll"};
FakeImage g_phys_img{"UnityEngine.Physics2DModule.dll"};
FakeImage g_game_img{"Assembly-CSharp.dll"};
FakeImage g_mscorlib_img{"mscorlib.dll"};
FakeAssembly g_asms[4] = {{&g_unity_img}, {&g_phys_img}, {&g_game_img}, {&g_mscorlib_img}};
const Il2CppAssembly* g_asm_ptrs[4] = {
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[0]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[1]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[2]),
    reinterpret_cast<const Il2CppAssembly*>(&g_asms[3]),
};

FakeClass g_sys_object;
FakeClass g_sys_ienumerator;
FakeClass g_ue_object;
FakeClass g_ue_game_object;
FakeClass g_ue_component;
FakeClass g_ue_transform;
FakeClass g_ue_behaviour;
FakeClass g_ue_mono_behaviour;
FakeClass g_ue_camera;
FakeClass g_ue_collider2d;
FakeClass g_ue_collision2d;
FakeClass g_ue_contact_point2d;
FakeClass g_ue_coroutine;
FakeClass g_fake_enum_cls;

FakeType g_type_object{IL2CPP_TYPE_CLASS, &g_sys_object, false};
FakeType g_type_ienumerator{IL2CPP_TYPE_CLASS, &g_sys_ienumerator, false};
FakeType g_type_collider2d{IL2CPP_TYPE_CLASS, &g_ue_collider2d, false};
FakeType g_type_collision2d{IL2CPP_TYPE_CLASS, &g_ue_collision2d, false};

std::vector<FakeClass*> g_all_classes;
std::unordered_map<const void*, FakeClass*> g_object_class;
std::vector<std::unique_ptr<uint8_t[]>> g_managed_allocs;
std::vector<void*> g_gc_handles;

Il2CppClass* as_il2cpp(FakeClass* k) { return reinterpret_cast<Il2CppClass*>(k); }
FakeClass* as_fake(Il2CppClass* k) { return reinterpret_cast<FakeClass*>(k); }
const FakeMethod* as_method(const MethodInfo* m) { return reinterpret_cast<const FakeMethod*>(m); }

void register_class(FakeClass& c, const char* ns, const char* name, const char* img, FakeClass* parent,
                    int32_t instance_size = 64, int32_t array_elem_size = 0) {
    c.ns = ns;
    c.name = name;
    c.image_name = img;
    c.parent = parent;
    c.instance_size = instance_size;
    c.array_elem_size = array_elem_size;
    g_all_classes.push_back(&c);
}

void add_field(FakeClass& c, const char* name, size_t offset) { c.fields.push_back({name, offset}); }

void add_method(FakeClass& c, const char* name, std::vector<const FakeType*> params, const FakeType* ret,
                std::function<Il2CppObject*(void*, void**)> impl) {
    FakeMethod m;
    m.name = name;
    m.owner = &c;
    m.params = std::move(params);
    m.ret = ret;
    m.impl = std::move(impl);
    c.methods.push_back(std::move(m));
}

Il2CppObject* alloc_managed(FakeClass* k, size_t bytes) {
    auto buf = std::make_unique<uint8_t[]>(bytes);
    std::memset(buf.get(), 0, bytes);
    void* p = buf.get();
    g_object_class[p] = k;
    g_managed_allocs.push_back(std::move(buf));
    return reinterpret_cast<Il2CppObject*>(p);
}

void install_fake_il2cpp() {
    g_all_classes.clear();
    g_object_class.clear();
    g_managed_allocs.clear();
    g_gc_handles.clear();

    register_class(g_sys_object, "System", "Object", "mscorlib.dll", nullptr, 32);
    register_class(g_sys_ienumerator, "System.Collections", "IEnumerator", "mscorlib.dll", &g_sys_object, 32);
    register_class(g_ue_object, "UnityEngine", "Object", "UnityEngine.CoreModule.dll", &g_sys_object, 48);
    add_field(g_ue_object, "m_CachedPtr", 16);
    register_class(g_ue_game_object, "UnityEngine", "GameObject", "UnityEngine.CoreModule.dll", &g_ue_object, 48);
    register_class(g_ue_component, "UnityEngine", "Component", "UnityEngine.CoreModule.dll", &g_ue_object, 48);
    register_class(g_ue_transform, "UnityEngine", "Transform", "UnityEngine.CoreModule.dll", &g_ue_component, 48);
    register_class(g_ue_behaviour, "UnityEngine", "Behaviour", "UnityEngine.CoreModule.dll", &g_ue_component, 48);
    register_class(g_ue_mono_behaviour, "UnityEngine", "MonoBehaviour", "UnityEngine.CoreModule.dll", &g_ue_behaviour,
                   48);
    register_class(g_ue_camera, "UnityEngine", "Camera", "UnityEngine.CoreModule.dll", &g_ue_behaviour, 48);
    register_class(g_ue_collider2d, "UnityEngine", "Collider2D", "UnityEngine.Physics2DModule.dll", &g_ue_behaviour, 48);
    register_class(g_ue_coroutine, "UnityEngine", "Coroutine", "UnityEngine.CoreModule.dll", &g_sys_object, 32);
    add_field(g_ue_coroutine, "m_Ptr", 16);

    register_class(g_ue_collision2d, "UnityEngine", "Collision2D", "UnityEngine.Physics2DModule.dll", &g_sys_object,
                   int32_t(sizeof(FakeCollision2D)));
    add_field(g_ue_collision2d, "m_Collider", offsetof(FakeCollision2D, m_Collider));
    add_field(g_ue_collision2d, "m_OtherCollider", offsetof(FakeCollision2D, m_OtherCollider));
    add_field(g_ue_collision2d, "m_Rigidbody", offsetof(FakeCollision2D, m_Rigidbody));
    add_field(g_ue_collision2d, "m_OtherRigidbody", offsetof(FakeCollision2D, m_OtherRigidbody));
    add_field(g_ue_collision2d, "m_RelativeVelocity", offsetof(FakeCollision2D, m_RelativeVelocity));
    add_field(g_ue_collision2d, "m_Enabled", offsetof(FakeCollision2D, m_Enabled));
    add_field(g_ue_collision2d, "m_ContactCount", offsetof(FakeCollision2D, m_ContactCount));
    add_field(g_ue_collision2d, "m_ReusedContacts", offsetof(FakeCollision2D, m_ReusedContacts));
    add_field(g_ue_collision2d, "m_LegacyContacts", offsetof(FakeCollision2D, m_LegacyContacts));

    register_class(g_ue_contact_point2d, "UnityEngine", "ContactPoint2D", "UnityEngine.Physics2DModule.dll",
                   &g_sys_object, int32_t(sizeof(FakeContactPoint2D)), int32_t(sizeof(FakeContactPoint2D)));
    // Value-type fields offset from boxed header (16 bytes); collision_layout() subtracts m_Point's offset.
    constexpr size_t kBoxHdr = 16;
    add_field(g_ue_contact_point2d, "m_Point", kBoxHdr + offsetof(FakeContactPoint2D, m_Point));
    add_field(g_ue_contact_point2d, "m_Normal", kBoxHdr + offsetof(FakeContactPoint2D, m_Normal));
    add_field(g_ue_contact_point2d, "m_RelativeVelocity", kBoxHdr + offsetof(FakeContactPoint2D, m_RelativeVelocity));
    add_field(g_ue_contact_point2d, "m_Friction", kBoxHdr + offsetof(FakeContactPoint2D, m_Friction));
    add_field(g_ue_contact_point2d, "m_Bounciness", kBoxHdr + offsetof(FakeContactPoint2D, m_Bounciness));
    add_field(g_ue_contact_point2d, "m_Separation", kBoxHdr + offsetof(FakeContactPoint2D, m_Separation));
    add_field(g_ue_contact_point2d, "m_NormalImpulse", kBoxHdr + offsetof(FakeContactPoint2D, m_NormalImpulse));
    add_field(g_ue_contact_point2d, "m_TangentImpulse", kBoxHdr + offsetof(FakeContactPoint2D, m_TangentImpulse));
    add_field(g_ue_contact_point2d, "m_Collider", kBoxHdr + offsetof(FakeContactPoint2D, m_Collider));
    add_field(g_ue_contact_point2d, "m_OtherCollider", kBoxHdr + offsetof(FakeContactPoint2D, m_OtherCollider));
    add_field(g_ue_contact_point2d, "m_Rigidbody", kBoxHdr + offsetof(FakeContactPoint2D, m_Rigidbody));
    add_field(g_ue_contact_point2d, "m_OtherRigidbody", kBoxHdr + offsetof(FakeContactPoint2D, m_OtherRigidbody));
    add_field(g_ue_contact_point2d, "m_Enabled", kBoxHdr + offsetof(FakeContactPoint2D, m_Enabled));

    register_class(g_fake_enum_cls, "Game", "FakeEnumerator", "Assembly-CSharp.dll", &g_sys_ienumerator,
                   int32_t(sizeof(FakeEnumerator)));
    add_method(g_fake_enum_cls, "MoveNext", {}, nullptr, [](void* self, void**) -> Il2CppObject* {
        auto* e = static_cast<FakeEnumerator*>(self);
        e->move_next_calls++;
        // Return true once so start_coroutine keeps the coroutine alive, then false.
        return reinterpret_cast<Il2CppObject*>(e->move_next_calls == 1 ? &g_box_true : &g_box_false);
    });
    add_method(g_fake_enum_cls, "get_Current", {}, &g_type_object,
               [](void*, void**) -> Il2CppObject* { return nullptr; });

    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return reinterpret_cast<Il2CppDomain*>(uintptr_t(1)); };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* size) -> const Il2CppAssembly** {
        if (size) *size = 4;
        return g_asm_ptrs;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly* a) -> const Il2CppImage* {
        return a ? reinterpret_cast<const Il2CppImage*>(reinterpret_cast<const FakeAssembly*>(a)->image) : nullptr;
    };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage* img) -> const char* {
        return img ? reinterpret_cast<const FakeImage*>(img)->name : "";
    };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage* img, const char* ns, const char* name) -> Il2CppClass* {
        const char* img_name = img ? reinterpret_cast<const FakeImage*>(img)->name : "";
        for (FakeClass* c : g_all_classes) {
            if (std::strcmp(c->image_name, img_name) == 0 && std::strcmp(c->ns, ns) == 0 &&
                std::strcmp(c->name, name) == 0)
                return as_il2cpp(c);
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_name = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->name : ""; };
    il2cpp::il2cpp_class_get_namespace = [](Il2CppClass* k) -> const char* { return k ? as_fake(k)->ns : ""; };
    il2cpp::il2cpp_class_get_parent = [](Il2CppClass* k) -> Il2CppClass* {
        return k && as_fake(k)->parent ? as_il2cpp(as_fake(k)->parent) : nullptr;
    };
    il2cpp::il2cpp_class_get_declaring_type = [](Il2CppClass*) -> Il2CppClass* { return nullptr; };
    il2cpp::il2cpp_class_get_image = [](Il2CppClass* k) -> const Il2CppImage* {
        if (!k) return nullptr;
        const char* n = as_fake(k)->image_name;
        if (std::strcmp(n, g_unity_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_unity_img);
        if (std::strcmp(n, g_phys_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_phys_img);
        if (std::strcmp(n, g_mscorlib_img.name) == 0) return reinterpret_cast<const Il2CppImage*>(&g_mscorlib_img);
        return reinterpret_cast<const Il2CppImage*>(&g_game_img);
    };
    il2cpp::il2cpp_class_get_assemblyname = [](const Il2CppClass*) -> const char* { return ""; };
    il2cpp::il2cpp_class_is_subclass_of = [](Il2CppClass* k, Il2CppClass* base, bool) -> bool {
        for (const FakeClass* cur = as_fake(k); cur; cur = cur->parent)
            if (cur == as_fake(base)) return true;
        return false;
    };
    il2cpp::il2cpp_class_instance_size = [](Il2CppClass* k) -> int32_t {
        return k && as_fake(k)->instance_size > 0 ? as_fake(k)->instance_size : 64;
    };
    il2cpp::il2cpp_class_get_methods = [](Il2CppClass* k, void** iter) -> const MethodInfo* {
        if (!k || !iter) return nullptr;
        FakeClass* fc = as_fake(k);
        const size_t idx = reinterpret_cast<uintptr_t>(*iter);
        if (idx >= fc->methods.size()) return nullptr;
        *iter = reinterpret_cast<void*>(uintptr_t(idx + 1));
        return reinterpret_cast<const MethodInfo*>(&fc->methods[idx]);
    };
    il2cpp::il2cpp_class_get_method_from_name = [](Il2CppClass* k, const char* name, int argc) -> const MethodInfo* {
        for (FakeClass* fc = as_fake(k); fc; fc = fc->parent) {
            for (const FakeMethod& m : fc->methods) {
                if (std::strcmp(m.name, name) == 0 && (argc < 0 || int(m.params.size()) == argc))
                    return reinterpret_cast<const MethodInfo*>(&m);
            }
        }
        return nullptr;
    };
    il2cpp::il2cpp_class_get_fields = [](Il2CppClass* k, void** iter) -> FieldInfo* {
        if (!k || !iter) return nullptr;
        FakeClass* fc = as_fake(k);
        const size_t idx = reinterpret_cast<uintptr_t>(*iter);
        if (idx >= fc->fields.size()) return nullptr;
        *iter = reinterpret_cast<void*>(uintptr_t(idx + 1));
        return reinterpret_cast<FieldInfo*>(&fc->fields[idx]);
    };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* k, const char* name) -> FieldInfo* {
        for (FakeClass* fc = as_fake(k); fc; fc = fc->parent) {
            for (FakeField& f : fc->fields)
                if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
        }
        return nullptr;
    };
    il2cpp::il2cpp_field_get_name = [](FieldInfo* f) -> const char* {
        return f ? reinterpret_cast<FakeField*>(f)->name : "";
    };
    il2cpp::il2cpp_field_get_offset = [](FieldInfo* f) -> size_t {
        return f ? reinterpret_cast<FakeField*>(f)->offset : 0;
    };
    il2cpp::il2cpp_field_get_flags = [](FieldInfo*) -> int { return 0; };
    il2cpp::il2cpp_field_get_type = [](FieldInfo*) -> const Il2CppType* { return nullptr; };
    il2cpp::il2cpp_type_get_type = [](const Il2CppType* t) -> int {
        return t ? reinterpret_cast<const FakeType*>(t)->type_enum : IL2CPP_TYPE_CLASS;
    };
    il2cpp::il2cpp_type_get_name = [](const Il2CppType*) -> char* {
        char* s = static_cast<char*>(std::malloc(2));
        s[0] = '?';
        s[1] = 0;
        return s;
    };
    il2cpp::il2cpp_free = [](void* p) { std::free(p); };
    il2cpp::il2cpp_class_array_element_size = [](const Il2CppClass* k) -> int32_t {
        return k ? reinterpret_cast<const FakeClass*>(k)->array_elem_size : 0;
    };
    il2cpp::il2cpp_array_object_header_size = []() -> uint32_t { return uint32_t(sizeof(FakeArrayHeader)); };
    il2cpp::il2cpp_array_length = [](Il2CppArray* arr) -> uint32_t {
        return arr ? uint32_t(reinterpret_cast<FakeArrayHeader*>(arr)->length) : 0;
    };
    il2cpp::il2cpp_array_new = [](Il2CppClass* elem_cls, uintptr_t len) -> Il2CppArray* {
        const size_t esz = elem_cls && as_fake(elem_cls)->array_elem_size > 0
                               ? size_t(as_fake(elem_cls)->array_elem_size)
                               : sizeof(void*);
        auto buf = std::make_unique<uint8_t[]>(sizeof(FakeArrayHeader) + len * esz);
        std::memset(buf.get(), 0, sizeof(FakeArrayHeader) + len * esz);
        auto* hdr = reinterpret_cast<FakeArrayHeader*>(buf.get());
        hdr->klass = as_fake(elem_cls);
        hdr->length = len;
        g_managed_allocs.push_back(std::move(buf));
        return reinterpret_cast<Il2CppArray*>(hdr);
    };
    il2cpp::il2cpp_object_new = [](const Il2CppClass* k) -> Il2CppObject* {
        auto* fc = const_cast<FakeClass*>(reinterpret_cast<const FakeClass*>(k));
        return alloc_managed(fc, fc && fc->instance_size > 0 ? size_t(fc->instance_size) : 64);
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* obj) -> Il2CppClass* {
        auto it = g_object_class.find(obj);
        return it != g_object_class.end() ? as_il2cpp(it->second) : nullptr;
    };
    il2cpp::il2cpp_object_unbox = [](Il2CppObject* obj) -> void* {
        return reinterpret_cast<uint8_t*>(obj) + 16;
    };
    il2cpp::il2cpp_method_get_name = [](const MethodInfo* m) -> const char* { return m ? as_method(m)->name : ""; };
    il2cpp::il2cpp_method_get_param_count = [](const MethodInfo* m) -> uint32_t {
        return m ? uint32_t(as_method(m)->params.size()) : 0;
    };
    il2cpp::il2cpp_method_get_param = [](const MethodInfo* m, uint32_t i) -> const Il2CppType* {
        if (!m || i >= as_method(m)->params.size()) return nullptr;
        return reinterpret_cast<const Il2CppType*>(as_method(m)->params[i]);
    };
    il2cpp::il2cpp_method_get_return_type = [](const MethodInfo* m) -> const Il2CppType* {
        return m && as_method(m)->ret ? reinterpret_cast<const Il2CppType*>(as_method(m)->ret) : nullptr;
    };
    il2cpp::il2cpp_method_is_instance = [](const MethodInfo*) -> bool { return true; };
    il2cpp::il2cpp_method_get_class = [](const MethodInfo* m) -> Il2CppClass* {
        return m && as_method(m)->owner ? as_il2cpp(as_method(m)->owner) : nullptr;
    };
    il2cpp::il2cpp_type_is_byref = [](const Il2CppType* t) -> bool {
        return t ? reinterpret_cast<const FakeType*>(t)->byref : false;
    };
    il2cpp::il2cpp_class_from_type = [](const Il2CppType* t) -> Il2CppClass* {
        return t && reinterpret_cast<const FakeType*>(t)->klass
                   ? as_il2cpp(reinterpret_cast<const FakeType*>(t)->klass)
                   : nullptr;
    };
    il2cpp::il2cpp_gc_alloc_fixed = [](size_t size) -> void* { return std::calloc(1, size); };
    il2cpp::il2cpp_gc_wbarrier_set_field = [](Il2CppObject*, void** target, void* value) { *target = value; };
    il2cpp::il2cpp_gchandle_new = [](Il2CppObject* obj, bool) -> Il2CppGCHandle {
        g_gc_handles.push_back(obj);
        return reinterpret_cast<Il2CppGCHandle>(obj);
    };
    il2cpp::il2cpp_gchandle_get_target = [](Il2CppGCHandle h) -> Il2CppObject* {
        return reinterpret_cast<Il2CppObject*>(h);
    };
    il2cpp::il2cpp_gchandle_free = [](Il2CppGCHandle) {};
    il2cpp::il2cpp_runtime_invoke = [](const MethodInfo* m, void* obj, void** params,
                                       Il2CppException** exc) -> Il2CppObject* {
        if (exc) *exc = nullptr;
        if (!m) return nullptr;
        const FakeMethod* fm = as_method(m);
        return fm->impl ? fm->impl(obj, params) : nullptr;
    };

    expect(managed::init(), "managed::init succeeds with fake IL2CPP table");
    reset_collision_cache_for_test();
    player::reset_physics_message_cache_for_test();
}

GameObject* make_go(const char* name, Vector3 pos, int32_t layer = 0) {
    GameObject* go = player::create_game_object(name);
    go->transform()->set_local_position(pos);
    go->layer = layer;
    go->scene_handle = 1;
    return go;
}

Collider2D* add_box(GameObject* go, Vector2 size, bool trigger = false) {
    auto* c = new Collider2D(ClassID::BoxCollider2D);
    c->size = size;
    c->is_trigger = trigger;
    c->managed_class = as_il2cpp(&g_ue_collider2d);
    go->add_component(c);
    mark_dirty();
    return c;
}

Collider2D* add_circle(GameObject* go, float r, bool trigger = false) {
    auto* c = new Collider2D(ClassID::CircleCollider2D);
    c->radius = r;
    c->is_trigger = trigger;
    c->managed_class = as_il2cpp(&g_ue_collider2d);
    go->add_component(c);
    mark_dirty();
    return c;
}

Rigidbody2D* add_body(GameObject* go, int32_t type = 0) {
    auto* rb = new Rigidbody2D();
    rb->body_type = type;
    go->add_component(rb);
    mark_dirty();
    return rb;
}

MonoBehaviour* add_script(GameObject* go, FakeClass* cls, bool awake = true, bool enabled = true) {
    auto* mb = new MonoBehaviour();
    mb->managed_class = as_il2cpp(cls);
    mb->did_awake = awake;
    mb->enabled = enabled;
    Il2CppObject* w = alloc_managed(cls, size_t(cls->instance_size));
    managed::bind_wrapper(mb, w);
    go->add_component(mb);
    return mb;
}

void destroy_go(GameObject* go) {
    if (!go || go->destroyed) return;
    for (Component* c : std::vector<Component*>(go->components)) retire_object(c);
    retire_object(go);
    flush_graveyard();
}

// ============================================================================================================
// Test 1: Listener-mask skipping for Stay/Enter/Exit, dynamic AddComponent, custom sink, and event_hash
// ============================================================================================================
void test_listener_mask_skipping() {
    static int trig_enter_calls = 0;
    static int trig_stay_calls = 0;
    static int coll_stay_calls = 0;
    static int coll_enter_calls = 0;
    static int coll_stay_contact_count = 0;
    static std::function<void()> on_trig_enter_hook;

    static FakeClass cls_trig_enter;
    register_class(cls_trig_enter, "Game", "TrigEnterScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(cls_trig_enter, "OnTriggerEnter2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
        trig_enter_calls++;
        if (on_trig_enter_hook) on_trig_enter_hook();
        return nullptr;
    });

    static FakeClass cls_trig_stay;
    register_class(cls_trig_stay, "Game", "TrigStayScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(cls_trig_stay, "OnTriggerStay2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
        trig_stay_calls++;
        return nullptr;
    });

    static FakeClass cls_coll_stay;
    register_class(cls_coll_stay, "Game", "CollStayScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(cls_coll_stay, "OnCollisionStay2D", {&g_type_collision2d}, nullptr,
               [](void*, void** args) -> Il2CppObject* {
                   coll_stay_calls++;
                   if (args && args[0]) {
                       auto* c = reinterpret_cast<FakeCollision2D*>(args[0]);
                       coll_stay_contact_count = c->m_ContactCount;
                   }
                   return nullptr;
               });

    static FakeClass cls_coll_enter;
    register_class(cls_coll_enter, "Game", "CollEnterScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
    add_method(cls_coll_enter, "OnCollisionEnter2D", {&g_type_collision2d}, nullptr, [](void*, void**) -> Il2CppObject* {
        coll_enter_calls++;
        return nullptr;
    });

    // 1a. Unlistened Trigger & Collision pairs emit zero Events into last_events() when default sink is active.
    {
        reset_for_test();
        set_event_sink(nullptr);  // default managed sink
        settings().gravity = {0, 0};

        GameObject* t_zone = make_go("t_zone", {0, 0, 0});
        Collider2D* tc = add_box(t_zone, {2, 2}, true);
        GameObject* t_actor = make_go("t_actor", {0, 0, 0});
        Collider2D* ac = add_box(t_actor, {1, 1}, false);
        add_body(t_actor, 1);  // kinematic

        GameObject* wall = make_go("wall", {10, 0, 0});
        Collider2D* wc = add_box(wall, {2, 2}, false);
        GameObject* mover = make_go("mover", {10, 0, 0});
        Collider2D* mc = add_box(mover, {1, 1}, false);
        Rigidbody2D* mrb = add_body(mover, 0);
        mrb->sleep_mode = 0;  // NeverSleep so CollisionStay would fire if listened

        fixed_update(0.02f);  // Enter step (neither side listens)
        expect(touching(tc, ac) && touching(wc, mc), "pairs are touching even when Enter events are skipped");
        expect(last_events().empty(), "unlistened Enter events skipped when no earlier callback runs");

        fixed_update(0.02f);  // Stay step (neither side listens)
        expect(last_events().empty(), "unlistened TriggerStay and CollisionStay skipped completely");

        // 1b. Dynamic AddComponent between steps immediately resumes Stay delivery on the next step.
        trig_stay_calls = 0;
        coll_stay_calls = 0;
        coll_stay_contact_count = 0;
        add_script(t_zone, &cls_trig_stay);
        add_script(mover, &cls_coll_stay);
        fixed_update(0.02f);
        expect(trig_stay_calls == 1, "dynamically added OnTriggerStay2D fires on the very next step");
        expect(coll_stay_calls == 1 && coll_stay_contact_count > 0,
               "dynamically added OnCollisionStay2D fires on the very next step with contacts");

        // 1c. Custom g_sink disables listener skipping completely.
        static int custom_events = 0;
        custom_events = 0;
        set_event_sink([](const Event&) { custom_events++; });
        GameObject* solo_a = make_go("solo_a", {30, 0, 0});
        add_box(solo_a, {2, 2}, true);
        GameObject* solo_b = make_go("solo_b", {30, 0, 0});
        add_box(solo_b, {1, 1}, false);
        add_body(solo_b, 1);
        fixed_update(0.02f);  // solo TriggerEnter + existing 2 stays
        expect(custom_events == 3, "custom g_sink receives unlistened TriggerEnter as well as Stays");
        custom_events = 0;
        fixed_update(0.02f);  // all 3 stays
        expect(custom_events == 3, "custom g_sink receives unlistened TriggerStay");

        // 1d. event_hash_mode() != 0 preserves unlistened CollisionStay in last_events().
        set_event_sink(nullptr);
        GameObject* c_a = make_go("c_a", {50, 0, 0});
        add_box(c_a, {2, 2}, false);
        GameObject* c_b = make_go("c_b", {50, 0, 0});
        add_box(c_b, {1, 1}, false);
        Rigidbody2D* c_rb = add_body(c_b, 0);
        c_rb->sleep_mode = 0;
        set_event_hash_mode_for_test(1);
        fixed_update(0.02f);  // Enter
        bool saw_coll_enter = false;
        for (const Event& e : last_events())
            if (e.kind == EventKind::CollisionEnter &&
                (e.collider_a == c_a->components[1]->instance_id || e.collider_b == c_a->components[1]->instance_id))
                saw_coll_enter = true;
        expect(saw_coll_enter, "event_hash_mode != 0 preserves unlistened CollisionEnter in last_events()");
        fixed_update(0.02f);  // Stay
        bool saw_coll_stay = false;
        for (const Event& e : last_events())
            if (e.kind == EventKind::CollisionStay &&
                (e.collider_a == c_a->components[1]->instance_id || e.collider_b == c_a->components[1]->instance_id))
                saw_coll_stay = true;
        expect(saw_coll_stay, "event_hash_mode != 0 preserves unlistened CollisionStay in last_events()");
        set_event_hash_mode_for_test(-1);

        destroy_go(t_zone);
        destroy_go(t_actor);
        destroy_go(wall);
        destroy_go(mover);
        destroy_go(solo_a);
        destroy_go(solo_b);
        destroy_go(c_a);
        destroy_go(c_b);
    }

    // 1e. Dynamic AddComponent MID-DISPATCH (same step!): an earlier OnTriggerEnter2D adds OnCollisionStay2D and
    //     OnTriggerStay2D to continuing pairs whose Stay events were initially skipped.
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};

        // Continuing collision pair (no listener initially).
        GameObject* ca = make_go("mid_ca", {0, 0, 0});
        add_box(ca, {2, 2}, false);
        GameObject* cb = make_go("mid_cb", {0, 0, 0});
        add_box(cb, {1, 1}, false);
        Rigidbody2D* crb = add_body(cb, 0);
        crb->sleep_mode = 0;

        // Continuing trigger pair (no listener initially).
        GameObject* ta = make_go("mid_ta", {10, 0, 0});
        add_box(ta, {2, 2}, true);
        GameObject* tb = make_go("mid_tb", {10, 0, 0});
        add_box(tb, {1, 1}, false);
        add_body(tb, 1);

        fixed_update(0.02f);  // Step 1: establish both continuing contacts (no listeners yet)
        expect(last_events().empty(), "mid-dispatch setup: step 1 has zero events");

        // Now add a new trigger pair that will fire OnTriggerEnter2D on Step 2 and dynamically AddComponent
        // Stay listeners to cb and ta during dispatch!
        GameObject* ea = make_go("mid_ea", {20, 0, 0});
        add_box(ea, {2, 2}, true);
        add_script(ea, &cls_trig_enter);
        GameObject* eb = make_go("mid_eb", {20, 0, 0});
        add_box(eb, {1, 1}, false);
        add_body(eb, 1);

        trig_enter_calls = 0;
        trig_stay_calls = 0;
        coll_stay_calls = 0;
        coll_stay_contact_count = 0;
        on_trig_enter_hook = [&]() {
            add_script(ta, &cls_trig_stay);
            add_script(cb, &cls_coll_stay);
        };

        fixed_update(0.02f);  // Step 2: TriggerEnter fires -> adds Stay scripts -> both Stays fire same step!
        on_trig_enter_hook = nullptr;
        expect(trig_enter_calls == 1, "mid-dispatch: TriggerEnter callback ran");
        expect(trig_stay_calls == 1, "mid-dispatch: dynamically added OnTriggerStay2D delivered in same step");
        expect(coll_stay_calls == 1 && coll_stay_contact_count > 0,
               "mid-dispatch: dynamically added OnCollisionStay2D delivered in same step with contacts");

        destroy_go(ca);
        destroy_go(cb);
        destroy_go(ta);
        destroy_go(tb);
        destroy_go(ea);
        destroy_go(eb);
    }

    // 1f. With no managed runtime loaded (il2cpp_runtime_invoke == nullptr) and no custom sink, last_events() is intact.
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};
        auto saved_invoke = il2cpp::il2cpp_runtime_invoke;
        il2cpp::il2cpp_runtime_invoke = nullptr;

        GameObject* a = make_go("nomgd_a", {0, 0, 0});
        add_box(a, {2, 2}, true);
        GameObject* b = make_go("nomgd_b", {0, 0, 0});
        add_box(b, {1, 1}, false);
        add_body(b, 1);

        fixed_update(0.02f);
        expect(last_events().size() == 1 && last_events()[0].kind == EventKind::TriggerEnter,
               "no managed runtime loaded: TriggerEnter preserved in last_events()");
        fixed_update(0.02f);
        expect(last_events().size() == 1 && last_events()[0].kind == EventKind::TriggerStay,
               "no managed runtime loaded: TriggerStay preserved in last_events()");

        il2cpp::il2cpp_runtime_invoke = saved_invoke;
        destroy_go(a);
        destroy_go(b);
    }
}

// ============================================================================================================
// Test 2: send_physics_message fast path + Physics2D.reuseCollisionCallbacks on/off & reentrancy
// ============================================================================================================
void test_send_physics_message_and_reuse_callbacks() {
    // 2a. Order (>16 listeners to exercise stack+overflow), disabled MonoBehaviour delivery, !did_awake skip,
    //     parameterless vs 1-arg, IEnumerator coroutine start, mid-dispatch DestroyImmediate & SetActive(false).
    {
        static std::vector<int> order;
        static std::unordered_map<void*, int> tag_of;
        static int paramless_calls = 0;
        static int one_arg_nonnull = 0;
        static FakeEnumerator* last_enum = nullptr;
        static MonoBehaviour* destroy_target = nullptr;
        static GameObject* deactivate_target = nullptr;

        static FakeClass cls_ordered;
        register_class(cls_ordered, "Game", "OrderedListener", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
        add_method(cls_ordered, "OnTriggerEnter2D", {&g_type_collider2d}, nullptr,
                   [](void* self, void** args) -> Il2CppObject* {
                       int t = tag_of[self];
                       order.push_back(t);
                       if (args && args[0]) one_arg_nonnull++;
                       if (t == 1 && destroy_target) {
                           player::destroy_immediate(destroy_target);
                           destroy_target = nullptr;
                       }
                       if (t == 2 && deactivate_target) {
                           player::set_active(deactivate_target, false);
                           deactivate_target = nullptr;
                       }
                       return nullptr;
                   });

        static FakeClass cls_paramless;
        register_class(cls_paramless, "Game", "ParamlessListener", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
        add_method(cls_paramless, "OnTriggerEnter2D", {}, nullptr, [](void*, void** args) -> Il2CppObject* {
            paramless_calls++;
            if (!args) order.push_back(100);
            return nullptr;
        });

        static FakeClass cls_coro;
        register_class(cls_coro, "Game", "CoroListener", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
        add_method(cls_coro, "OnTriggerEnter2D", {&g_type_collider2d}, &g_type_ienumerator,
                   [](void*, void**) -> Il2CppObject* {
                       order.push_back(200);
                       Il2CppObject* e = alloc_managed(&g_fake_enum_cls, sizeof(FakeEnumerator));
                       last_enum = reinterpret_cast<FakeEnumerator*>(e);
                       return e;
                   });

        GameObject* go = make_go("multi", {0, 0, 0});
        order.clear();
        tag_of.clear();
        paramless_calls = 0;
        one_arg_nonnull = 0;
        last_enum = nullptr;

        // Add 20 listeners (exceeds kStackCap=16):
        // - index 0: enabled=false (MUST still fire!)
        // - index 1: destroys index 3 mid-dispatch
        // - index 2: calls SetActive(false) on go mid-dispatch (subsequent scripts MUST still fire!)
        // - index 3: destroyed by index 1 (MUST be skipped!)
        // - index 4: did_awake=false (MUST be skipped!)
        // - indices 5..18: normal listeners
        // - index 19: parameterless overload
        // - index 20: IEnumerator coroutine overload (on an active second GameObject so start_coroutine runs)
        std::vector<MonoBehaviour*> mbs;
        for (int i = 0; i < 19; i++) {
            const bool awake = (i != 4);
            const bool en = (i != 0);
            MonoBehaviour* mb = add_script(go, &cls_ordered, awake, en);
            tag_of[managed::bound_wrapper(mb)] = i;
            mbs.push_back(mb);
        }
        add_script(go, &cls_paramless, true, true);
        destroy_target = mbs[3];
        deactivate_target = go;

        Il2CppObject* fake_arg = alloc_managed(&g_ue_collider2d, 48);
        player::send_physics_message(go, player::Physics2DMessage::TriggerEnter2D, fake_arg);

        std::vector<int> expected;
        for (int i = 0; i < 19; i++)
            if (i != 3 && i != 4) expected.push_back(i);
        expected.push_back(100);
        expect(order == expected,
               "send_physics_message: >16 overflow order, disabled MB delivery, !did_awake skip, mid-dispatch DestroyImmediate & SetActive(false)");
        expect(paramless_calls == 1 && one_arg_nonnull == 17,
               "send_physics_message: 1-arg receives arg and parameterless overload receives no args");

        // Test IEnumerator coroutine return on an active GameObject.
        GameObject* cgo = make_go("coro_go", {0, 0, 0});
        MonoBehaviour* cmb = add_script(cgo, &cls_coro, true, true);
        order.clear();
        player::send_physics_message(cgo, "OnTriggerEnter2D", fake_arg);
        expect(order.size() == 1 && order[0] == 200 && last_enum != nullptr && last_enum->move_next_calls == 1 &&
                   cmb->has_coroutines,
               "send_physics_message: IEnumerator callback starts coroutine immediately");

        destroy_go(go);
        destroy_go(cgo);
    }

    // 2b. Physics2D.reuseCollisionCallbacks = true vs false, plus re-entrant CollisionExit isolation.
    {
        struct Snapshot {
            void* collision_ptr = nullptr;
            void* contacts_ptr = nullptr;
            int32_t collider_id = 0;
            int32_t other_collider_id = 0;
            int32_t contact_count = 0;
            Vector2 first_point{0, 0};
        };
        static std::vector<Snapshot> snaps;
        static std::vector<FakeCollision2D*> held_ptrs;
        static GameObject* reentrant_exit_go = nullptr;
        static Snapshot outer_before, outer_after;
        static void* inner_ptr = nullptr;

        static FakeClass cls_coll_rec;
        register_class(cls_coll_rec, "Game", "CollRecorder", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
        add_method(cls_coll_rec, "OnCollisionEnter2D", {&g_type_collision2d}, nullptr,
                   [](void*, void** args) -> Il2CppObject* {
                       auto* c = reinterpret_cast<FakeCollision2D*>(args[0]);
                       Snapshot s;
                       s.collision_ptr = c;
                       s.contacts_ptr = c->m_ReusedContacts;
                       s.collider_id = c->m_Collider;
                       s.other_collider_id = c->m_OtherCollider;
                       s.contact_count = c->m_ContactCount;
                       if (c->m_ReusedContacts && c->m_ContactCount > 0) {
                           auto* cp = static_cast<FakeContactPoint2D*>(managed::array_data(c->m_ReusedContacts));
                           s.first_point = cp[0].m_Point;
                       }
                       snaps.push_back(s);
                       held_ptrs.push_back(c);
                       return nullptr;
                   });
        add_method(cls_coll_rec, "OnCollisionExit2D", {&g_type_collision2d}, nullptr,
                   [](void*, void** args) -> Il2CppObject* {
                       auto* c = reinterpret_cast<FakeCollision2D*>(args[0]);
                       if (reentrant_exit_go) {
                           outer_before.collision_ptr = c;
                           outer_before.collider_id = c->m_Collider;
                           outer_before.other_collider_id = c->m_OtherCollider;
                           GameObject* target = reentrant_exit_go;
                           reentrant_exit_go = nullptr;
                           // Triggers a nested colliders_leaving -> send_event(CollisionExit) while outer callback is live!
                           player::set_active(target, false);
                           outer_after.collision_ptr = c;
                           outer_after.collider_id = c->m_Collider;
                           outer_after.other_collider_id = c->m_OtherCollider;
                       } else {
                           inner_ptr = c;
                       }
                       return nullptr;
                   });

        // Case 1: reuseCollisionCallbacks == true (default).
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};
        settings().reuse_collision_callbacks = true;
        snaps.clear();
        held_ptrs.clear();

        GameObject* a1 = make_go("r_a1", {0, 0, 0});
        Collider2D* ca1 = add_box(a1, {2, 2}, false);
        GameObject* b1 = make_go("r_b1", {0.5f, 0, 0});
        Collider2D* cb1 = add_box(b1, {1, 1}, false);
        add_body(b1, 0);
        add_script(b1, &cls_coll_rec);

        GameObject* a2 = make_go("r_a2", {20, 0, 0});
        Collider2D* ca2 = add_box(a2, {2, 2}, false);
        GameObject* b2 = make_go("r_b2", {20.5f, 0, 0});
        Collider2D* cb2 = add_box(b2, {1, 1}, false);
        add_body(b2, 0);
        add_script(b2, &cls_coll_rec);

        fixed_update(0.02f);
        expect(snaps.size() == 2, "reuse=true: both collisions delivered");
        expect(snaps[0].collision_ptr != nullptr && snaps[0].collision_ptr == snaps[1].collision_ptr,
               "reuse=true: consecutive collisions reuse the same Collision2D instance");
        expect(snaps[0].contacts_ptr != nullptr && snaps[0].contacts_ptr == snaps[1].contacts_ptr,
               "reuse=true: consecutive collisions reuse the same ContactPoint2D[] array");
        const bool pair_match =
            ((snaps[0].collider_id == ca1->instance_id && snaps[0].other_collider_id == cb1->instance_id &&
              snaps[1].collider_id == ca2->instance_id && snaps[1].other_collider_id == cb2->instance_id) ||
             (snaps[0].collider_id == ca2->instance_id && snaps[0].other_collider_id == cb2->instance_id &&
              snaps[1].collider_id == ca1->instance_id && snaps[1].other_collider_id == cb1->instance_id)) &&
            snaps[0].contact_count > 0 && snaps[1].contact_count > 0;
        expect(pair_match, "reuse=true: each callback sees its own accurate collider ids and contact count");

        // Nested re-entrant CollisionExit via SetActive(false) outside dispatch must use a separate slot!
        outer_before = {};
        outer_after = {};
        inner_ptr = nullptr;
        reentrant_exit_go = b2;
        player::set_active(b1, false);
        expect(inner_ptr != nullptr && inner_ptr != outer_before.collision_ptr,
               "reuse=true reentrancy: nested CollisionExit uses a distinct pooled slot");
        expect(outer_before.collider_id == outer_after.collider_id &&
                   outer_before.other_collider_id == outer_after.other_collider_id,
               "reuse=true reentrancy: outer callback's live Collision2D is never clobbered by nested exit");

        destroy_go(a1);
        destroy_go(b1);
        destroy_go(a2);
        destroy_go(b2);

        // Case 2: reuseCollisionCallbacks == false.
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};
        settings().reuse_collision_callbacks = false;
        snaps.clear();
        held_ptrs.clear();

        GameObject* na1 = make_go("nr_a1", {0, 0, 0});
        Collider2D* nca1 = add_box(na1, {2, 2}, false);
        GameObject* nb1 = make_go("nr_b1", {0.5f, 0, 0});
        Collider2D* ncb1 = add_box(nb1, {1, 1}, false);
        add_body(nb1, 0);
        add_script(nb1, &cls_coll_rec);

        GameObject* na2 = make_go("nr_a2", {20, 0, 0});
        Collider2D* nca2 = add_box(na2, {2, 2}, false);
        GameObject* nb2 = make_go("nr_b2", {20.5f, 0, 0});
        Collider2D* ncb2 = add_box(nb2, {1, 1}, false);
        add_body(nb2, 0);
        add_script(nb2, &cls_coll_rec);

        fixed_update(0.02f);
        expect(snaps.size() == 2 && held_ptrs.size() == 2, "reuse=false: both collisions delivered");
        expect(held_ptrs[0] != held_ptrs[1] && snaps[0].contacts_ptr != snaps[1].contacts_ptr,
               "reuse=false: distinct Collision2D and ContactPoint2D[] allocated for every collision");
        const bool nr_pair_match =
            ((held_ptrs[0]->m_Collider == nca1->instance_id && held_ptrs[0]->m_OtherCollider == ncb1->instance_id &&
              held_ptrs[1]->m_Collider == nca2->instance_id && held_ptrs[1]->m_OtherCollider == ncb2->instance_id) ||
             (held_ptrs[0]->m_Collider == nca2->instance_id && held_ptrs[0]->m_OtherCollider == ncb2->instance_id &&
              held_ptrs[1]->m_Collider == nca1->instance_id && held_ptrs[1]->m_OtherCollider == ncb1->instance_id)) &&
            held_ptrs[0]->m_Collider == snaps[0].collider_id &&
            held_ptrs[0]->m_OtherCollider == snaps[0].other_collider_id &&
            held_ptrs[1]->m_Collider == snaps[1].collider_id &&
            held_ptrs[1]->m_OtherCollider == snaps[1].other_collider_id;
        expect(nr_pair_match, "reuse=false: first delivered Collision2D is never mutated by later collisions");

        destroy_go(na1);
        destroy_go(nb1);
        destroy_go(na2);
        destroy_go(nb2);
    }
}

// ============================================================================================================
// Test 3: Single-walk BVH & zero-alloc LinecastAll/LinecastArray/RaycastAll/Overlap* parity & >32 overflow
// ============================================================================================================
struct ManagedRaycastHit2D {
    Vector2 centroid, point, normal;
    float distance, fraction;
    int32_t collider;
};
static_assert(sizeof(ManagedRaycastHit2D) == 36, "RaycastHit2D layout");

bool hits_bit_equal(const Hit& a, const Hit& b) {
    return a.collider == b.collider &&
           std::memcmp(&a.centroid, &b.centroid, sizeof(Vector2)) == 0 &&
           std::memcmp(&a.point, &b.point, sizeof(Vector2)) == 0 &&
           std::memcmp(&a.normal, &b.normal, sizeof(Vector2)) == 0 &&
           std::memcmp(&a.distance, &b.distance, sizeof(float)) == 0 &&
           std::memcmp(&a.fraction, &b.fraction, sizeof(float)) == 0;
}

void test_single_walk_and_zero_alloc_queries() {
    reset_for_test();
    settings().gravity = {0, 0};

    std::vector<GameObject*> gos;
    std::vector<Collider2D*> cols;

    // 2 overlapping colliders covering the ray origin (0, 0) to test start-in + instance_id tie breaking!
    for (int i = 0; i < 2; i++) {
        GameObject* go = make_go("start_box", {0.0f, 0.0f, float(i) * 2.0f}, i % 2);
        cols.push_back(add_box(go, {2.0f, 2.0f}, i == 1));  // one solid (layer 0), one trigger (layer 1)
        gos.push_back(go);
    }

    // 46 more colliders along x = 2..47 (total 48 hits -> exercises >32 SmallBuf overflow!).
    // Mix boxes, circles, triggers, layers 0..3, and varied Z depths.
    for (int i = 0; i < 46; i++) {
        const float x = 2.0f + float(i);
        const float z = float(((i * 17) % 41) - 20);  // scrambled Z in [-20, 20]
        const int32_t layer = i % 4;
        const bool is_trig = (i % 5) == 0;
        GameObject* go = make_go("row", {x, 0.0f, z}, layer);
        Collider2D* c = (i % 2 == 0) ? add_box(go, {0.6f, 2.0f}, is_trig) : add_circle(go, 0.35f, is_trig);
        cols.push_back(c);
        gos.push_back(go);
    }

    // Also add 44 colliders all stacked at (100, 0) with scrambled Z depths for Overlap* >32 overflow tests.
    std::vector<Collider2D*> stacked;
    for (int i = 0; i < 44; i++) {
        const float z = float(((i * 13) % 37) - 18);
        GameObject* go = make_go("stack", {100.0f, 0.0f, z}, i % 3);
        Collider2D* c = (i % 2 == 0) ? add_box(go, {2.0f, 2.0f}, (i % 4) == 0) : add_circle(go, 1.0f, (i % 4) == 0);
        stacked.push_back(c);
        gos.push_back(go);
    }

    prepare_query();

    // 3a. Raycast / Linecast >32 hits with queriesStartInColliders = true vs false.
    {
        settings().queries_start_in_colliders = true;
        ContactFilter f;
        f.use_triggers = true;

        std::vector<Hit> ray_vec = raycast({0, 0}, {1, 0}, 50.0f, f);
        SmallBuf<Hit, 32> ray_buf;
        raycast({0, 0}, {1, 0}, 50.0f, f, ray_buf);
        SmallBuf<Hit, 32> line_buf;
        linecast({0, 0}, {50, 0}, f, line_buf);

        expect(ray_vec.size() == 48, "raycast finds all 48 colliders (2 start-in + 46 along ray, >32 overflow)");
        bool all_match = ray_vec.size() == ray_buf.size() && ray_vec.size() == line_buf.size();
        for (size_t i = 0; all_match && i < ray_vec.size(); i++) {
            if (!hits_bit_equal(ray_vec[i], ray_buf[i]) || !hits_bit_equal(ray_vec[i], line_buf[i])) all_match = false;
        }
        expect(all_match, "SmallBuf raycast & linecast are bit-exact with std::vector raycast across 48 hits");
        expect(ray_vec[0].fraction == 0.0f && ray_vec[1].fraction == 0.0f &&
                   ray_vec[0].collider->game_object->transform()->position().z <
                       ray_vec[1].collider->game_object->transform()->position().z,
               "start-in hits have fraction 0 and tie-break by ascending Transform.z");

        // Verify strict (fraction, Transform.z, instance_id) ordering across all 48 hits (matches Unity).
        bool sorted = true;
        for (size_t i = 1; i < ray_vec.size(); i++) {
            const float prev_f = ray_vec[i - 1].fraction, cur_f = ray_vec[i].fraction;
            const float prev_z = ray_vec[i - 1].collider->game_object->transform()->position().z;
            const float cur_z = ray_vec[i].collider->game_object->transform()->position().z;
            if (cur_f < prev_f ||
                (cur_f == prev_f &&
                 (cur_z < prev_z ||
                  (cur_z == prev_z && ray_vec[i].collider->instance_id <= ray_vec[i - 1].collider->instance_id))))
                sorted = false;
        }
        expect(sorted, "all 48 multi-hits are strictly sorted by (fraction, Transform.z, instance_id)");

        // Single-hit raycast_first & linecast_first match ray_vec[0] bit-for-bit!
        Hit rf{}, lf{};
        expect(raycast_first({0, 0}, {1, 0}, 50.0f, f, rf) && hits_bit_equal(rf, ray_vec[0]),
               "raycast_first matches raycast[0] bit-for-bit (including start-in tie break)");
        expect(linecast_first({0, 0}, {50, 0}, f, lf) && hits_bit_equal(lf, ray_vec[0]),
               "linecast_first matches linecast[0] bit-for-bit (including start-in tie break)");

        // Test queriesStartInColliders = false: the 2 start-in boxes are excluded, leaving 46 hits.
        settings().queries_start_in_colliders = false;
        std::vector<Hit> no_start = raycast({0, 0}, {1, 0}, 50.0f, f);
        SmallBuf<Hit, 32> no_start_line;
        linecast({0, 0}, {50, 0}, f, no_start_line);
        expect(no_start.size() == 46 && no_start_line.size() == 46,
               "queriesStartInColliders=false excludes the 2 origin colliders (46 hits)");
        Hit rf2{}, lf2{};
        expect(raycast_first({0, 0}, {1, 0}, 50.0f, f, rf2) && hits_bit_equal(rf2, no_start[0]),
               "raycast_first with queriesStartInColliders=false matches nearest non-origin hit");
        expect(linecast_first({0, 0}, {50, 0}, f, lf2) && hits_bit_equal(lf2, no_start[0]),
               "linecast_first with queriesStartInColliders=false matches nearest non-origin hit");

        // Zero-distance raycast with queriesStartInColliders=true vs false, and zero-length linecast.
        settings().queries_start_in_colliders = true;
        SmallBuf<Hit, 32> z_ray;
        raycast({0, 0}, {1, 0}, 0.0f, f, z_ray);
        expect(z_ray.size() == 2, "zero-distance raycast returns the 2 start-in hits when queriesStartInColliders=true");
        Hit z_first{};
        expect(raycast_first({0, 0}, {1, 0}, 0.0f, f, z_first) && hits_bit_equal(z_first, z_ray[0]),
               "zero-distance raycast_first matches z_ray[0]");
        SmallBuf<Hit, 32> z_line;
        linecast({0, 0}, {0, 0}, f, z_line);
        expect(z_line.size() == 2 && linecast_first({0, 0}, {0, 0}, f, z_first) && hits_bit_equal(z_first, z_line[0]),
               "zero-length linecast(p, p) returns start-in hits when queriesStartInColliders=true (matches Unity)");
        settings().queries_start_in_colliders = false;
        linecast({0, 0}, {0, 0}, f, z_line);
        expect(z_line.empty() && !linecast_first({0, 0}, {0, 0}, f, z_first),
               "zero-length linecast(p, p) returns 0 hits when queriesStartInColliders=false");
        settings().queries_start_in_colliders = true;
    }

    // 3b. Layer mask pruning, trigger filtering, and depth filtering (inside & outside).
    {
        settings().queries_start_in_colliders = true;
        ContactFilter f;
        f.use_triggers = false;
        f.use_layer_mask = true;
        f.layer_mask = (1 << 0) | (1 << 2);  // even layers only
        f.use_depth = true;
        f.min_depth = -5.0f;
        f.max_depth = 5.0f;

        SmallBuf<Hit, 32> filtered;
        linecast({0, 0}, {50, 0}, f, filtered);
        bool ok = !filtered.empty();
        for (const Hit& h : filtered) {
            const int32_t lyr = h.collider->game_object->layer;
            const float z = h.collider->game_object->transform()->position().z;
            if (h.collider->is_trigger || (lyr != 0 && lyr != 2) || z < -5.0f || z > 5.0f) ok = false;
        }
        expect(ok, "filtered linecast honors use_triggers=false, layer mask pruning, and minDepth/maxDepth");

        Hit first_f{};
        expect(linecast_first({0, 0}, {50, 0}, f, first_f) && hits_bit_equal(first_f, filtered[0]),
               "filtered linecast_first matches filtered linecast[0]");
    }

    // 3c. Icall-level LinecastArray (length==1 fast path, partial length==10, overflow length==64) & LinecastAll!
    {
        settings().queries_start_in_colliders = true;
        auto linecast_array_icall = reinterpret_cast<int32_t (*)(int32_t*, Vector2*, Vector2*, ContactFilter*,
                                                                 managed::ManagedSpanWrapper*)>(
            icalls::registered_for_test(
                "UnityEngine.PhysicsScene2D::LinecastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)"));
        auto raycast_array_icall = reinterpret_cast<int32_t (*)(int32_t*, Vector2*, Vector2*, float, ContactFilter*,
                                                                managed::ManagedSpanWrapper*)>(
            icalls::registered_for_test(
                "UnityEngine.PhysicsScene2D::RaycastArray_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,System.Single,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.ManagedSpanWrapper&)"));
        auto linecast_all_icall = reinterpret_cast<void (*)(int32_t*, Vector2*, Vector2*, ContactFilter*,
                                                            managed::BlittableArrayWrapper*)>(
            icalls::registered_for_test(
                "UnityEngine.Physics2D::LinecastAll_Internal_Injected(UnityEngine.PhysicsScene2D&,UnityEngine.Vector2&,UnityEngine.Vector2&,UnityEngine.ContactFilter2D&,UnityEngine.Bindings.BlittableArrayWrapper&)"));

        expect(linecast_array_icall && raycast_array_icall && linecast_all_icall,
               "LinecastArray, RaycastArray, and LinecastAll icalls are registered");

        int32_t scene = 0;
        Vector2 a{0, 0}, b{50, 0}, dir{1, 0};
        ContactFilter f;
        f.use_triggers = true;

        // length == 1 fast path
        ManagedRaycastHit2D one_buf[1] = {};
        managed::ManagedSpanWrapper one_span{one_buf, 1};
        const int32_t n1 = linecast_array_icall(&scene, &a, &b, &f, &one_span);

        // overflow length == 64 (receives all 48 hits)
        ManagedRaycastHit2D big_buf[64] = {};
        managed::ManagedSpanWrapper big_span{big_buf, 64};
        const int32_t n64 = linecast_array_icall(&scene, &a, &b, &f, &big_span);

        // RaycastArray length == 1 and length == 64
        ManagedRaycastHit2D r1_buf[1] = {};
        managed::ManagedSpanWrapper r1_span{r1_buf, 1};
        const int32_t rn1 = raycast_array_icall(&scene, &a, &dir, 50.0f, &f, &r1_span);

        ManagedRaycastHit2D r64_buf[64] = {};
        managed::ManagedSpanWrapper r64_span{r64_buf, 64};
        const int32_t rn64 = raycast_array_icall(&scene, &a, &dir, 50.0f, &f, &r64_span);

        expect(n1 == 1 && rn1 == 1 && n64 == 48 && rn64 == 48,
               "LinecastArray & RaycastArray icalls return 1 for len=1 and 48 for len=64");
        expect(std::memcmp(&one_buf[0], &big_buf[0], sizeof(ManagedRaycastHit2D)) == 0 &&
                   std::memcmp(&r1_buf[0], &r64_buf[0], sizeof(ManagedRaycastHit2D)) == 0 &&
                   std::memcmp(big_buf, r64_buf, 48 * sizeof(ManagedRaycastHit2D)) == 0,
               "LinecastArray(len=1), LinecastArray(len=64), RaycastArray(len=1), RaycastArray(len=64) match bit-for-bit");

        // LinecastAll BlittableArrayWrapper
        managed::BlittableArrayWrapper all_ret{};
        linecast_all_icall(&scene, &a, &b, &f, &all_ret);
        expect(all_ret.size == 48 && all_ret.data != nullptr &&
                   all_ret.update_flags == bindings::BlittableUpdateFlags::kDataIsNativeOwnedMemory,
               "LinecastAll returns NativeOwnedMemory with all 48 hits");
        if (all_ret.data && all_ret.size == 48) {
            auto* owned = reinterpret_cast<bindings::NativeOwnedMemory*>(all_ret.data);
            expect(std::memcmp(owned->data, big_buf, 48 * sizeof(ManagedRaycastHit2D)) == 0,
                   "LinecastAll payload matches LinecastArray bit-for-bit");
            managed::bindings_free(all_ret.data);
        }
    }

    // 3d. OverlapPoint, OverlapCircle, OverlapBox, OverlapCapsule (>32 overflow + Z-order + *_first parity).
    {
        ContactFilter f;
        f.use_triggers = true;

        SmallBuf<Collider2D*, 32> pt_buf, cir_buf, box_buf, cap_buf;
        overlap_point({100, 0}, f, pt_buf);
        overlap_shape(0, {100, 0}, {0.5f, 0.5f}, 0, 0, f, cir_buf);
        overlap_shape(1, {100, 0}, {0.5f, 0.5f}, 0, 0, f, box_buf);
        overlap_shape(2, {100, 0}, {0.5f, 1.0f}, 0, 0, f, cap_buf);

        expect(pt_buf.size() == 44 && cir_buf.size() == 44 && box_buf.size() == 44 && cap_buf.size() == 44,
               "OverlapPoint/Circle/Box/Capsule all return 44 stacked colliders (>32 SmallBuf overflow)");

        // Verify strict ascending (z, instance_id) order.
        bool z_sorted = true;
        for (size_t i = 1; i < pt_buf.size(); i++) {
            const float z0 = pt_buf[i - 1]->game_object->transform()->position().z;
            const float z1 = pt_buf[i]->game_object->transform()->position().z;
            if (z1 < z0 || (z1 == z0 && pt_buf[i]->instance_id <= pt_buf[i - 1]->instance_id)) z_sorted = false;
        }
        expect(z_sorted, "Overlap results are strictly sorted by (Transform.z, instance_id) across 44 colliders");

        expect(overlap_point_first({100, 0}, f) == pt_buf[0],
               "overlap_point_first matches overlap_point[0]");
        expect(overlap_shape_first(0, {100, 0}, {0.5f, 0.5f}, 0, 0, f) == cir_buf[0],
               "overlap_shape_first(circle) matches overlap_shape[0]");
        expect(overlap_shape_first(1, {100, 0}, {0.5f, 0.5f}, 0, 0, f) == box_buf[0],
               "overlap_shape_first(box) matches overlap_shape[0]");
        expect(overlap_shape_first(2, {100, 0}, {0.5f, 1.0f}, 0, 0, f) == cap_buf[0],
               "overlap_shape_first(capsule) matches overlap_shape[0]");

        // Filtered overlap (layer 1, non-trigger, depth >= 0).
        ContactFilter ff;
        ff.use_triggers = false;
        ff.use_layer_mask = true;
        ff.layer_mask = (1 << 1);
        ff.use_depth = true;
        ff.min_depth = 0.0f;
        ff.max_depth = 100.0f;
        SmallBuf<Collider2D*, 32> filt_buf;
        overlap_shape(1, {100, 0}, {0.5f, 0.5f}, 0, 0, ff, filt_buf);
        expect(!filt_buf.empty() && overlap_shape_first(1, {100, 0}, {0.5f, 0.5f}, 0, 0, ff) == filt_buf[0],
               "filtered overlap_shape_first matches filtered overlap_shape[0]");
    }

    for (GameObject* go : gos) destroy_go(go);
}

void test_review_regressions() {
    // R1: Reused Collision2D clears m_LegacyContacts on every reuse.
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};
        settings().reuse_collision_callbacks = true;

        static int calls = 0;
        static FakeCollision2D* first_ptr = nullptr;
        static bool second_legacy_cleared = false;
        static bool second_same_obj = false;
        static Il2CppArray* dummy_legacy =
            il2cpp::il2cpp_array_new(as_il2cpp(&g_ue_contact_point2d), 1);
        calls = 0;
        first_ptr = nullptr;
        second_legacy_cleared = false;
        second_same_obj = false;

        static FakeClass cls_legacy;
        if (cls_legacy.methods.empty()) {
            register_class(cls_legacy, "Game", "LegacyContactScript", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_legacy, "OnCollisionEnter2D", {&g_type_collision2d}, nullptr,
                       [](void*, void** args) -> Il2CppObject* {
                           auto* c = reinterpret_cast<FakeCollision2D*>(args[0]);
                           calls++;
                           if (calls == 1) {
                               first_ptr = c;
                               // Simulate Unity's Collision2D.contacts lazily caching m_LegacyContacts.
                               c->m_LegacyContacts = dummy_legacy;
                           } else if (calls == 2) {
                               second_same_obj = (c == first_ptr);
                               second_legacy_cleared = (c->m_LegacyContacts == nullptr);
                           }
                           return nullptr;
                       });
        }

        GameObject* a1 = make_go("leg_a1", {0, 0, 0});
        add_box(a1, {2, 2}, false);
        add_script(a1, &cls_legacy);
        GameObject* b1 = make_go("leg_b1", {0, 0, 0});
        add_box(b1, {1, 1}, false);
        add_body(b1, 0)->sleep_mode = 0;

        GameObject* a2 = make_go("leg_a2", {10, 0, 0});
        add_box(a2, {2, 2}, false);
        add_script(a2, &cls_legacy);
        GameObject* b2 = make_go("leg_b2", {10, 0, 0});
        add_box(b2, {1, 1}, false);
        add_body(b2, 0)->sleep_mode = 0;

        fixed_update(0.02f);
        expect(calls == 2 && second_same_obj && second_legacy_cleared,
               "reused Collision2D clears m_LegacyContacts on subsequent callbacks");

        destroy_go(a1);
        destroy_go(b1);
        destroy_go(a2);
        destroy_go(b2);
    }

    // R2: Deferred Exits flush BEFORE evaluating skipped Stay listeners (both installing a Stay listener and
    //     disabling a continuing pair).
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};

        static std::function<void()> on_enter_fn;
        static std::function<void()> on_exit_fn;
        static int exit_hits = 0;
        static int stay_hits = 0;
        static int stay_disabled_hits = 0;
        exit_hits = 0;
        stay_hits = 0;
        stay_disabled_hits = 0;

        static FakeClass cls_en, cls_ex, cls_st, cls_st_dis;
        if (cls_en.methods.empty()) {
            register_class(cls_en, "Game", "R2Enter", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_en, "OnTriggerEnter2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                if (on_enter_fn) on_enter_fn();
                return nullptr;
            });
            register_class(cls_ex, "Game", "R2Exit", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_ex, "OnTriggerExit2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                exit_hits++;
                if (on_exit_fn) on_exit_fn();
                return nullptr;
            });
            register_class(cls_st, "Game", "R2Stay", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_st, "OnTriggerStay2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                stay_hits++;
                return nullptr;
            });
            register_class(cls_st_dis, "Game", "R2StayDis", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_st_dis, "OnTriggerStay2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                stay_disabled_hits++;
                return nullptr;
            });
        }

        // Two continuing trigger pairs with no Stay listeners initially.
        GameObject* cont_a = make_go("r2_ca", {0, 0, 0});
        add_box(cont_a, {2, 2}, true);
        GameObject* cont_b = make_go("r2_cb", {0, 0, 0});
        add_box(cont_b, {1, 1}, false);
        add_body(cont_b, 1);

        GameObject* kill_a = make_go("r2_ka", {10, 0, 0});
        add_box(kill_a, {2, 2}, true);
        GameObject* kill_b = make_go("r2_kb", {10, 0, 0});
        add_box(kill_b, {1, 1}, false);
        add_body(kill_b, 1);

        fixed_update(0.02f);  // establish continuing pairs

        // New trigger pair whose Enter disables its own collider, queuing a deferred Exit that installs R2Stay on
        // cont_a and installs R2StayDis + disables kill_a.
        GameObject* trig_a = make_go("r2_ta", {20, 0, 0});
        add_box(trig_a, {2, 2}, true);
        add_script(trig_a, &cls_en);
        add_script(trig_a, &cls_ex);
        GameObject* trig_b = make_go("r2_tb", {20, 0, 0});
        add_box(trig_b, {1, 1}, false);
        add_body(trig_b, 1);

        on_enter_fn = [&]() {
            player::set_active(trig_b, false);  // queues deferred TriggerExit delivered to trig_a
        };
        on_exit_fn = [&]() {
            add_script(cont_a, &cls_st);
            add_script(kill_a, &cls_st_dis);
            player::set_active(kill_b, false);
        };

        fixed_update(0.02f);
        on_enter_fn = nullptr;
        on_exit_fn = nullptr;

        expect(exit_hits == 1 && stay_hits == 1 && stay_disabled_hits == 0,
               "deferred Exit installs Stay listener on continuing pair and suppresses disabled pair before Stay delivery");

        destroy_go(cont_a);
        destroy_go(cont_b);
        destroy_go(kill_a);
        destroy_go(kill_b);
        destroy_go(trig_a);
        destroy_go(trig_b);
    }

    // R3: Reconstructed CollisionStay preserves step-end pre-callback contact snapshot even if an earlier callback
    //     moves the continuing Rigidbody2D before adding OnCollisionStay2D.
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};

        static float observed_pt_x = -999.0f;
        static int observed_contacts = 0;
        static std::function<void()> on_r3_enter;
        observed_pt_x = -999.0f;
        observed_contacts = 0;

        static FakeClass cls_r3_en, cls_r3_st;
        if (cls_r3_en.methods.empty()) {
            register_class(cls_r3_en, "Game", "R3Enter", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r3_en, "OnTriggerEnter2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                if (on_r3_enter) on_r3_enter();
                return nullptr;
            });
            register_class(cls_r3_st, "Game", "R3CollStay", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r3_st, "OnCollisionStay2D", {&g_type_collision2d}, nullptr,
                       [](void*, void** args) -> Il2CppObject* {
                           auto* c = reinterpret_cast<FakeCollision2D*>(args[0]);
                           observed_contacts = c->m_ContactCount;
                           if (c->m_ReusedContacts && c->m_ContactCount > 0) {
                               auto* cps = reinterpret_cast<FakeContactPoint2D*>(
                                   reinterpret_cast<uint8_t*>(c->m_ReusedContacts) + sizeof(FakeArrayHeader));
                               observed_pt_x = cps[0].m_Point.x;
                           }
                           return nullptr;
                       });
        }

        GameObject* floor_go = make_go("r3_floor", {0, 0, 0});
        add_box(floor_go, {2, 2}, false);
        GameObject* body_go = make_go("r3_body", {0, 1.4f, 0});
        add_box(body_go, {1, 1}, false);
        Rigidbody2D* rb = add_body(body_go, 0);
        rb->sleep_mode = 0;

        fixed_update(0.02f);  // establish continuing collision near x = 0

        GameObject* tr_a = make_go("r3_ta", {20, 0, 0});
        add_box(tr_a, {2, 2}, true);
        add_script(tr_a, &cls_r3_en);
        GameObject* tr_b = make_go("r3_tb", {20, 0, 0});
        add_box(tr_b, {1, 1}, false);
        add_body(tr_b, 1);

        on_r3_enter = [&]() {
            set_body_position(rb, {50.0f, 1.4f});
            add_script(body_go, &cls_r3_st);
        };

        fixed_update(0.02f);
        on_r3_enter = nullptr;

        expect(observed_contacts > 0 && std::fabs(observed_pt_x) < 2.0f,
               "reconstructed CollisionStay preserves pre-callback contact point despite mid-dispatch body move");

        destroy_go(floor_go);
        destroy_go(body_go);
        destroy_go(tr_a);
        destroy_go(tr_b);
    }

    // R4: Deferred TriggerExit at TriggerEnter -> CollisionEnter boundary does NOT emit CollisionExit for an unseen
    //     CollisionEnter when it disables the upcoming CollisionEnter pair.
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};

        static std::function<void()> r4_trig_enter_fn;
        static std::function<void()> r4_trig_exit_fn;
        static int r4_trig_exits = 0;
        static int r4_coll_enters = 0;
        static int r4_coll_exits = 0;
        r4_trig_exits = 0;
        r4_coll_enters = 0;
        r4_coll_exits = 0;

        static FakeClass cls_r4_te, cls_r4_tx, cls_r4_ce, cls_r4_cx;
        if (cls_r4_te.methods.empty()) {
            register_class(cls_r4_te, "Game", "R4TrigEnter", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r4_te, "OnTriggerEnter2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                if (r4_trig_enter_fn) r4_trig_enter_fn();
                return nullptr;
            });
            register_class(cls_r4_tx, "Game", "R4TrigExit", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r4_tx, "OnTriggerExit2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                r4_trig_exits++;
                if (r4_trig_exit_fn) r4_trig_exit_fn();
                return nullptr;
            });
            register_class(cls_r4_ce, "Game", "R4CollEnter", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r4_ce, "OnCollisionEnter2D", {&g_type_collision2d}, nullptr,
                       [](void*, void**) -> Il2CppObject* {
                           r4_coll_enters++;
                           return nullptr;
                       });
            register_class(cls_r4_cx, "Game", "R4CollExit", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r4_cx, "OnCollisionExit2D", {&g_type_collision2d}, nullptr,
                       [](void*, void**) -> Il2CppObject* {
                           r4_coll_exits++;
                           return nullptr;
                       });
        }

        GameObject* ta = make_go("r4_ta", {0, 0, 0});
        add_box(ta, {2, 2}, true);
        add_script(ta, &cls_r4_te);
        add_script(ta, &cls_r4_tx);
        GameObject* tb = make_go("r4_tb", {0, 0, 0});
        add_box(tb, {1, 1}, false);
        add_body(tb, 1);

        GameObject* ca = make_go("r4_ca", {10, 0, 0});
        add_box(ca, {2, 2}, false);
        add_script(ca, &cls_r4_ce);
        add_script(ca, &cls_r4_cx);
        GameObject* cb = make_go("r4_cb", {10, 0, 0});
        add_box(cb, {1, 1}, false);
        add_body(cb, 0)->sleep_mode = 0;

        r4_trig_enter_fn = [&]() {
            player::set_active(tb, false);  // queues deferred TriggerExit delivered to ta
        };
        r4_trig_exit_fn = [&]() {
            player::set_active(cb, false);  // disables upcoming CollisionEnter pair before its Enter ran
        };

        fixed_update(0.02f);
        r4_trig_enter_fn = nullptr;
        r4_trig_exit_fn = nullptr;

        expect(r4_trig_exits == 1 && r4_coll_enters == 0 && r4_coll_exits == 0,
               "deferred TriggerExit disabling upcoming CollisionEnter emits neither CollisionEnter nor CollisionExit");

        destroy_go(ta);
        destroy_go(tb);
        destroy_go(ca);
        destroy_go(cb);
    }

    // R5: Single-walk raycast/linecast finds start-in circle resting on a stale fat-AABB boundary (float32 pruning).
    {
        reset_for_test();
        settings().queries_start_in_colliders = true;

        GameObject* go = make_go("r5_circle", {0.0f, 0.35f, 0.0f});
        Collider2D* cc = add_circle(go, 0.1f, false);
        Rigidbody2D* rb = add_body(go, 1);  // kinematic
        sync_transforms();

        // Move within the retained fat AABB (lower.y == 0.15f) so the shape touches y = 0.15f on the fat-AABB edge.
        set_body_position(rb, {0.0f, 0.25f});
        sync_transforms();

        ContactFilter f;
        f.use_triggers = true;
        SmallBuf<Hit, 32> r_all, l_all;
        raycast({0.0f, 0.15f}, {1.0f, 0.0f}, 5.0f, f, r_all);
        linecast({0.0f, 0.15f}, {5.0f, 0.15f}, f, l_all);
        Hit r_first{}, l_first{};
        const bool rf = raycast_first({0.0f, 0.15f}, {1.0f, 0.0f}, 5.0f, f, r_first);
        const bool lf = linecast_first({0.0f, 0.15f}, {5.0f, 0.15f}, f, l_first);

        expect(r_all.size() == 1 && r_all[0].collider == cc && r_all[0].distance == 0.0f &&
                   l_all.size() == 1 && l_all[0].collider == cc && l_all[0].distance == 0.0f &&
                   rf && r_first.collider == cc && r_first.distance == 0.0f &&
                   lf && l_first.collider == cc && l_first.distance == 0.0f,
               "single-walk raycast/linecast (all & first) finds start-in circle on fat-AABB boundary");

        destroy_go(go);
    }

    // R6: Skipped Stay delivery resolves listeners through the snapshotted body IDs even if an earlier callback
    //     adds a Stay listener to the original Rigidbody2D, reparents its child collider under another active
    //     Rigidbody2D, and calls SyncTransforms().
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};

        static std::function<void()> r6_enter_fn;
        static int r6_rb_stay_hits = 0;
        r6_rb_stay_hits = 0;

        static FakeClass cls_r6_en, cls_r6_st;
        if (cls_r6_en.methods.empty()) {
            register_class(cls_r6_en, "Game", "R6Enter", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r6_en, "OnTriggerEnter2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                if (r6_enter_fn) r6_enter_fn();
                return nullptr;
            });
            register_class(cls_r6_st, "Game", "R6RbStay", "Assembly-CSharp.dll", &g_ue_mono_behaviour);
            add_method(cls_r6_st, "OnTriggerStay2D", {&g_type_collider2d}, nullptr, [](void*, void**) -> Il2CppObject* {
                r6_rb_stay_hits++;
                return nullptr;
            });
        }

        GameObject* rb_orig = make_go("r6_rb_orig", {0, 0, 0});
        add_body(rb_orig, 1);  // kinematic
        GameObject* rb_other = make_go("r6_rb_other", {0, 0, 0});
        add_body(rb_other, 1);  // kinematic
        GameObject* child = make_go("r6_child", {0, 0, 0});
        child->transform()->set_parent(rb_orig->transform(), false);
        add_box(child, {1, 1}, false);
        GameObject* zone = make_go("r6_zone", {0, 0, 0});
        add_box(zone, {2, 2}, true);

        fixed_update(0.02f);  // establish continuing trigger pair with no Stay listener

        GameObject* tr_a = make_go("r6_ta", {20, 0, 0});
        add_box(tr_a, {2, 2}, true);
        add_script(tr_a, &cls_r6_en);
        GameObject* tr_b = make_go("r6_tb", {20, 0, 0});
        add_box(tr_b, {1, 1}, false);
        add_body(tr_b, 1);

        r6_enter_fn = [&]() {
            add_script(rb_orig, &cls_r6_st);
            child->transform()->set_parent(rb_other->transform(), false);
            sync_transforms();
        };

        fixed_update(0.02f);
        r6_enter_fn = nullptr;

        expect(r6_rb_stay_hits == 1,
               "skipped Stay still delivers to snapshotted Rigidbody2D after child collider is reparented mid-dispatch");

        destroy_go(child);
        destroy_go(rb_orig);
        destroy_go(rb_other);
        destroy_go(zone);
        destroy_go(tr_a);
        destroy_go(tr_b);
    }

    // R7: Rigidbody2D.AddTorque uses native radian/Newton-meter units (no erroneous * kDeg scaling).
    {
        reset_for_test();
        set_event_sink(nullptr);
        settings().gravity = {0, 0};

        auto add_torque_icall = reinterpret_cast<void (*)(intptr_t, float, int32_t)>(
            icalls::registered_for_test("UnityEngine.Rigidbody2D::AddTorque_Injected(System.IntPtr,System.Single,UnityEngine.ForceMode2D)"));
        expect(add_torque_icall != nullptr, "AddTorque_Injected icall is registered");

        GameObject* imp_go = make_go("torque_imp", {0, 0, 0});
        Rigidbody2D* imp_rb = add_body(imp_go, 0);
        imp_rb->angular_damping = 0.0f;
        imp_rb->inertia_override = 1.0f;
        body_changed(imp_rb);

        GameObject* frc_go = make_go("torque_frc", {5, 0, 0});
        Rigidbody2D* frc_rb = add_body(frc_go, 0);
        frc_rb->angular_damping = 0.0f;
        frc_rb->inertia_override = 1.0f;
        body_changed(frc_rb);

        fixed_update(0.02f);
        if (add_torque_icall) {
            add_torque_icall(reinterpret_cast<intptr_t>(imp_rb), 10.0f, 1);  // ForceMode2D.Impulse
            const float imp_imm = body_angular_velocity(imp_rb);
            add_torque_icall(reinterpret_cast<intptr_t>(frc_rb), 10.0f, 0);  // ForceMode2D.Force
            add_torque_icall(reinterpret_cast<intptr_t>(imp_rb), std::numeric_limits<float>::quiet_NaN(), 1);
            fixed_update(0.02f);
            const float imp_after = body_angular_velocity(imp_rb);
            const float frc_after = body_angular_velocity(frc_rb);
            // 10 rad/s = 572.9578 deg/s; 10 * 0.02 = 0.2 rad/s = 11.4592 deg/s (matches Unity 6000.3).
            expect(std::fabs(imp_imm - 572.9578f) < 0.01f && std::fabs(imp_after - 572.9578f) < 0.01f,
                   "AddTorque(Impulse) applies Newton-meter-seconds (10 -> 572.9578 deg/s) and ignores NaN");
            expect(std::fabs(frc_after - 11.4592f) < 0.01f,
                   "AddTorque(Force) applies Newton-meters (10 * 0.02 -> 11.4592 deg/s)");
        }
        destroy_go(frc_go);
        destroy_go(imp_go);
    }

    // R8: shares_transform_with_3d_rigidbody() compares collider generations individually (no XOR collision
    // when adding two BoxCollider2Ds and one CircleCollider2D from aligned parity).
    {
        struct FakeRigidbody3D final : Component {
            FakeRigidbody3D() : Component(ClassID::Rigidbody) {}
        };
        reset_for_test();
        set_event_sink(nullptr);

        GameObject* holder = make_go("overlap_holder", {0, 0, 0});
        // Align BoxCollider2D generation to 0 mod 4 and CircleCollider2D to 0 mod 2 so the old
        // box_gen ^ (circle_gen << 1) key is guaranteed identical after +2 BoxCollider2D and +1 CircleCollider2D.
        add_box(holder, {1, 1}, false);
        while ((class_generation(ClassID::BoxCollider2D) & 3u) != 0u) add_box(holder, {1, 1}, false);
        if ((class_generation(ClassID::CircleCollider2D) & 1u) != 0u) {
            auto* pad = new Collider2D(ClassID::CircleCollider2D);
            pad->radius = 0.5f;
            holder->add_component(pad);
        }

        GameObject* rb3d_go = make_go("overlap_rb3d", {5, 0, 0});
        rb3d_go->add_component(new FakeRigidbody3D());

        const uint64_t xor_before =
            class_generation(ClassID::BoxCollider2D) ^ (class_generation(ClassID::CircleCollider2D) << 1);
        expect(!shares_transform_with_3d_rigidbody(),
               "R8: shares_transform_with_3d_rigidbody() caches false before 2D collider shares 3D Rigidbody");

        // Now add two BoxCollider2Ds on the unrelated GO and one CircleCollider2D on rb3d_go.
        add_box(holder, {1, 1}, false);
        add_box(holder, {1, 1}, false);
        auto* shared_circle = new Collider2D(ClassID::CircleCollider2D);
        shared_circle->radius = 0.5f;
        rb3d_go->add_component(shared_circle);
        const uint64_t xor_after =
            class_generation(ClassID::BoxCollider2D) ^ (class_generation(ClassID::CircleCollider2D) << 1);
        expect(xor_before == xor_after,
               "R8: setup reproduces exact BoxCollider2D/CircleCollider2D XOR collision");

        expect(shares_transform_with_3d_rigidbody(),
               "R8: shares_transform_with_3d_rigidbody() invalidates after +2 BoxCollider2D and +1 CircleCollider2D");

        destroy_go(rb3d_go);
        destroy_go(holder);
    }

    // R9: Nested fixed_update_step_only() before fixed_update_dispatch_only() must reject reentry
    // without clearing pending dispatch or stranding g_stepping == true.
    {
        reset_for_test();
        settings().gravity = {0, 0};
        static int r9_dispatched_events = 0;
        r9_dispatched_events = 0;
        set_event_sink([](const Event&) { r9_dispatched_events++; });

        GameObject* a = make_go("split_a", {0, 0, 0});
        add_box(a, {2, 2}, true);
        GameObject* b = make_go("split_b", {0, 0, 0});
        add_box(b, {1, 1}, false);
        add_body(b, 1);

        expect(fixed_update_step_only(0.02f, 0.02), "R9: first fixed_update_step_only succeeds");
        expect(!fixed_update_step_only(0.02f, 0.04),
               "R9: nested fixed_update_step_only before dispatch is rejected");
        fixed_update_dispatch_only();
        expect(r9_dispatched_events > 0,
               "R9: fixed_update_dispatch_only still dispatches pending events after rejected nested step");
        expect(fixed_update_step_only(0.02f, 0.04),
               "R9: subsequent fixed_update_step_only succeeds (g_stepping was properly reset)");
        fixed_update_dispatch_only();

        set_event_sink(nullptr);
        destroy_go(b);
        destroy_go(a);
    }
}

}  // namespace

int main() {
    profile::set_main_thread();
    install_fake_il2cpp();
    test_listener_mask_skipping();
    test_send_physics_message_and_reuse_callbacks();
    test_single_walk_and_zero_alloc_queries();
    test_review_regressions();
    std::printf("\n%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}

// Tests deferred Kind::ObjectRef fixups and SceneLoadPauseScope balancing inside assets::load_scene():
// 1. Direct ObjectRef fields (same-file forward, same-file backward, cross-file sharedassets0, null,
//    missing, and type-mismatched PPtr -> left null).
// 2. Nested [Serializable] struct containing an ObjectRef.
// 3. Nested [Serializable] class containing an ObjectRef + ISerializationCallbackReceiver::OnAfterDeserialize.
// 4. ObjectRef[] array and List<ObjectRef> fields (including struct[] containing ObjectRef).
// 5. Top-level MonoBehaviour ISerializationCallbackReceiver::OnAfterDeserialize runs AFTER all deferred
//    ObjectRefs are resolved and observes every single reference non-null and bound to the right native object.
// 6. Exact parity between deferred (RADICAL_DEFER_OBJECT_REFS=1) and non-deferred (RADICAL_DEFER_OBJECT_REFS=0)
//    loading on the same synthetic scene.
// 7. SceneLoadPauseScope RAII balancing across normal load_scene() and failed load_scene() (missing index).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "assets/assets.h"
#include "assets/scene.h"
#include "core/object.h"
#include "scripting/gc.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "test_runner.h"

namespace fs = std::filesystem;
using namespace radical;
using namespace radical::serialize;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void set_env_var(const char* name, const char* val) {
#ifdef _WIN32
    _putenv_s(name, val ? val : "");
#else
    if (val) setenv(name, val, 1);
    else unsetenv(name);
#endif
}

// ---- Minimal mock IL2CPP runtime ----

struct FakeClass;
struct FakeType {
    int type_enum = 0;
    FakeClass* klass = nullptr;
};
struct FakeField {
    const char* name = "";
    const FakeType* type = nullptr;
    size_t offset = 0;
    int flags = 0x0006;  // Public
};
struct FakeMethod {
    const char* name = "";
    int param_count = 0;
    bool is_instance = true;
    void (*fn)(Il2CppObject*) = nullptr;
};
struct FakeClass {
    const char* ns = "";
    const char* name = "";
    FakeClass* parent = nullptr;
    FakeClass* elem = nullptr;
    int instance_size = 128;
    int array_elem_size = int(sizeof(void*));
    bool is_valuetype = false;
    bool is_enum = false;
    bool is_generic = false;
    bool implements_callback_recv = false;
    int flags = 0;
    std::vector<FakeField> fields{};
    std::vector<FakeMethod> methods{};
    FakeType type{};
};

struct FakeArray {
    void* klass = nullptr;
    void* monitor = nullptr;
    FakeClass* elem = nullptr;
    uintptr_t length = 0;
    uint8_t* data_bytes() { return reinterpret_cast<uint8_t*>(this) + 32; }
};
static_assert(sizeof(FakeArray) == 32, "FakeArray header matches IL2CPP 32-byte array header");

struct FakeObjHeader {
    FakeClass* klass = nullptr;
    void* monitor = nullptr;
};

// Layout of UnityEngine.Object wrapper: 16-byte header + intptr_t m_CachedPtr.
struct FakeUnityWrapper {
    FakeObjHeader hdr;
    intptr_t cached_ptr = 0;
};

// Layout of System.Collections.Generic.List<T>: 16-byte header + _items + _size.
struct FakeList {
    FakeObjHeader hdr;
    Il2CppArray* items = nullptr;
    int32_t size = 0;
};

// Nested [Serializable] struct with an ObjectRef.
struct FakeSubStruct {
    int32_t tag = 0;
    uint32_t pad = 0;
    Il2CppObject* ref = nullptr;
};

// Nested [Serializable] class with an ObjectRef + OnAfterDeserialize.
struct FakeSubClass {
    FakeObjHeader hdr;
    Il2CppObject* ref = nullptr;
    int32_t tag = 0;
};

// External ScriptableObject loaded from sharedassets0.assets (Pass 1 eager PlayableDirector,
// Pass 1c deferred ObjectRef, and Pass 1c independently cached InnerKeptSO).
struct FakeExtSO {
    FakeObjHeader hdr;
    intptr_t cached_ptr = 0;
    int32_t magic = 0;
};

// External ScriptableObject whose ExtSO[] container fails on element 1 AFTER element 0 loaded
// and cached InnerKeptSO (verifies High #2: container rollback keeps InnerKeptSO's callbacks!).
struct FakeOuterBrokenSO {
    FakeObjHeader hdr;
    intptr_t cached_ptr = 0;
    Il2CppArray* refs = nullptr;
};

// Behaviour with a truncated SubClass[] to verify container-read rollback of BOTH
// deferred ObjectRefs and nested OnAfterDeserialize callbacks + GC handles.
struct FakeBrokenBehaviour {
    FakeObjHeader hdr;
    intptr_t cached_ptr = 0;
    Il2CppArray* broken_subs = nullptr;
};

// Top-level MonoBehaviour test script holding every ObjectRef container shape + aliased slots.
struct FakeTestBehaviour {
    FakeObjHeader hdr;
    intptr_t cached_ptr = 0;
    Il2CppObject* direct_fwd = nullptr;
    Il2CppObject* direct_bwd = nullptr;
    Il2CppObject* cross_file = nullptr;
    Il2CppObject* null_ref = nullptr;
    Il2CppObject* missing_ref = nullptr;
    Il2CppObject* mismatch_ref = nullptr;
    FakeSubStruct nested_struct{};
    Il2CppObject* nested_class = nullptr;
    Il2CppArray* ref_array = nullptr;
    Il2CppArray* struct_array = nullptr;
    Il2CppObject* ref_list = nullptr;
    // Aliased List<GameObject> fields initialized to the same FakeList instance in .ctor (B1).
    Il2CppObject* aliased_list_a = nullptr;
    Il2CppObject* aliased_list_b = nullptr;
    // Aliased SubClass fields initialized to shared instances in .ctor (H1 last-write-wins).
    Il2CppObject* alias_null_a = nullptr;
    Il2CppObject* alias_null_b = nullptr;
    Il2CppObject* alias_immed_a = nullptr;
    Il2CppObject* alias_immed_b = nullptr;
    Il2CppObject* alias_order_a = nullptr;
    Il2CppObject* alias_order_b = nullptr;
    // External ScriptableObject in sharedassets0.assets whose callbacks must run AFTER Pass 1c (H3).
    Il2CppObject* ext_so = nullptr;
    // External ScriptableObject whose container read fails mid-array after caching InnerKeptSO (v3 H2).
    Il2CppObject* outer_broken_so = nullptr;
};

std::vector<std::unique_ptr<uint8_t[]>> g_raw_objs;
std::vector<std::unique_ptr<uint8_t[]>> g_arrays;
std::unordered_map<const void*, FakeClass*> g_obj_class;
std::vector<FakeClass*> g_all_classes;

int g_gc_disable_calls = 0;
int g_gc_enable_calls = 0;
int g_gc_disabled_depth = 0;

// Strong GC handle tracking (B1): separates permanent UnityEngine.Object wrapper handles from
// temporary SceneDeferState holder/callback handles and asserts exact 0 temporary handles remain.
std::unordered_map<uintptr_t, Il2CppObject*> g_live_handles;
std::unordered_map<Il2CppObject*, int> g_rooted_counts;
uintptr_t g_next_handle = 1;
size_t g_peak_temp_handles = 0;
size_t g_total_handle_allocs = 0;
size_t g_total_handle_frees = 0;
Il2CppObject* g_replaced_list_backing = nullptr;
bool g_replaced_backing_was_rooted_on_write = false;
FakeTestBehaviour* g_active_top_mb = nullptr;

struct CallbackObservation {
    int top_calls = 0;
    int sub_calls = 0;
    int broken_sub_calls = 0;
    int ext_so_after_deserialize_calls = 0;
    int ext_so_on_enable_calls = 0;
    bool ext_so_saw_scene_refs_ready = false;
    bool ext_so_saw_gc_enabled = false;
    int pass1_so_after_deserialize_calls = 0;
    int pass1_so_on_enable_calls = 0;
    bool pass1_so_saw_scene_refs_ready = false;
    bool pass1_so_saw_gc_enabled = false;
    int inner_kept_so_after_deserialize_calls = 0;
    int inner_kept_so_on_enable_calls = 0;
    bool inner_kept_so_saw_scene_refs_ready = false;
    bool inner_kept_so_saw_gc_enabled = false;
    bool top_saw_gc_enabled = false;
    bool top_saw_all_non_null = false;
    bool sub_saw_ref_non_null = false;
    Object* top_direct_fwd = nullptr;
    Object* top_direct_bwd = nullptr;
    Object* top_cross_file = nullptr;
    Object* top_struct_ref = nullptr;
    Object* top_class_ref = nullptr;
    Object* top_arr0 = nullptr;
    Object* top_arr1 = nullptr;
    Object* top_sarr0 = nullptr;
    Object* top_list0 = nullptr;
    Object* top_list1 = nullptr;
    Object* top_aliased_list0 = nullptr;
    Object* top_alias_null_ref = nullptr;
    Object* top_alias_immed_ref = nullptr;
    Object* top_alias_order_ref = nullptr;
    Object* top_ext_so = nullptr;
    bool top_null_was_null = false;
    bool top_missing_was_null = false;
    bool top_mismatch_was_null = false;
};
CallbackObservation g_obs;

Object* native_of(Il2CppObject* o) {
    if (!o) return nullptr;
    return object_from_ptr(managed::cached_ptr(o));
}

void on_sub_after_deserialize(Il2CppObject* self) {
    auto* sub = reinterpret_cast<FakeSubClass*>(self);
    if (sub->tag == 777) {
        // Tag 777 belongs to BrokenBehaviour's rolled-back SubClass[] element 0.
        g_obs.broken_sub_calls++;
        return;
    }
    g_obs.sub_calls++;
    if (sub->tag == 88) g_obs.sub_saw_ref_non_null = (native_of(sub->ref) != nullptr);
}

void on_ext_so_after_deserialize(Il2CppObject* self) {
    auto* so = reinterpret_cast<FakeExtSO*>(self);
    const bool refs_ready = (g_active_top_mb && native_of(g_active_top_mb->direct_fwd) != nullptr &&
                             native_of(g_active_top_mb->ext_so) != nullptr);
    const bool gc_ok = (g_gc_disabled_depth == 0);
    if (so->magic == 54321) {
        g_obs.pass1_so_after_deserialize_calls++;
        g_obs.pass1_so_saw_scene_refs_ready = refs_ready;
        g_obs.pass1_so_saw_gc_enabled = gc_ok;
    } else if (so->magic == 99999) {
        g_obs.inner_kept_so_after_deserialize_calls++;
        g_obs.inner_kept_so_saw_scene_refs_ready = refs_ready;
        g_obs.inner_kept_so_saw_gc_enabled = gc_ok;
    } else {
        g_obs.ext_so_after_deserialize_calls++;
        g_obs.ext_so_saw_scene_refs_ready = refs_ready;
        g_obs.ext_so_saw_gc_enabled = gc_ok;
    }
}

void on_ext_so_on_enable(Il2CppObject* self) {
    auto* so = reinterpret_cast<FakeExtSO*>(self);
    const bool refs_ready = (g_active_top_mb && native_of(g_active_top_mb->direct_fwd) != nullptr);
    const bool gc_ok = (g_gc_disabled_depth == 0);
    if (so->magic == 54321) {
        g_obs.pass1_so_on_enable_calls++;
        if (!refs_ready) g_obs.pass1_so_saw_scene_refs_ready = false;
        if (!gc_ok) g_obs.pass1_so_saw_gc_enabled = false;
    } else if (so->magic == 99999) {
        g_obs.inner_kept_so_on_enable_calls++;
        if (!refs_ready) g_obs.inner_kept_so_saw_scene_refs_ready = false;
        if (!gc_ok) g_obs.inner_kept_so_saw_gc_enabled = false;
    } else {
        g_obs.ext_so_on_enable_calls++;
        if (!refs_ready) g_obs.ext_so_saw_scene_refs_ready = false;
        if (!gc_ok) g_obs.ext_so_saw_gc_enabled = false;
    }
}

void on_top_after_deserialize(Il2CppObject* self) {
    g_obs.top_calls++;
    g_obs.top_saw_gc_enabled = (g_gc_disabled_depth == 0);
    auto* mb = reinterpret_cast<FakeTestBehaviour*>(self);
    g_obs.top_direct_fwd = native_of(mb->direct_fwd);
    g_obs.top_direct_bwd = native_of(mb->direct_bwd);
    g_obs.top_cross_file = native_of(mb->cross_file);
    g_obs.top_struct_ref = native_of(mb->nested_struct.ref);
    auto* sub = reinterpret_cast<FakeSubClass*>(mb->nested_class);
    g_obs.top_class_ref = sub ? native_of(sub->ref) : nullptr;
    g_obs.top_null_was_null = (mb->null_ref == nullptr);
    g_obs.top_missing_was_null = (mb->missing_ref == nullptr);
    g_obs.top_mismatch_was_null = (mb->mismatch_ref == nullptr);
    g_obs.top_ext_so = native_of(mb->ext_so);
    if (auto* an = reinterpret_cast<FakeSubClass*>(mb->alias_null_a)) g_obs.top_alias_null_ref = native_of(an->ref);
    if (auto* ai = reinterpret_cast<FakeSubClass*>(mb->alias_immed_a)) g_obs.top_alias_immed_ref = native_of(ai->ref);
    if (auto* ao = reinterpret_cast<FakeSubClass*>(mb->alias_order_a)) g_obs.top_alias_order_ref = native_of(ao->ref);

    if (mb->ref_array) {
        auto* fa = reinterpret_cast<FakeArray*>(mb->ref_array);
        if (fa->length >= 2) {
            auto** elems = reinterpret_cast<Il2CppObject**>(fa->data_bytes());
            g_obs.top_arr0 = native_of(elems[0]);
            g_obs.top_arr1 = native_of(elems[1]);
        }
    }
    if (mb->struct_array) {
        auto* fa = reinterpret_cast<FakeArray*>(mb->struct_array);
        if (fa->length >= 1) {
            auto* elems = reinterpret_cast<FakeSubStruct*>(fa->data_bytes());
            g_obs.top_sarr0 = native_of(elems[0].ref);
        }
    }
    if (mb->ref_list) {
        auto* fl = reinterpret_cast<FakeList*>(mb->ref_list);
        if (fl->items && fl->size >= 2) {
            auto* fa = reinterpret_cast<FakeArray*>(fl->items);
            auto** elems = reinterpret_cast<Il2CppObject**>(fa->data_bytes());
            g_obs.top_list0 = native_of(elems[0]);
            g_obs.top_list1 = native_of(elems[1]);
        }
    }
    if (mb->aliased_list_b) {
        auto* fl = reinterpret_cast<FakeList*>(mb->aliased_list_b);
        if (fl->items && fl->size >= 1) {
            auto* fa = reinterpret_cast<FakeArray*>(fl->items);
            auto** elems = reinterpret_cast<Il2CppObject**>(fa->data_bytes());
            g_obs.top_aliased_list0 = native_of(elems[0]);
        }
    }
    g_obs.top_saw_all_non_null = g_obs.top_direct_fwd && g_obs.top_direct_bwd && g_obs.top_cross_file &&
                                 g_obs.top_struct_ref && g_obs.top_class_ref && g_obs.top_arr0 && g_obs.top_arr1 &&
                                 g_obs.top_sarr0 && g_obs.top_list0 && g_obs.top_list1 && g_obs.top_aliased_list0 &&
                                 g_obs.top_ext_so && g_obs.top_null_was_null && g_obs.top_missing_was_null &&
                                 g_obs.top_mismatch_was_null;
}

FakeClass g_sys_object{"System", "Object", nullptr, nullptr, 16, int(sizeof(void*))};
FakeClass g_sys_int32{"System", "Int32", &g_sys_object, nullptr, 20, 4, true};
FakeClass g_sys_intptr{"System", "IntPtr", &g_sys_object, nullptr, 24, int(sizeof(intptr_t)), true};
FakeClass g_sys_string{"System", "String", &g_sys_object, nullptr, 24, int(sizeof(void*))};
FakeClass g_ue_object{"UnityEngine", "Object", &g_sys_object, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_component{"UnityEngine", "Component", &g_ue_object, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_behaviour{"UnityEngine", "Behaviour", &g_ue_component, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_mb{"UnityEngine", "MonoBehaviour", &g_ue_behaviour, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_go{"UnityEngine", "GameObject", &g_ue_object, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_tf{"UnityEngine", "Transform", &g_ue_component, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_so{"UnityEngine", "ScriptableObject", &g_ue_object, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_text_asset{"UnityEngine", "TextAsset", &g_ue_object, nullptr, int(sizeof(FakeUnityWrapper)), int(sizeof(void*))};
FakeClass g_ue_serialize_field{"UnityEngine", "SerializeField", &g_sys_object, nullptr, 16, int(sizeof(void*))};
FakeClass g_ue_serialize_ref{"UnityEngine", "SerializeReference", &g_sys_object, nullptr, 16, int(sizeof(void*))};
FakeClass g_ue_callback_recv{"UnityEngine", "ISerializationCallbackReceiver", nullptr, nullptr, 16, int(sizeof(void*))};

FakeClass g_sub_struct{"Game", "SubStruct", &g_sys_object, nullptr, int(16 + sizeof(FakeSubStruct)),
                       int(sizeof(FakeSubStruct)), true};
FakeClass g_sub_class{"Game", "SubClass", &g_sys_object, nullptr, int(sizeof(FakeSubClass)), int(sizeof(void*))};
FakeClass g_sub_class_arr{"Game", "SubClass[]", &g_sys_object, &g_sub_class, 32, int(sizeof(void*))};
FakeClass g_go_arr{"UnityEngine", "GameObject[]", &g_sys_object, &g_ue_go, 32, int(sizeof(void*))};
FakeClass g_struct_arr{"Game", "SubStruct[]", &g_sys_object, &g_sub_struct, 32, int(sizeof(FakeSubStruct))};
FakeClass g_go_list{"System.Collections.Generic", "List`1", &g_sys_object, nullptr, int(sizeof(FakeList)),
                    int(sizeof(void*))};
FakeClass g_ext_so{"Game", "ExtSO", &g_ue_so, nullptr, int(sizeof(FakeExtSO)), int(sizeof(void*))};
FakeClass g_ext_so_arr{"Game", "ExtSO[]", &g_sys_object, &g_ext_so, 32, int(sizeof(void*))};
FakeClass g_outer_broken_so{"Game", "OuterBrokenSO", &g_ue_so, nullptr, int(sizeof(FakeOuterBrokenSO)),
                            int(sizeof(void*))};
FakeClass g_broken_mb{"Game", "BrokenBehaviour", &g_ue_mb, nullptr, int(sizeof(FakeBrokenBehaviour)), int(sizeof(void*))};
FakeClass g_test_mb{"Game", "TestBehaviour", &g_ue_mb, nullptr, int(sizeof(FakeTestBehaviour)), int(sizeof(void*))};

Il2CppClass* as_cls(FakeClass* c) { return reinterpret_cast<Il2CppClass*>(c); }
FakeClass* from_cls(Il2CppClass* c) { return reinterpret_cast<FakeClass*>(c); }
const Il2CppType* as_type(const FakeType* t) { return reinterpret_cast<const Il2CppType*>(t); }
const FakeType* from_type(const Il2CppType* t) { return reinterpret_cast<const FakeType*>(t); }

int g_fake_domain = 1;
int g_fake_assembly = 1;
int g_fake_image = 1;

Il2CppDomain* f_domain_get() { return reinterpret_cast<Il2CppDomain*>(&g_fake_domain); }
const Il2CppAssembly** f_domain_get_assemblies(const Il2CppDomain*, size_t* size) {
    static const Il2CppAssembly* list[1] = {reinterpret_cast<const Il2CppAssembly*>(&g_fake_assembly)};
    *size = 1;
    return list;
}
const Il2CppImage* f_assembly_get_image(const Il2CppAssembly*) {
    return reinterpret_cast<const Il2CppImage*>(&g_fake_image);
}
const Il2CppImage* f_class_get_image(Il2CppClass*) { return reinterpret_cast<const Il2CppImage*>(&g_fake_image); }
const char* f_image_get_name(const Il2CppImage*) { return "Game.dll"; }
size_t f_image_get_class_count(const Il2CppImage*) { return g_all_classes.size(); }
const Il2CppClass* f_image_get_class(const Il2CppImage*, size_t i) {
    return i < g_all_classes.size() ? as_cls(g_all_classes[i]) : nullptr;
}
Il2CppClass* f_class_from_name(const Il2CppImage*, const char* ns, const char* name) {
    for (FakeClass* c : g_all_classes) {
        if (std::strcmp(c->ns, ns ? ns : "") == 0 && std::strcmp(c->name, name ? name : "") == 0) return as_cls(c);
    }
    return nullptr;
}
Il2CppClass* f_class_from_type(const Il2CppType* t) { return t ? as_cls(from_type(t)->klass) : nullptr; }
const Il2CppType* f_class_get_type(Il2CppClass* k) { return k ? as_type(&from_cls(k)->type) : nullptr; }
int f_type_get_type(const Il2CppType* t) { return t ? from_type(t)->type_enum : 0; }
const char* f_class_get_name(Il2CppClass* k) { return k ? from_cls(k)->name : ""; }
const char* f_class_get_namespace(Il2CppClass* k) { return k ? from_cls(k)->ns : ""; }
Il2CppClass* f_class_get_parent(Il2CppClass* k) { return k ? as_cls(from_cls(k)->parent) : nullptr; }
Il2CppClass* f_class_get_declaring_type(Il2CppClass*) { return nullptr; }
int f_class_get_flags(const Il2CppClass* k) { return k ? reinterpret_cast<const FakeClass*>(k)->flags : 0; }
bool f_class_is_abstract(const Il2CppClass*) { return false; }
int32_t f_class_value_size(Il2CppClass* k, uint32_t* align) {
    if (align) *align = 4;
    return k ? from_cls(k)->array_elem_size : 0;
}
const Il2CppType* f_class_enum_basetype(Il2CppClass*) { return nullptr; }
Il2CppClass* f_class_get_element_class(Il2CppClass* k) { return k ? as_cls(from_cls(k)->elem) : nullptr; }
int32_t f_class_instance_size(Il2CppClass* k) { return k ? from_cls(k)->instance_size : 16; }
int32_t f_class_array_element_size(const Il2CppClass* k) {
    return k ? reinterpret_cast<const FakeClass*>(k)->array_elem_size : int32_t(sizeof(void*));
}
bool f_class_is_valuetype(const Il2CppClass* k) { return k && reinterpret_cast<const FakeClass*>(k)->is_valuetype; }
bool f_class_is_enum(const Il2CppClass* k) { return k && reinterpret_cast<const FakeClass*>(k)->is_enum; }
bool f_class_is_generic(const Il2CppClass* k) { return k && reinterpret_cast<const FakeClass*>(k)->is_generic; }
bool f_class_is_subclass_of(Il2CppClass* k, Il2CppClass* kc, bool check_interfaces) {
    FakeClass* fk = from_cls(k);
    FakeClass* fkc = from_cls(kc);
    if (!fk || !fkc) return false;
    if (check_interfaces && fkc == &g_ue_callback_recv && fk->implements_callback_recv) return true;
    for (FakeClass* c = fk; c; c = c->parent)
        if (c == fkc) return true;
    return false;
}
FieldInfo* f_class_get_fields(Il2CppClass* k, void** iter) {
    auto* fc = from_cls(k);
    auto idx = reinterpret_cast<uintptr_t>(*iter);
    if (!fc || idx >= fc->fields.size()) return nullptr;
    *iter = reinterpret_cast<void*>(idx + 1);
    return reinterpret_cast<FieldInfo*>(&fc->fields[idx]);
}
FieldInfo* f_class_get_field_from_name(Il2CppClass* k, const char* name) {
    for (FakeClass* fc = from_cls(k); fc; fc = fc->parent) {
        for (auto& f : fc->fields)
            if (std::strcmp(f.name, name) == 0) return reinterpret_cast<FieldInfo*>(&f);
    }
    return nullptr;
}
const char* f_field_get_name(FieldInfo* f) { return f ? reinterpret_cast<FakeField*>(f)->name : ""; }
const Il2CppType* f_field_get_type(FieldInfo* f) { return f ? as_type(reinterpret_cast<FakeField*>(f)->type) : nullptr; }
size_t f_field_get_offset(FieldInfo* f) { return f ? reinterpret_cast<FakeField*>(f)->offset : 0; }
int f_field_get_flags(FieldInfo* f) { return f ? reinterpret_cast<FakeField*>(f)->flags : 0; }
bool f_field_has_attribute(FieldInfo*, Il2CppClass*) { return false; }

const MethodInfo* f_class_get_methods(Il2CppClass* k, void** iter) {
    auto* fc = from_cls(k);
    auto idx = reinterpret_cast<uintptr_t>(*iter);
    if (!fc || idx >= fc->methods.size()) return nullptr;
    *iter = reinterpret_cast<void*>(idx + 1);
    return reinterpret_cast<const MethodInfo*>(&fc->methods[idx]);
}
const MethodInfo* f_class_get_method_from_name(Il2CppClass* k, const char* name, int argc) {
    for (FakeClass* fc = from_cls(k); fc; fc = fc->parent) {
        for (auto& m : fc->methods) {
            if (std::strcmp(m.name, name) == 0 && (argc < 0 || m.param_count == argc))
                return reinterpret_cast<const MethodInfo*>(&m);
        }
    }
    return nullptr;
}
const char* f_method_get_name(const MethodInfo* m) { return m ? reinterpret_cast<const FakeMethod*>(m)->name : ""; }
uint32_t f_method_get_param_count(const MethodInfo* m) {
    return m ? uint32_t(reinterpret_cast<const FakeMethod*>(m)->param_count) : 0;
}
bool f_method_is_instance(const MethodInfo* m) { return m && reinterpret_cast<const FakeMethod*>(m)->is_instance; }
Il2CppObject* f_runtime_invoke(const MethodInfo* m, void* obj, void**, Il2CppException** exc) {
    if (exc) *exc = nullptr;
    auto* fm = reinterpret_cast<const FakeMethod*>(m);
    if (fm && fm->fn) fm->fn(reinterpret_cast<Il2CppObject*>(obj));
    return nullptr;
}
void f_runtime_class_init(Il2CppClass*) {}

Il2CppObject* f_object_new(const Il2CppClass* k) {
    auto* fc = const_cast<FakeClass*>(reinterpret_cast<const FakeClass*>(k));
    size_t sz = fc ? size_t(fc->instance_size) : 64;
    if (sz < 16) sz = 16;
    auto buf = std::make_unique<uint8_t[]>(sz);
    std::memset(buf.get(), 0, sz);
    auto* hdr = reinterpret_cast<FakeObjHeader*>(buf.get());
    hdr->klass = fc;
    Il2CppObject* ptr = reinterpret_cast<Il2CppObject*>(buf.get());
    g_obj_class[ptr] = fc;
    g_raw_objs.push_back(std::move(buf));
    return ptr;
}
Il2CppClass* f_object_get_class(Il2CppObject* o) {
    auto it = g_obj_class.find(o);
    return it != g_obj_class.end() ? as_cls(it->second) : nullptr;
}
Il2CppArray* f_array_new(Il2CppClass* elem_cls, uintptr_t len) {
    auto* fc = from_cls(elem_cls);
    const size_t stride = fc ? size_t(fc->array_elem_size) : sizeof(void*);
    const size_t total = 32 + size_t(len) * stride;
    auto raw = std::make_unique<uint8_t[]>(total);
    std::memset(raw.get(), 0, total);
    auto* a = reinterpret_cast<FakeArray*>(raw.get());
    a->elem = fc;
    a->length = len;
    Il2CppArray* ptr = reinterpret_cast<Il2CppArray*>(raw.get());
    g_arrays.push_back(std::move(raw));
    return ptr;
}
uint32_t f_array_length(Il2CppArray* a) { return a ? uint32_t(reinterpret_cast<FakeArray*>(a)->length) : 0; }
void* f_array_data_ptr(Il2CppArray* a) {
    auto* fa = reinterpret_cast<FakeArray*>(a);
    return (fa && fa->length > 0) ? fa->data_bytes() : nullptr;
}
uint32_t f_array_header_size() { return 32; }
void f_gc_wbarrier_set_field(Il2CppObject* holder, void** target, void* value) {
    // Capture the replaced backing array when aliased_list_b overwrites aliased_list_a's shared List._items.
    if (g_active_top_mb && holder == g_active_top_mb->aliased_list_a &&
        target == reinterpret_cast<void**>(&reinterpret_cast<FakeList*>(holder)->items) && *target && *target != value) {
        g_replaced_list_backing = reinterpret_cast<Il2CppObject*>(*target);
    }
    // When Pass 1c writes into the replaced (otherwise unreachable!) backing array, verify it is strongly GC-rooted.
    if (g_replaced_list_backing && holder == g_replaced_list_backing && value != nullptr) {
        auto it = g_rooted_counts.find(holder);
        if (it != g_rooted_counts.end() && it->second > 0) g_replaced_backing_was_rooted_on_write = true;
    }
    *target = value;
}
void* f_gc_alloc_fixed(size_t sz) { return std::calloc(1, sz ? sz : 1); }
size_t temp_handle_count() {
    const auto wc = managed::wrapper_counts();
    const size_t permanent = size_t(wc.handles) + size_t(wc.retained_handles);
    expect(g_live_handles.size() >= permanent, "live GC handles >= permanent wrapper handles");
    return g_live_handles.size() >= permanent ? (g_live_handles.size() - permanent) : 0;
}
Il2CppGCHandle f_gchandle_new(Il2CppObject* obj, bool) {
    const uintptr_t h = g_next_handle++;
    g_live_handles[h] = obj;
    g_rooted_counts[obj]++;
    g_total_handle_allocs++;
    const size_t th = temp_handle_count();
    if (th > g_peak_temp_handles) g_peak_temp_handles = th;
    return reinterpret_cast<Il2CppGCHandle>(h);
}
void f_gchandle_free(Il2CppGCHandle handle) {
    const uintptr_t h = reinterpret_cast<uintptr_t>(handle);
    auto it = g_live_handles.find(h);
    if (it != g_live_handles.end()) {
        Il2CppObject* obj = it->second;
        g_live_handles.erase(it);
        auto rc = g_rooted_counts.find(obj);
        if (rc != g_rooted_counts.end()) {
            if (--rc->second <= 0) g_rooted_counts.erase(rc);
        }
        g_total_handle_frees++;
    }
}
void f_gc_disable() {
    g_gc_disable_calls++;
    g_gc_disabled_depth++;
}
void f_gc_enable() {
    g_gc_enable_calls++;
    if (g_gc_disabled_depth > 0) g_gc_disabled_depth--;
}
bool f_gc_is_disabled() { return g_gc_disabled_depth > 0; }
int64_t f_gc_heap_size() { return 16LL * 1024 * 1024; }
void f_add_icall(const char*, Il2CppMethodPointer) {}

// TestBehaviour..ctor pre-initializes aliased List<T> and aliased SubClass fields to exercise B1 and H1.
void on_test_mb_ctor(Il2CppObject* self) {
    auto* mb = reinterpret_cast<FakeTestBehaviour*>(self);
    g_active_top_mb = mb;
    Il2CppObject* shared_list = f_object_new(as_cls(&g_go_list));
    mb->aliased_list_a = shared_list;
    mb->aliased_list_b = shared_list;
    Il2CppObject* shared_null = f_object_new(as_cls(&g_sub_class));
    mb->alias_null_a = shared_null;
    mb->alias_null_b = shared_null;
    Il2CppObject* shared_immed = f_object_new(as_cls(&g_sub_class));
    mb->alias_immed_a = shared_immed;
    mb->alias_immed_b = shared_immed;
    Il2CppObject* shared_order = f_object_new(as_cls(&g_sub_class));
    mb->alias_order_a = shared_order;
    mb->alias_order_b = shared_order;
}

void setup_mock_il2cpp() {
    g_sys_object.type = {0x1C, &g_sys_object};
    g_sys_int32.type = {0x08, &g_sys_int32};
    g_sys_intptr.type = {0x18, &g_sys_intptr};
    g_sys_string.type = {0x0E, &g_sys_string};
    g_ue_object.type = {0x12, &g_ue_object};
    g_ue_component.type = {0x12, &g_ue_component};
    g_ue_behaviour.type = {0x12, &g_ue_behaviour};
    g_ue_mb.type = {0x12, &g_ue_mb};
    g_ue_go.type = {0x12, &g_ue_go};
    g_ue_tf.type = {0x12, &g_ue_tf};
    g_ue_so.type = {0x12, &g_ue_so};
    g_ue_text_asset.type = {0x12, &g_ue_text_asset};
    g_ue_serialize_field.type = {0x12, &g_ue_serialize_field};
    g_ue_serialize_ref.type = {0x12, &g_ue_serialize_ref};
    g_ue_callback_recv.type = {0x12, &g_ue_callback_recv};
    g_sub_struct.type = {0x11, &g_sub_struct};
    g_sub_struct.flags = 0x2000;  // TYPE_ATTRIBUTE_SERIALIZABLE
    g_sub_class.type = {0x12, &g_sub_class};
    g_sub_class.flags = 0x2000;   // TYPE_ATTRIBUTE_SERIALIZABLE
    g_sub_class_arr.type = {0x1D, &g_sub_class_arr};
    g_go_arr.type = {0x1D, &g_go_arr};
    g_struct_arr.type = {0x1D, &g_struct_arr};
    g_go_list.type = {0x15, &g_go_list};
    g_go_list.is_generic = true;
    g_ext_so.type = {0x12, &g_ext_so};
    g_ext_so_arr.type = {0x1D, &g_ext_so_arr};
    g_outer_broken_so.type = {0x12, &g_outer_broken_so};
    g_broken_mb.type = {0x12, &g_broken_mb};
    g_test_mb.type = {0x12, &g_test_mb};

    g_ue_object.fields = {{"m_CachedPtr", &g_sys_intptr.type, offsetof(FakeUnityWrapper, cached_ptr), 0x0001}};

    // Struct fields in IL2CPP are offset by object header (16 bytes).
    g_sub_struct.fields = {
        {"tag", &g_sys_int32.type, 16 + offsetof(FakeSubStruct, tag), 0x0006},
        {"ref", &g_ue_go.type, 16 + offsetof(FakeSubStruct, ref), 0x0006},
    };

    g_sub_class.implements_callback_recv = true;
    g_sub_class.fields = {
        {"ref", &g_ue_go.type, offsetof(FakeSubClass, ref), 0x0006},
        {"tag", &g_sys_int32.type, offsetof(FakeSubClass, tag), 0x0006},
    };
    g_sub_class.methods = {{"OnAfterDeserialize", 0, true, on_sub_after_deserialize}};

    g_go_list.fields = {
        {"_items", &g_go_arr.type, offsetof(FakeList, items), 0x0001},
        {"_size", &g_sys_int32.type, offsetof(FakeList, size), 0x0001},
    };

    g_ext_so.implements_callback_recv = true;
    g_ext_so.fields = {{"magic", &g_sys_int32.type, offsetof(FakeExtSO, magic), 0x0006}};
    g_ext_so.methods = {
        {"OnAfterDeserialize", 0, true, on_ext_so_after_deserialize},
        {"OnEnable", 0, true, on_ext_so_on_enable},
    };

    g_outer_broken_so.fields = {{"refs", &g_ext_so_arr.type, offsetof(FakeOuterBrokenSO, refs), 0x0006}};

    g_broken_mb.fields = {{"broken_subs", &g_sub_class_arr.type, offsetof(FakeBrokenBehaviour, broken_subs), 0x0006}};

    g_test_mb.implements_callback_recv = true;
    g_test_mb.fields = {
        {"direct_fwd", &g_ue_go.type, offsetof(FakeTestBehaviour, direct_fwd), 0x0006},
        {"direct_bwd", &g_ue_go.type, offsetof(FakeTestBehaviour, direct_bwd), 0x0006},
        {"cross_file", &g_ue_text_asset.type, offsetof(FakeTestBehaviour, cross_file), 0x0006},
        {"null_ref", &g_ue_go.type, offsetof(FakeTestBehaviour, null_ref), 0x0006},
        {"missing_ref", &g_ue_go.type, offsetof(FakeTestBehaviour, missing_ref), 0x0006},
        {"mismatch_ref", &g_ue_text_asset.type, offsetof(FakeTestBehaviour, mismatch_ref), 0x0006},
        {"nested_struct", &g_sub_struct.type, offsetof(FakeTestBehaviour, nested_struct), 0x0006},
        {"nested_class", &g_sub_class.type, offsetof(FakeTestBehaviour, nested_class), 0x0006},
        {"ref_array", &g_go_arr.type, offsetof(FakeTestBehaviour, ref_array), 0x0006},
        {"struct_array", &g_struct_arr.type, offsetof(FakeTestBehaviour, struct_array), 0x0006},
        {"ref_list", &g_go_list.type, offsetof(FakeTestBehaviour, ref_list), 0x0006},
        {"aliased_list_a", &g_go_list.type, offsetof(FakeTestBehaviour, aliased_list_a), 0x0006},
        {"aliased_list_b", &g_go_list.type, offsetof(FakeTestBehaviour, aliased_list_b), 0x0006},
        {"alias_null_a", &g_sub_class.type, offsetof(FakeTestBehaviour, alias_null_a), 0x0006},
        {"alias_null_b", &g_sub_class.type, offsetof(FakeTestBehaviour, alias_null_b), 0x0006},
        {"alias_immed_a", &g_sub_class.type, offsetof(FakeTestBehaviour, alias_immed_a), 0x0006},
        {"alias_immed_b", &g_sub_class.type, offsetof(FakeTestBehaviour, alias_immed_b), 0x0006},
        {"alias_order_a", &g_sub_class.type, offsetof(FakeTestBehaviour, alias_order_a), 0x0006},
        {"alias_order_b", &g_sub_class.type, offsetof(FakeTestBehaviour, alias_order_b), 0x0006},
        {"ext_so", &g_ext_so.type, offsetof(FakeTestBehaviour, ext_so), 0x0006},
        {"outer_broken_so", &g_outer_broken_so.type, offsetof(FakeTestBehaviour, outer_broken_so), 0x0006},
    };
    g_test_mb.methods = {
        {".ctor", 0, true, on_test_mb_ctor},
        {"OnAfterDeserialize", 0, true, on_top_after_deserialize},
    };

    g_all_classes = {
        &g_sys_object, &g_sys_int32,  &g_sys_intptr,   &g_sys_string,         &g_ue_object,
        &g_ue_component, &g_ue_behaviour, &g_ue_mb,    &g_ue_go,              &g_ue_tf,
        &g_ue_so,      &g_ue_text_asset, &g_ue_serialize_field, &g_ue_serialize_ref, &g_ue_callback_recv,
        &g_sub_struct, &g_sub_class,  &g_sub_class_arr, &g_go_arr,            &g_struct_arr,
        &g_go_list,    &g_ext_so,     &g_ext_so_arr,   &g_outer_broken_so,    &g_broken_mb,
        &g_test_mb,
    };

    il2cpp::il2cpp_domain_get = f_domain_get;
    il2cpp::il2cpp_domain_get_assemblies = f_domain_get_assemblies;
    il2cpp::il2cpp_assembly_get_image = f_assembly_get_image;
    il2cpp::il2cpp_class_get_image = f_class_get_image;
    il2cpp::il2cpp_image_get_name = f_image_get_name;
    il2cpp::il2cpp_image_get_class_count = f_image_get_class_count;
    il2cpp::il2cpp_image_get_class = f_image_get_class;
    il2cpp::il2cpp_class_from_name = f_class_from_name;
    il2cpp::il2cpp_class_from_type = f_class_from_type;
    il2cpp::il2cpp_class_get_type = f_class_get_type;
    il2cpp::il2cpp_type_get_type = f_type_get_type;
    il2cpp::il2cpp_class_get_name = f_class_get_name;
    il2cpp::il2cpp_class_get_namespace = f_class_get_namespace;
    il2cpp::il2cpp_class_get_parent = f_class_get_parent;
    il2cpp::il2cpp_class_get_declaring_type = f_class_get_declaring_type;
    il2cpp::il2cpp_class_get_flags = f_class_get_flags;
    il2cpp::il2cpp_class_is_abstract = f_class_is_abstract;
    il2cpp::il2cpp_class_value_size = f_class_value_size;
    il2cpp::il2cpp_class_enum_basetype = f_class_enum_basetype;
    il2cpp::il2cpp_class_get_element_class = f_class_get_element_class;
    il2cpp::il2cpp_class_instance_size = f_class_instance_size;
    il2cpp::il2cpp_class_array_element_size = f_class_array_element_size;
    il2cpp::il2cpp_class_is_valuetype = f_class_is_valuetype;
    il2cpp::il2cpp_class_is_enum = f_class_is_enum;
    il2cpp::il2cpp_class_is_generic = f_class_is_generic;
    il2cpp::il2cpp_class_is_subclass_of = f_class_is_subclass_of;
    il2cpp::il2cpp_class_get_fields = f_class_get_fields;
    il2cpp::il2cpp_class_get_field_from_name = f_class_get_field_from_name;
    il2cpp::il2cpp_field_get_name = f_field_get_name;
    il2cpp::il2cpp_field_get_type = f_field_get_type;
    il2cpp::il2cpp_field_get_offset = f_field_get_offset;
    il2cpp::il2cpp_field_get_flags = f_field_get_flags;
    il2cpp::il2cpp_field_has_attribute = f_field_has_attribute;
    il2cpp::il2cpp_class_get_methods = f_class_get_methods;
    il2cpp::il2cpp_class_get_method_from_name = f_class_get_method_from_name;
    il2cpp::il2cpp_method_get_name = f_method_get_name;
    il2cpp::il2cpp_method_get_param_count = f_method_get_param_count;
    il2cpp::il2cpp_method_is_instance = f_method_is_instance;
    il2cpp::il2cpp_runtime_invoke = f_runtime_invoke;
    il2cpp::il2cpp_runtime_class_init = f_runtime_class_init;
    il2cpp::il2cpp_object_new = f_object_new;
    il2cpp::il2cpp_object_get_class = f_object_get_class;
    il2cpp::il2cpp_array_new = f_array_new;
    il2cpp::il2cpp_array_length = f_array_length;
    il2cpp::il2cpp_array_data_ptr = f_array_data_ptr;
    il2cpp::il2cpp_array_object_header_size = f_array_header_size;
    il2cpp::il2cpp_gc_wbarrier_set_field = f_gc_wbarrier_set_field;
    il2cpp::il2cpp_gc_alloc_fixed = f_gc_alloc_fixed;
    il2cpp::il2cpp_gchandle_new = f_gchandle_new;
    il2cpp::il2cpp_gchandle_free = f_gchandle_free;
    il2cpp::il2cpp_gc_disable = f_gc_disable;
    il2cpp::il2cpp_gc_enable = f_gc_enable;
    il2cpp::il2cpp_gc_is_disabled = f_gc_is_disabled;
    il2cpp::il2cpp_gc_get_heap_size = f_gc_heap_size;
    il2cpp::il2cpp_add_internal_call = f_add_icall;

    managed::init();
}

// ---- Synthetic Unity file builders ----

void push_le16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}
void push_le32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_le64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; i++) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 3; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_be64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 7; i >= 0; i--) b.push_back(uint8_t(v >> (8 * i)));
}
void push_f32(std::vector<uint8_t>& b, float v) {
    uint32_t u = 0;
    std::memcpy(&u, &v, 4);
    push_le32(b, u);
}
void push_pptr(std::vector<uint8_t>& b, int32_t fid, int64_t pid) {
    push_le32(b, uint32_t(fid));
    push_le64(b, uint64_t(pid));
}
void push_rtts_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
}
void push_unity_str(std::vector<uint8_t>& b, const std::string& s) {
    push_le32(b, uint32_t(s.size()));
    b.insert(b.end(), s.begin(), s.end());
    while (b.size() % 4) b.push_back(0);
}
void align4(std::vector<uint8_t>& b) {
    while (b.size() % 4) b.push_back(0);
}

struct NodeSpec {
    uint8_t level;
    const char* type;
    const char* name;
    int32_t byte_size;
    uint32_t meta_flag;
};

std::vector<uint8_t> build_schema() {
    constexpr uint32_t kAlign = 0x4000u;

    const std::vector<NodeSpec> bs_nodes = {
        {0, "BuildSettings", "Base", -1, 0},
        {1, "vector", "scenes", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "string", "data", -1, 0},
        {4, "Array", "Array", -1, kAlign},
        {5, "int", "size", 4, 0},
        {5, "char", "data", 1, 0},
    };
    const std::vector<NodeSpec> go_nodes = {
        {0, "GameObject", "Base", -1, 0},
        {1, "vector", "m_Component", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "ComponentPair", "data", 12, 0},
        {4, "PPtr<Component>", "component", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
        {1, "unsigned int", "m_Layer", 4, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "UInt16", "m_Tag", 2, 0},
        {1, "bool", "m_IsActive", 1, kAlign},
    };
    const std::vector<NodeSpec> tf_nodes = {
        {0, "Transform", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "Quaternionf", "m_LocalRotation", 16, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0}, {2, "float", "w", 4, 0},
        {1, "Vector3f", "m_LocalPosition", 12, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0},
        {1, "Vector3f", "m_LocalScale", 12, 0},
        {2, "float", "x", 4, 0}, {2, "float", "y", 4, 0}, {2, "float", "z", 4, 0},
        {1, "vector", "m_Children", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "PPtr<Transform>", "data", 12, 0},
        {4, "int", "m_FileID", 4, 0},
        {4, "SInt64", "m_PathID", 8, 0},
        {1, "PPtr<Transform>", "m_Father", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
    };
    const std::vector<NodeSpec> text_nodes = {
        {0, "TextAsset", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "string", "m_Script", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
    };
    const std::vector<NodeSpec> mb_nodes = {
        {0, "MonoBehaviour", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "UInt8", "m_Enabled", 1, kAlign},
        {1, "PPtr<MonoScript>", "m_Script", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
    };
    const std::vector<NodeSpec> ms_nodes = {
        {0, "MonoScript", "Base", -1, 0},
        {1, "string", "m_Name", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "int", "m_ExecutionOrder", 4, 0},
        {1, "string", "m_ClassName", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "string", "m_Namespace", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
        {1, "string", "m_AssemblyName", -1, 0},
        {2, "Array", "Array", -1, kAlign},
        {3, "int", "size", 4, 0},
        {3, "char", "data", 1, 0},
    };

    const std::vector<NodeSpec> pd_nodes = {
        {0, "PlayableDirector", "Base", -1, 0},
        {1, "PPtr<GameObject>", "m_GameObject", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "UInt8", "m_Enabled", 1, kAlign},
        {1, "PPtr<Object>", "m_PlayableAsset", 12, 0},
        {2, "int", "m_FileID", 4, 0},
        {2, "SInt64", "m_PathID", 8, 0},
        {1, "vector", "m_SceneBindings", -1, 0},
        {2, "Array", "Array", -1, 0},
        {3, "int", "size", 4, 0},
        {3, "GenericBinding", "data", 24, 0},
        {4, "PPtr<Object>", "key", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
        {4, "PPtr<Object>", "value", 12, 0},
        {5, "int", "m_FileID", 4, 0},
        {5, "SInt64", "m_PathID", 8, 0},
    };

    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> str_idx;
    auto sid = [&](const std::string& s) -> uint32_t {
        auto it = str_idx.find(s);
        if (it != str_idx.end()) return it->second;
        uint32_t id = uint32_t(strings.size());
        strings.push_back(s);
        str_idx[s] = id;
        return id;
    };
    sid("");

    struct ClassDef {
        int32_t id;
        const char* name;
        const std::vector<NodeSpec>* nodes;
    };
    const ClassDef classes[] = {
        {1, "GameObject", &go_nodes},
        {4, "Transform", &tf_nodes},
        {49, "TextAsset", &text_nodes},
        {114, "MonoBehaviour", &mb_nodes},
        {115, "MonoScript", &ms_nodes},
        {141, "BuildSettings", &bs_nodes},
        {320, "PlayableDirector", &pd_nodes},
    };
    for (const auto& c : classes) {
        sid(c.name);
        for (const auto& n : *c.nodes) {
            sid(n.type);
            sid(n.name);
        }
    }

    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'T', 'T', 'S'});
    push_le32(out, 1);
    push_rtts_str(out, "6000.3.23f1");
    push_rtts_str(out, "synthetic deferred_object_ref schema");
    push_le32(out, uint32_t(strings.size()));
    for (const std::string& s : strings) push_rtts_str(out, s);
    push_le32(out, 0);
    push_le32(out, uint32_t(sizeof(classes) / sizeof(classes[0])));
    for (const auto& c : classes) {
        push_le32(out, uint32_t(c.id));
        push_le32(out, sid(c.name));
        push_le32(out, sid(""));
        push_le32(out, 0);
        push_le64(out, 0);
        push_le32(out, uint32_t(c.nodes->size()));
        for (const auto& n : *c.nodes) {
            out.push_back(n.level);
            out.push_back(0);
            push_le16(out, 1);
            push_le32(out, sid(n.type));
            push_le32(out, sid(n.name));
            push_le32(out, uint32_t(n.byte_size));
            push_le32(out, n.meta_flag);
        }
    }
    return out;
}

struct ObjSpec {
    int64_t path_id;
    int32_t class_id;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> build_serialized_file(const std::vector<ObjSpec>& objs, const std::vector<size_t>& data_order,
                                           const std::vector<std::string>& externals = {}) {
    std::vector<uint8_t> meta;
    const char* ver = "6000.3.23f1";
    meta.insert(meta.end(), ver, ver + std::strlen(ver) + 1);
    push_le32(meta, 5);
    meta.push_back(0);
    push_le32(meta, uint32_t(objs.size()));
    for (const auto& o : objs) {
        push_le32(meta, uint32_t(o.class_id));
        meta.push_back(0);
        meta.push_back(0xFF);
        meta.push_back(0xFF);
        if (o.class_id == 114) {
            for (int i = 0; i < 16; i++) meta.push_back(0);
        }
        for (int i = 0; i < 16; i++) meta.push_back(0);
    }
    push_le32(meta, uint32_t(objs.size()));
    align4(meta);

    std::vector<uint8_t> data;
    std::vector<uint64_t> offsets(objs.size(), 0);
    for (size_t idx : data_order) {
        while (data.size() % 8) data.push_back(0);
        offsets[idx] = data.size();
        data.insert(data.end(), objs[idx].payload.begin(), objs[idx].payload.end());
    }
    for (size_t i = 0; i < objs.size(); i++) {
        push_le64(meta, uint64_t(objs[i].path_id));
        push_le64(meta, offsets[i]);
        push_le32(meta, uint32_t(objs[i].payload.size()));
        push_le32(meta, uint32_t(i));
    }
    push_le32(meta, 0);  // script types
    push_le32(meta, uint32_t(externals.size()));
    for (const std::string& ext : externals) {
        meta.push_back(0);  // temp_empty
        for (int i = 0; i < 16; i++) meta.push_back(0);
        push_le32(meta, 0);
        meta.insert(meta.end(), ext.begin(), ext.end());
        meta.push_back(0);
    }
    push_le32(meta, 0);  // ref types
    meta.push_back(0);   // user_info

    const uint64_t header_size = 48;
    const uint64_t data_offset = (header_size + meta.size() + 15) & ~uint64_t(15);
    const uint64_t file_size = data_offset + data.size();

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
    push_be64(out, file_size);
    push_be64(out, data_offset);
    push_be64(out, 0);
    out.insert(out.end(), meta.begin(), meta.end());
    out.resize(size_t(data_offset), 0);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

std::vector<uint8_t> make_go(const std::string& name, const std::vector<int64_t>& comps) {
    std::vector<uint8_t> p;
    push_le32(p, uint32_t(comps.size()));
    for (int64_t cid : comps) push_pptr(p, 0, cid);
    push_le32(p, 0);
    push_unity_str(p, name);
    push_le16(p, 0);
    p.push_back(1);
    align4(p);
    return p;
}

std::vector<uint8_t> make_tf(int64_t go_id) {
    std::vector<uint8_t> p;
    push_pptr(p, 0, go_id);
    push_f32(p, 0); push_f32(p, 0); push_f32(p, 0); push_f32(p, 1);
    push_f32(p, 0); push_f32(p, 0); push_f32(p, 0);
    push_f32(p, 1); push_f32(p, 1); push_f32(p, 1);
    push_le32(p, 0);       // children
    push_pptr(p, 0, 0);    // father
    return p;
}

std::vector<uint8_t> make_text_asset(const std::string& name, const std::string& body) {
    std::vector<uint8_t> p;
    push_unity_str(p, name);
    push_unity_str(p, body);
    return p;
}

std::vector<uint8_t> make_monoscript(const std::string& cls, const std::string& ns, const std::string& asm_name) {
    std::vector<uint8_t> p;
    push_unity_str(p, cls);
    push_le32(p, 0);
    push_unity_str(p, cls);
    push_unity_str(p, ns);
    push_unity_str(p, asm_name);
    return p;
}

std::vector<uint8_t> make_test_mb(int64_t go_id, int32_t script_fid, int64_t script_pid) {
    std::vector<uint8_t> p;
    // MonoBehaviour header
    push_pptr(p, 0, go_id);
    p.push_back(1);
    align4(p);
    push_pptr(p, script_fid, script_pid);
    push_unity_str(p, "");
    // Managed fields of Game.TestBehaviour:
    push_pptr(p, 0, 200);       // direct_fwd -> GameObject "ForwardGO" (stored AFTER this MB in byte_start!)
    push_pptr(p, 0, 100);       // direct_bwd -> GameObject "BackwardGO" (stored BEFORE this MB in byte_start!)
    push_pptr(p, 1, 500);       // cross_file -> TextAsset "SharedDoc" in sharedassets0.assets
    push_pptr(p, 0, 0);         // null_ref -> null
    push_pptr(p, 0, 999999);    // missing_ref -> missing path_id
    push_pptr(p, 0, 200);       // mismatch_ref (expects TextAsset, points to GameObject -> must be left null!)
    // nested_struct: int tag + PPtr<GameObject> ref
    push_le32(p, 77);
    push_pptr(p, 0, 300);       // GameObject "StructTargetGO"
    // nested_class: PPtr<GameObject> ref + int tag
    push_pptr(p, 0, 200);       // GameObject "ForwardGO"
    push_le32(p, 88);
    // ref_array: GameObject[2] -> {ForwardGO (200), StructTargetGO (300)}
    push_le32(p, 2);
    push_pptr(p, 0, 200);
    push_pptr(p, 0, 300);
    // struct_array: SubStruct[1] -> {{99, ForwardGO (200)}}
    push_le32(p, 1);
    push_le32(p, 99);
    push_pptr(p, 0, 200);
    // ref_list: List<GameObject>[2] -> {BackwardGO (100), StructTargetGO (300)}
    push_le32(p, 2);
    push_pptr(p, 0, 100);
    push_pptr(p, 0, 300);
    // aliased_list_a (allocates arrA with deferred ForwardGO 200), then aliased_list_b replaces
    // the shared List._items with arrB (StructTargetGO 300), leaving arrA unreachable except via
    // SceneDeferState's strong holder GC handle (B1).
    push_le32(p, 1);
    push_pptr(p, 0, 200);
    push_le32(p, 1);
    push_pptr(p, 0, 300);
    // alias_null_a (deferred ForwardGO 200) overwritten by alias_null_b (null -> must win!) (H1).
    push_pptr(p, 0, 200);
    push_le32(p, 101);
    push_pptr(p, 0, 0);
    push_le32(p, 102);
    // alias_immed_a (deferred ForwardGO 200) overwritten by alias_immed_b (immediate BackwardGO 100 -> must win!) (H1).
    push_pptr(p, 0, 200);
    push_le32(p, 201);
    push_pptr(p, 0, 100);
    push_le32(p, 202);
    // alias_order_a (deferred StructTargetGO 300, higher byte_start) overwritten by
    // alias_order_b (deferred ForwardGO 200, lower byte_start -> last write must win!) (H1).
    push_pptr(p, 0, 300);
    push_le32(p, 301);
    push_pptr(p, 0, 200);
    push_le32(p, 302);
    // ext_so: external ScriptableObject in sharedassets0.assets (pid 600) (H3).
    push_pptr(p, 1, 600);
    // outer_broken_so: external ScriptableObject in sharedassets0.assets (pid 620) whose container
    // fails after caching InnerKeptSO (pid 630) (v3 High #2).
    push_pptr(p, 1, 620);
    return p;
}

std::vector<uint8_t> make_playable_director(int64_t go_id, int32_t asset_fid, int64_t asset_pid) {
    std::vector<uint8_t> p;
    push_pptr(p, 0, go_id);
    p.push_back(1);
    align4(p);
    push_pptr(p, asset_fid, asset_pid);  // m_PlayableAsset (eagerly loaded in Pass 1!)
    push_le32(p, 0);                     // m_SceneBindings size = 0
    return p;
}

std::vector<uint8_t> make_ext_so(int32_t script_fid, int64_t script_pid, const char* name, int32_t magic) {
    std::vector<uint8_t> p;
    push_pptr(p, 0, 0);  // no GameObject (ScriptableObject)
    p.push_back(1);
    align4(p);
    push_pptr(p, script_fid, script_pid);
    push_unity_str(p, name);
    push_le32(p, uint32_t(magic));
    return p;
}

// External ScriptableObject whose ExtSO[2] array loads and caches InnerKeptSO (pid 630) on element 0,
// then truncates on element 1 so read_elements() fails and calls rollback_deferred_scene() (v3 High #2).
std::vector<uint8_t> make_outer_broken_so(int32_t script_fid, int64_t script_pid, int64_t inner_pid) {
    std::vector<uint8_t> p;
    push_pptr(p, 0, 0);
    p.push_back(1);
    align4(p);
    push_pptr(p, script_fid, script_pid);
    push_unity_str(p, "OuterBrokenSO");
    push_le32(p, 2);             // ExtSO[2]
    push_pptr(p, 0, inner_pid);  // elem[0] -> loads & caches InnerKeptSO (same sharedassets0 file!)
    push_le32(p, 0);             // elem[1] truncated mid-PPtr!
    return p;
}

// Truncated SubClass[2]: element 0 is valid (PPtr ForwardGO 200 + tag 777, queuing BOTH a deferred
// ObjectRef AND a nested OnAfterDeserialize callback), element 1 is cut short so read_elements fails
// and must roll back BOTH the deferred ObjectRef AND the nested OnAfterDeserialize callback (H3 + B1).
std::vector<uint8_t> make_broken_mb(int64_t go_id, int32_t script_fid, int64_t script_pid) {
    std::vector<uint8_t> p;
    push_pptr(p, 0, go_id);
    p.push_back(1);
    align4(p);
    push_pptr(p, script_fid, script_pid);
    push_unity_str(p, "");
    push_le32(p, 2);       // SubClass[2]
    push_pptr(p, 0, 200);  // elem[0].ref -> deferred ForwardGO
    push_le32(p, 777);     // elem[0].tag -> sentinel for broken_sub_calls
    push_le32(p, 0);       // elem[1] truncated mid-PPtr!
    return p;
}

void write_file(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

}  // namespace

RADICAL_TEST_MAIN() {
    setup_mock_il2cpp();

    const fs::path root = fs::temp_directory_path() / "radical_deferred_object_ref_test";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path data_dir = root / "Data";
    const fs::path schema_dir = root / "Schemas";

    write_file(schema_dir / "6000.3.23f1.bin", build_schema());

    // globalgamemanagers with BuildSettings pointing to Assets/TestScene.unity (level0).
    std::vector<uint8_t> bs_payload;
    push_le32(bs_payload, 1);
    push_unity_str(bs_payload, "Assets/TestScene.unity");
    write_file(data_dir / "globalgamemanagers", build_serialized_file({{1, 141, bs_payload}}, {0}));

    // sharedassets0.assets: MonoScripts (10=TestBehaviour, 11=ExtSO, 12=BrokenBehaviour, 13=OuterBrokenSO),
    // TextAsset "SharedDoc" (500), Pass 1c ExtSO (600), Pass 1 eager PlayableDirector asset Pass1ExtSO (610),
    // OuterBrokenSO (620), and InnerKeptSO (630).
    std::vector<ObjSpec> shared_objs = {
        {10, 115, make_monoscript("TestBehaviour", "Game", "Game.dll")},
        {11, 115, make_monoscript("ExtSO", "Game", "Game.dll")},
        {12, 115, make_monoscript("BrokenBehaviour", "Game", "Game.dll")},
        {13, 115, make_monoscript("OuterBrokenSO", "Game", "Game.dll")},
        {500, 49, make_text_asset("SharedDoc", "hello-from-shared")},
        {600, 114, make_ext_so(0, 11, "SharedExtSO", 12345)},
        {610, 114, make_ext_so(0, 11, "Pass1ExtSO", 54321)},
        {620, 114, make_outer_broken_so(0, 13, 630)},
        {630, 114, make_ext_so(0, 11, "InnerKeptSO", 99999)},
    };
    write_file(data_dir / "sharedassets0.assets", build_serialized_file(shared_objs, {0, 1, 2, 3, 4, 5, 6, 7, 8}));

    // level0: put PlayableDirector (145, eager Pass 1 external SO load!), TestBehaviour (150), and
    // BrokenBehaviour (160) BEFORE ForwardGO (200) and StructTargetGO (300)!
    std::vector<ObjSpec> level_objs = {
        {100, 1, make_go("BackwardGO", {101})},
        {101, 4, make_tf(100)},
        {140, 1, make_go("HostGO", {141, 145, 150, 160})},
        {141, 4, make_tf(140)},
        {145, 320, make_playable_director(140, 1, 610)},
        {150, 114, make_test_mb(140, 1, 10)},
        {160, 114, make_broken_mb(140, 1, 12)},
        {200, 1, make_go("ForwardGO", {201})},
        {201, 4, make_tf(200)},
        {300, 1, make_go("StructTargetGO", {301})},
        {301, 4, make_tf(300)},
    };
    write_file(data_dir / "level0",
               build_serialized_file(level_objs, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}, {"sharedassets0.assets"}));

    expect(assets::open(data_dir.string(), schema_dir.string()), "assets::open succeeded on synthetic scene");

    // 0. Production gc::SceneLoadPauseScope direct tests (v3 Medium #3):
    //    (a) unset RADICAL_GC_PAUSE_SCENE_LOAD defaults to OFF (0 disable/enable calls).
    //    (b) opt-in RADICAL_GC_PAUSE_SCENE_LOAD=1 nested explicit inner.release() ends the shared
    //        pause immediately so inner callbacks never run with GC disabled, and destructors stay balanced.
    {
        set_env_var("RADICAL_GC_PAUSE_SCENE_LOAD", nullptr);
        const int d0 = g_gc_disable_calls, e0 = g_gc_enable_calls;
        {
            gc::SceneLoadPauseScope s;
            expect(!s.paused() && g_gc_disable_calls == d0 && g_gc_enable_calls == e0 && g_gc_disabled_depth == 0,
                   "M3: unset RADICAL_GC_PAUSE_SCENE_LOAD defaults to off");
        }
        set_env_var("RADICAL_GC_PAUSE_SCENE_LOAD", "1");
        {
            gc::SceneLoadPauseScope outer;
            expect(outer.paused() && g_gc_disable_calls == d0 + 1 && g_gc_enable_calls == e0 &&
                       g_gc_disabled_depth == 1,
                   "M3: opt-in outer SceneLoadPauseScope pauses GC once");
            {
                gc::SceneLoadPauseScope inner;
                expect(inner.paused() && g_gc_disable_calls == d0 + 1 && g_gc_enable_calls == e0 &&
                           g_gc_disabled_depth == 1,
                       "M3: nested SceneLoadPauseScope shares pause without double-disable");
                inner.release();
                expect(!inner.paused() && !outer.paused() && g_gc_enable_calls == e0 + 1 && g_gc_disabled_depth == 0,
                       "M3: nested SceneLoadPauseScope::release() re-enables shared GC immediately");
                inner.release();  // idempotent
                expect(g_gc_enable_calls == e0 + 1 && g_gc_disabled_depth == 0,
                       "M3: duplicate nested release() is idempotent");
            }
            expect(!outer.paused() && g_gc_enable_calls == e0 + 1 && g_gc_disabled_depth == 0,
                   "M3: inner destructor after release() does not double-enable");
        }
        expect(g_gc_disable_calls == d0 + 1 && g_gc_enable_calls == e0 + 1 && g_gc_disabled_depth == 0,
               "M3: outer destructor after nested release() stays 1:1 balanced");
    }

    auto run_load = [&](bool defer_refs, const char* gc_pause_env, bool expect_gc_pause, const char* tag) {
        set_env_var("RADICAL_DEFER_OBJECT_REFS", defer_refs ? "1" : "0");
        set_env_var("RADICAL_GC_PAUSE_SCENE_LOAD", gc_pause_env);
        g_obs = CallbackObservation{};
        g_active_top_mb = nullptr;
        g_replaced_list_backing = nullptr;
        g_replaced_backing_was_rooted_on_write = false;
        g_peak_temp_handles = 0;
        const int dis_before = g_gc_disable_calls;
        const int ena_before = g_gc_enable_calls;
        expect(temp_handle_count() == 0, (std::string(tag) + ": 0 temporary GC handles before load_scene").c_str());

        assets::LoadedScene scene;
        const bool ok = assets::load_scene(0, scene);
        expect(ok, (std::string(tag) + ": load_scene(0) succeeded").c_str());
        if (expect_gc_pause) {
            expect(g_gc_disable_calls == dis_before + 1 && g_gc_enable_calls == ena_before + 1 &&
                       g_gc_disabled_depth == 0,
                   (std::string(tag) + ": opt-in SceneLoadPauseScope balanced disable/enable on load_scene").c_str());
        } else {
            expect(g_gc_disable_calls == dis_before && g_gc_enable_calls == ena_before && g_gc_disabled_depth == 0,
                   (std::string(tag) + ": default (opt-in off) performs zero GC disable/enable calls").c_str());
        }
        expect(g_obs.top_saw_gc_enabled,
               (std::string(tag) + ": GC is re-enabled BEFORE OnAfterDeserialize runs").c_str());
        expect(g_obs.broken_sub_calls == 0,
               (std::string(tag) + ": truncated SubClass[] rolled back nested OnAfterDeserialize callback").c_str());
        expect(g_obs.sub_calls >= 1 && g_obs.sub_saw_ref_non_null,
               (std::string(tag) + ": nested SubClass.OnAfterDeserialize saw non-null ObjectRef").c_str());
        expect(g_obs.top_calls == 1 && g_obs.top_saw_all_non_null,
               (std::string(tag) + ": top-level TestBehaviour.OnAfterDeserialize saw all ObjectRefs resolved").c_str());
        expect(g_obs.top_direct_fwd && g_obs.top_direct_fwd->name == "ForwardGO",
               (std::string(tag) + ": direct_fwd resolved to ForwardGO").c_str());
        expect(g_obs.top_direct_bwd && g_obs.top_direct_bwd->name == "BackwardGO",
               (std::string(tag) + ": direct_bwd resolved to BackwardGO").c_str());
        expect(g_obs.top_cross_file && g_obs.top_cross_file->name == "SharedDoc",
               (std::string(tag) + ": cross_file resolved to SharedDoc from sharedassets0").c_str());
        expect(g_obs.top_struct_ref && g_obs.top_struct_ref->name == "StructTargetGO",
               (std::string(tag) + ": nested_struct.ref resolved to StructTargetGO").c_str());
        expect(g_obs.top_class_ref && g_obs.top_class_ref->name == "ForwardGO",
               (std::string(tag) + ": nested_class.ref resolved to ForwardGO").c_str());
        expect(g_obs.top_arr0 && g_obs.top_arr0->name == "ForwardGO" && g_obs.top_arr1 &&
                   g_obs.top_arr1->name == "StructTargetGO",
               (std::string(tag) + ": ref_array elements resolved").c_str());
        expect(g_obs.top_sarr0 && g_obs.top_sarr0->name == "ForwardGO",
               (std::string(tag) + ": struct_array[0].ref resolved").c_str());
        expect(g_obs.top_list0 && g_obs.top_list0->name == "BackwardGO" && g_obs.top_list1 &&
                   g_obs.top_list1->name == "StructTargetGO",
               (std::string(tag) + ": List<GameObject> elements resolved").c_str());
        expect(g_obs.top_aliased_list0 && g_obs.top_aliased_list0->name == "StructTargetGO",
               (std::string(tag) + ": aliased List<GameObject> kept last backing array (StructTargetGO)").c_str());
        expect(g_obs.top_alias_null_ref == nullptr,
               (std::string(tag) + ": aliased deferred then null preserves last-write-wins (null)").c_str());
        expect(g_obs.top_alias_immed_ref && g_obs.top_alias_immed_ref->name == "BackwardGO",
               (std::string(tag) + ": aliased deferred then immediate preserves last-write-wins (BackwardGO)").c_str());
        expect(g_obs.top_alias_order_ref && g_obs.top_alias_order_ref->name == "ForwardGO",
               (std::string(tag) + ": aliased deferred inverted byte_start preserves last-write-wins (ForwardGO)").c_str());
        expect(g_obs.top_null_was_null && g_obs.top_missing_was_null && g_obs.top_mismatch_was_null,
               (std::string(tag) + ": null, missing, and type-mismatched PPtrs left null").c_str());
        if (defer_refs) {
            expect(g_replaced_backing_was_rooted_on_write,
                   (std::string(tag) + ": replaced aliased List backing array stayed strongly GC-rooted during Pass 1c").c_str());
            expect(g_replaced_list_backing && g_rooted_counts.find(g_replaced_list_backing) == g_rooted_counts.end(),
                   (std::string(tag) + ": replaced aliased List backing array strong GC handle freed after Pass 1c").c_str());
            expect(g_peak_temp_handles > 0,
                   (std::string(tag) + ": temporary holder/callback GC handles were allocated during deferred load").c_str());
        }
        expect(temp_handle_count() == 0,
               (std::string(tag) + ": exact 0 temporary GC handles remain after load_scene / rollback").c_str());
        return scene;
    };

    // 1. First load: deferred ObjectRefs + opt-in GC pause (exercises Pass 1 eager PlayableDirector SO,
    //    Pass 1c deferred ExtSO, AND Pass 1c OuterBrokenSO rollback keeping InnerKeptSO callbacks!).
    assets::LoadedScene s_defer = run_load(true, "1", true, "deferred+gc-pause");
    const CallbackObservation obs_defer = g_obs;
    expect(obs_defer.ext_so_after_deserialize_calls == 1 && obs_defer.ext_so_on_enable_calls == 1 &&
               obs_defer.ext_so_saw_scene_refs_ready && obs_defer.ext_so_saw_gc_enabled,
           "H3+B2: Pass 1c external ScriptableObject OnAfterDeserialize & OnEnable ran AFTER Pass 1c with scene refs ready and GC enabled");
    expect(obs_defer.pass1_so_after_deserialize_calls == 1 && obs_defer.pass1_so_on_enable_calls == 1 &&
               obs_defer.pass1_so_saw_scene_refs_ready && obs_defer.pass1_so_saw_gc_enabled,
           "v3 H1: Pass 1 eager PlayableDirector external ScriptableObject callbacks deferred until Pass 1d with scene refs ready and GC enabled");
    expect(obs_defer.inner_kept_so_after_deserialize_calls == 1 && obs_defer.inner_kept_so_on_enable_calls == 1 &&
               obs_defer.inner_kept_so_saw_scene_refs_ready && obs_defer.inner_kept_so_saw_gc_enabled,
           "v3 H2: Pass 1c failed container rollback preserved independently cached persistent InnerKeptSO callbacks");

    // 2. Verify M1: preload_pinned cache hit on find_loaded() clears preload_pinned via first_use::note_used().
    Object* shared_doc = obs_defer.top_cross_file;
    expect(shared_doc != nullptr, "M1 setup: SharedDoc loaded");
    if (shared_doc) shared_doc->preload_pinned = true;

    // 3. Second load: deferred ObjectRefs with UNSET RADICAL_GC_PAUSE_SCENE_LOAD (default OFF) & M1 cache hit.
    assets::LoadedScene s_defer_default = run_load(true, nullptr, false, "deferred+unset-gc");
    expect(shared_doc && !shared_doc->preload_pinned,
           "M1: find_loaded() cache-hit shortcut cleared preload_pinned via first_use::note_used()");

    // 4. Third load: immediate (RADICAL_DEFER_OBJECT_REFS=0) baseline and exact semantic parity check.
    assets::LoadedScene s_immed = run_load(false, "0", false, "immediate");
    const CallbackObservation obs_immed = g_obs;

    expect(s_defer.game_objects.size() == s_immed.game_objects.size() && s_defer.scripts.size() == s_immed.scripts.size(),
           "parity: GameObject and script counts match between deferred and immediate loads");
    expect(obs_defer.top_direct_fwd->name == obs_immed.top_direct_fwd->name &&
               obs_defer.top_direct_bwd->name == obs_immed.top_direct_bwd->name &&
               obs_defer.top_cross_file == obs_immed.top_cross_file &&  // persistent cross-file asset shared
               obs_defer.top_direct_fwd != obs_immed.top_direct_fwd &&  // distinct SceneLoadScope scene copies
               obs_defer.top_alias_null_ref == obs_immed.top_alias_null_ref &&
               obs_defer.top_alias_immed_ref->name == obs_immed.top_alias_immed_ref->name &&
               obs_defer.top_alias_order_ref->name == obs_immed.top_alias_order_ref->name,
           "parity: deferred and immediate loads resolve identical names, aliased last-writes, and scene isolation");

    // 5. Error return (missing scene index) leaves GC pause balanced even with opt-in enabled.
    {
        set_env_var("RADICAL_GC_PAUSE_SCENE_LOAD", "1");
        assets::LoadedScene bad;
        const int dis_before = g_gc_disable_calls;
        const int ena_before = g_gc_enable_calls;
        expect(!assets::load_scene(99, bad), "missing scene 99 returns false");
        expect(g_gc_disable_calls == dis_before && g_gc_enable_calls == ena_before && g_gc_disabled_depth == 0,
               "missing scene 99 leaves GC pause balanced");
    }

    (void)s_defer_default;

    fs::remove_all(root, ec);
    std::printf("deferred_object_ref: %d failures\n", g_failures);
    return g_failures ? 1 : 0;
}

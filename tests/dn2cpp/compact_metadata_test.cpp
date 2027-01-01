// Unit tests for compact Il2CppClass lazy field/method storage and dn2cpp bridge C-heap accounting
// (runtime/dn2cpp/dn2cpp_radical.cpp):
// 1. Il2CppClass stays compact (64 B on 32-bit / 120 B on 64-bit, no embedded std::vector).
// 2. Lazy FieldInfo[] and MethodInfo[] allocation, iteration, lookup (including inheritance and
//    argc == -1 wildcard), 0-member classes, and dynamic classes (desc == nullptr).
// 3. corlib->classes shrinks excess capacity after Pass-2 built-in registration.
// 4. radical_dn2cpp_bridge_memory_stats reports consistent per-category bytes and blocks before
//    and after lazy member loading and icall registration.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <gc.h>

#define DN2CPP_GC_NO_INLINE_WRITE_BARRIER 1
#include "dn2cpp.h"

DN2CPP_RT_EXPORT void dn2cpp_set_diag_sink(void (*sink)(int32_t level, const char* line));
void dn2cpp_gc_publish_pending_finalizers();

#include "dn2cpp_radical.cpp"

// Minimal dn2cpp runtime stubs required by dn2cpp_radical.cpp.
const Dn2CppTypeInfo dn2cpp_object_type = {"System.Object"};
Dn2CppTypeInfo dn2cpp_string_type = {"System.String"};
const Dn2CppTypeInfo dn2cpp_exception_type = {"System.Exception"};
const Dn2CppTypeInfo dn2cpp_valuetype_type = {"System.ValueType"};
const Dn2CppTypeInfo dn2cpp_array_type = {"System.Array"};
const Dn2CppTypeInfo dn2cpp_delegate_type = {"System.Delegate"};
const Dn2CppTypeInfo dn2cpp_type_type = {"System.Type"};
static Dn2CppTypeInfo make_vt_ti(const char* name) {
    Dn2CppTypeInfo ti{};
    ti.name = name;
    ti.flags = DN2CPP_TF_VALUETYPE;
    return ti;
}
const Dn2CppTypeInfo dn2cpp_bool_type = make_vt_ti("System.Boolean");
const Dn2CppTypeInfo dn2cpp_sbyte_type = make_vt_ti("System.SByte");
const Dn2CppTypeInfo dn2cpp_byte_type = make_vt_ti("System.Byte");
const Dn2CppTypeInfo dn2cpp_int16_type = make_vt_ti("System.Int16");
const Dn2CppTypeInfo dn2cpp_uint16_type = make_vt_ti("System.UInt16");
const Dn2CppTypeInfo dn2cpp_char_type = make_vt_ti("System.Char");
const Dn2CppTypeInfo dn2cpp_int32_type = make_vt_ti("System.Int32");
const Dn2CppTypeInfo dn2cpp_uint32_type = make_vt_ti("System.UInt32");
const Dn2CppTypeInfo dn2cpp_int64_type = make_vt_ti("System.Int64");
const Dn2CppTypeInfo dn2cpp_uint64_type = make_vt_ti("System.UInt64");
const Dn2CppTypeInfo dn2cpp_single_type = make_vt_ti("System.Single");
const Dn2CppTypeInfo dn2cpp_double_type = make_vt_ti("System.Double");
const Dn2CppTypeInfo dn2cpp_intptr_type = make_vt_ti("System.IntPtr");
const Dn2CppTypeInfo dn2cpp_uintptr_type = make_vt_ti("System.UIntPtr");
const Dn2CppTypeInfo dn2cpp_void_type = {"System.Void"};
const Dn2CppTypeInfo dn2cpp_array_ref_type = {"System.Object[]"};

void dn2cpp_diag_printf(const char*, ...) {}
Dn2CppString* dn2cpp_exception_stacktrace(Dn2CppObject*) { return nullptr; }
void dn2cpp_threadstatic_release() {}
void dn2cpp_sync_ctx_release() {}
void dn2cpp_gc_init() { GC_INIT(); }
void dn2cpp_gc_collect() { GC_gcollect(); }
void dn2cpp_gc_set_incremental_default(int) {}
void dn2cpp_gc_set_incremental_startup_override(int) {}
void dn2cpp_set_diag_sink(void (*)(int32_t, const char*)) {}
void dn2cpp_gc_publish_pending_finalizers() {}
void dn2cpp_register_finalizer(Dn2CppObject*) {}
void dn2cpp_gc_write_barrier(void*) {}
int64_t dn2cpp_gc_heap_size_bytes() { return 0; }
int64_t dn2cpp_gc_free_bytes() { return 0; }

void* dn2cpp_alloc(size_t size) { return GC_MALLOC(size ? size : 1); }

Dn2CppObject* dn2cpp_box_by_handle(const Dn2CppTypeInfo* ti, const void* data) {
    const size_t sz = ti && ti->instanceSize > 0 ? static_cast<size_t>(ti->instanceSize) : 0;
    auto* box = static_cast<Dn2CppObject*>(dn2cpp_alloc(sizeof(Dn2CppObject) + sz));
    box->type = ti;
    if (data && sz > 0) std::memcpy(reinterpret_cast<uint8_t*>(box) + sizeof(Dn2CppObject), data, sz);
    return box;
}

Dn2CppString* dn2cpp_string_from_chars(const char16_t* chars, int32_t len) {
    auto* s = static_cast<Dn2CppString*>(dn2cpp_alloc(sizeof(Dn2CppString)));
    auto* buf = static_cast<char16_t*>(dn2cpp_alloc(size_t(len + 1) * sizeof(char16_t)));
    s->type = &dn2cpp_string_type;
    s->length = static_cast<Dn2CppLength>(len);
    if (chars && len > 0) std::memcpy(buf, chars, size_t(len) * sizeof(char16_t));
    buf[len] = 0;
    s->chars = buf;
    return s;
}

Dn2CppString* dn2cpp_string_literal(const char16_t* chars, int32_t len) {
    if (len == 0) {
        static Dn2CppString empty_lit{&dn2cpp_string_type, static_cast<Dn2CppLength>(0), u""};
        return &empty_lit;
    }
    return dn2cpp_string_from_chars(chars, len);
}

int32_t dn2cpp_prim_code(const Dn2CppTypeInfo*) { return -1; }
int32_t dn2cpp_prim_storage_width(int32_t) { return 0; }
Dn2CppArrayRef* dn2cpp_newarr_ref_t(int32_t, const Dn2CppTypeInfo*) { return nullptr; }
Dn2CppArrayI4* dn2cpp_newarr_i4_t(int32_t, const Dn2CppTypeInfo*) { return nullptr; }
Dn2CppArrayN* dn2cpp_newarr_n_t(int32_t, int32_t, const Dn2CppTypeInfo*) { return nullptr; }
Dn2CppArrayN* dn2cpp_newarr_n_atomic_t(int32_t, int32_t, const Dn2CppTypeInfo*) { return nullptr; }
Dn2CppObject* dn2cpp_array_create_instance(Dn2CppType*, const int32_t*, int32_t) { return nullptr; }
int32_t dn2cpp_array_length_dyn(Dn2CppObject*) { return 0; }
Dn2CppType* dn2cpp_get_type_from_handle_slow(const Dn2CppTypeInfo* ti) {
    auto* t = static_cast<Dn2CppType*>(dn2cpp_alloc(sizeof(Dn2CppType)));
    t->type = &dn2cpp_type_type;
    t->typeInfo = ti;
    return t;
}
Dn2CppArrayRef* dn2cpp_get_custom_attributes(Dn2CppObject*, Dn2CppType*, int32_t) { return nullptr; }
bool dn2cpp_is_assignable_from(const Dn2CppTypeInfo*, const Dn2CppTypeInfo*) { return false; }
Dn2CppGCHandle dn2cpp_gchandle_alloc(Dn2CppObject*, void*, int32_t) { return {}; }
void dn2cpp_gchandle_free_value(Dn2CppGCHandle) {}
Dn2CppGCHandle dn2cpp_gchandle_from_intptr(int64_t) { return {}; }
Dn2CppObject* dn2cpp_gchandle_target(Dn2CppGCHandle) { return nullptr; }
int64_t dn2cpp_gchandle_to_intptr(Dn2CppGCHandle) { return 0; }
void dn2cpp_exc_inflight_push(Dn2CppObject*) {}
void dn2cpp_exc_stamp_trace(Dn2CppObject*) {}
[[noreturn]] void dn2cpp_throw_null_reference() { std::abort(); }
[[noreturn]] void dn2cpp_throw_missing_method(const char*) { std::abort(); }
[[noreturn]] void dn2cpp_throw_entry_point_not_found(const char*) { std::abort(); }
extern "C" void dn2cpp_radical_bootstrap_generated() {}
extern "C" void* __real__Z31dn2cpp_native_library_load_namePKciii(const char*, int32_t, int32_t, int32_t) {
    return nullptr;
}
extern "C" void* dn2cpp_native_library_get_export(void*, const char*) { return nullptr; }
extern "C" void dn2cpp_radical_bf_serialize(Dn2CppObject*, Dn2CppObject*) {}
extern "C" Dn2CppObject* dn2cpp_radical_bf_deserialize(Dn2CppObject*) { return nullptr; }

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

void dummy_icall() {}
void init_runtime_cb() { dn2cpp_gc_init(); }

}  // namespace

int main() {
    static Dn2CppTypeInfo base_ti{"Test.Base"};
    static Dn2CppTypeInfo derived_ti{"Test.Derived"};
    static Dn2CppTypeInfo empty_ti{"Test.Empty"};
    derived_ti.base = &base_ti;

    static RadicalTypeDesc void_td{&dn2cpp_void_type, "System.Void", nullptr, 0x01, 0, false};
    static RadicalTypeDesc int_td{&dn2cpp_int32_type, "System.Int32", nullptr, 0x08, 0, false};
    static RadicalTypeDesc base_td{&base_ti, "Test.Base", nullptr, 0x12, 0, false};
    static RadicalTypeDesc derived_td{&derived_ti, "Test.Derived", nullptr, 0x12, 0, false};
    static RadicalTypeDesc empty_td{&empty_ti, "Test.Empty", nullptr, 0x12, 0, false};

    static const RadicalTypeDesc* one_int_params[1] = {&int_td};

    static RadicalFieldDesc base_fields[2] = {};
    base_fields[0].name = "baseA";
    base_fields[0].type = &int_td;
    base_fields[0].offset = sizeof(Dn2CppObject);
    base_fields[1].name = "baseB";
    base_fields[1].type = &int_td;
    base_fields[1].offset = sizeof(Dn2CppObject) + 4;

    static RadicalMethodDesc base_methods[2] = {};
    base_methods[0].name = "BaseZero";
    base_methods[0].return_type = &void_td;
    base_methods[0].param_count = 0;
    base_methods[0].is_instance = 1;
    base_methods[1].name = "Overloaded";
    base_methods[1].return_type = &void_td;
    base_methods[1].param_types = one_int_params;
    base_methods[1].param_count = 1;
    base_methods[1].is_instance = 1;

    static RadicalFieldDesc derived_fields[1] = {};
    derived_fields[0].name = "derivedX";
    derived_fields[0].type = &int_td;
    derived_fields[0].offset = sizeof(Dn2CppObject) + 8;

    static RadicalMethodDesc derived_methods[2] = {};
    derived_methods[0].name = "DerivedZero";
    derived_methods[0].return_type = &void_td;
    derived_methods[0].param_count = 0;
    derived_methods[0].is_instance = 1;
    derived_methods[1].name = "Overloaded";
    derived_methods[1].return_type = &void_td;
    derived_methods[1].param_count = 0;
    derived_methods[1].is_instance = 1;

    static RadicalClassDesc classes[3] = {};
    classes[0].namespaze = "Test";
    classes[0].name = "Base";
    classes[0].full_name = "Test.Base";
    classes[0].ti = &base_ti;
    classes[0].byval_type = &base_td;
    classes[0].fields = base_fields;
    classes[0].field_count = 2;
    classes[0].methods = base_methods;
    classes[0].method_count = 2;

    classes[1].namespaze = "Test";
    classes[1].name = "Derived";
    classes[1].full_name = "Test.Derived";
    classes[1].ti = &derived_ti;
    classes[1].parent_ti = &base_ti;
    classes[1].byval_type = &derived_td;
    classes[1].fields = derived_fields;
    classes[1].field_count = 1;
    classes[1].methods = derived_methods;
    classes[1].method_count = 2;

    classes[2].namespaze = "Test";
    classes[2].name = "Empty";
    classes[2].full_name = "Test.Empty";
    classes[2].ti = &empty_ti;
    classes[2].byval_type = &empty_td;

    static const RadicalClassDesc* class_ptrs[3] = {&classes[0], &classes[1], &classes[2]};
    static RadicalAssemblyDesc asms[1] = {};
    asms[0].assembly_name = "mscorlib";
    asms[0].image_name = "mscorlib.dll";
    asms[0].classes = class_ptrs;
    asms[0].class_count = 3;

    static const RadicalAssemblyDesc* asm_ptrs[1] = {&asms[0]};
    static RadicalModuleRegistration reg{};
    reg.assemblies = asm_ptrs;
    reg.assembly_count = 1;
    reg.init_runtime = &init_runtime_cb;
    dn2cpp_radical_register_module(&reg);

    expect(il2cpp_init("CompactMetadataTest") == 1, "il2cpp_init succeeded");

    // 1. Verify corlib->classes shrunk excess capacity after Pass-2 builtins were appended.
    expect(!g_images.empty() && g_images[0]->classes.size() == g_images[0]->classes.capacity(),
           "corlib->classes has no excess capacity after Pass-2 builtin registration");

    // 2. Verify memory stats before any lazy field/method queries.
    RadicalDn2CppBridgeMemoryStats st0{};
    radical_dn2cpp_bridge_memory_stats(&st0);
    expect(st0.static_class_count == 3, "static_class_count == 3");
    expect(st0.dynamic_class_count > 0, "Pass-2 builtins recorded in dynamic_class_count");
    expect(st0.static_classes_bytes > 0 && st0.static_tables_bytes > 0, "static classes & tables accounted");
    expect(st0.lazy_members_bytes == 0 && st0.loaded_field_classes == 0 && st0.loaded_method_classes == 0,
           "no lazy member allocations before queries");
    expect(st0.total_bytes == st0.static_classes_bytes + st0.static_tables_bytes + st0.lazy_members_bytes +
                                  st0.dynamic_meta_bytes + st0.icalls_bytes,
           "total_bytes equals sum of categories before queries");
    expect(st0.total_blocks > 0, "total_blocks > 0");

    const Il2CppImage* img = g_images[0];
    Il2CppClass* base_cls = il2cpp_class_from_name(img, "Test", "Base");
    Il2CppClass* derived_cls = il2cpp_class_from_name(img, "Test", "Derived");
    Il2CppClass* empty_cls = il2cpp_class_from_name(img, "Test", "Empty");
    expect(base_cls && derived_cls && empty_cls, "resolved Test.Base, Test.Derived, Test.Empty");
    expect(!base_cls->fields && !base_cls->methods && !derived_cls->fields && !derived_cls->methods,
           "compact Il2CppClass unique_ptr arrays remain null until queried");

    // 3. Empty class (0 fields, 0 methods): stays null, iteration returns nullptr immediately.
    void* iter = nullptr;
    expect(il2cpp_class_get_fields(empty_cls, &iter) == nullptr, "empty class field iteration returns nullptr");
    iter = nullptr;
    expect(il2cpp_class_get_methods(empty_cls, &iter) == nullptr, "empty class method iteration returns nullptr");
    expect(il2cpp_class_get_field_from_name(empty_cls, "x") == nullptr, "empty class field lookup returns nullptr");
    expect(il2cpp_class_get_method_from_name(empty_cls, "M", -1) == nullptr, "empty class method lookup returns nullptr");
    expect(!empty_cls->fields && !empty_cls->methods, "empty class allocates no FieldInfo[]/MethodInfo[]");

    RadicalDn2CppBridgeMemoryStats st_empty{};
    radical_dn2cpp_bridge_memory_stats(&st_empty);
    expect(st_empty.loaded_field_classes == 0 && st_empty.loaded_method_classes == 0 && st_empty.lazy_members_bytes == 0,
           "querying 0-member class records 0 lazy member bytes");

    // 4. Dynamic class (desc == nullptr): safely returns nullptr for fields/methods.
    Il2CppClass* dyn_arr = il2cpp_array_class_get(derived_cls, 1);
    expect(dyn_arr != nullptr && dyn_arr->desc == nullptr, "created dynamic array class");
    iter = nullptr;
    expect(il2cpp_class_get_fields(dyn_arr, &iter) == nullptr, "dynamic class field iteration returns nullptr");
    iter = nullptr;
    expect(il2cpp_class_get_methods(dyn_arr, &iter) == nullptr, "dynamic class method iteration returns nullptr");
    expect(il2cpp_class_get_field_from_name(dyn_arr, "derivedX") == nullptr, "dynamic class field lookup returns nullptr");
    expect(il2cpp_class_get_method_from_name(dyn_arr, "DerivedZero", 0) == nullptr,
           "dynamic class method lookup returns nullptr");

    // 5. Lazy field iteration and inherited lookup on Derived -> Base.
    iter = nullptr;
    FieldInfo* df0 = il2cpp_class_get_fields(derived_cls, &iter);
    FieldInfo* df1 = il2cpp_class_get_fields(derived_cls, &iter);
    expect(df0 != nullptr && std::strcmp(il2cpp_field_get_name(df0), "derivedX") == 0 && df1 == nullptr,
           "Derived own field iteration yields derivedX then stops");
    expect(base_cls->fields == nullptr, "iterating Derived fields did not eagerly load Base fields");

    FieldInfo* inh_f = il2cpp_class_get_field_from_name(derived_cls, "baseB");
    expect(inh_f != nullptr && std::strcmp(il2cpp_field_get_name(inh_f), "baseB") == 0 && inh_f->parent == base_cls,
           "il2cpp_class_get_field_from_name walks parent chain and loads Base fields");
    expect(il2cpp_class_get_field_from_name(derived_cls, "missingField") == nullptr,
           "missing field lookup returns nullptr");

    iter = nullptr;
    FieldInfo* bf0 = il2cpp_class_get_fields(base_cls, &iter);
    FieldInfo* bf1 = il2cpp_class_get_fields(base_cls, &iter);
    FieldInfo* bf2 = il2cpp_class_get_fields(base_cls, &iter);
    expect(bf0 && std::strcmp(il2cpp_field_get_name(bf0), "baseA") == 0 &&
               bf1 && std::strcmp(il2cpp_field_get_name(bf1), "baseB") == 0 && bf2 == nullptr,
           "Base field iteration yields baseA, baseB in exact order");

    // 6. Lazy method iteration and inherited/argc lookup on Derived -> Base.
    iter = nullptr;
    const MethodInfo* dm0 = il2cpp_class_get_methods(derived_cls, &iter);
    const MethodInfo* dm1 = il2cpp_class_get_methods(derived_cls, &iter);
    const MethodInfo* dm2 = il2cpp_class_get_methods(derived_cls, &iter);
    expect(dm0 && std::strcmp(il2cpp_method_get_name(dm0), "DerivedZero") == 0 &&
               dm1 && std::strcmp(il2cpp_method_get_name(dm1), "Overloaded") == 0 && dm2 == nullptr,
           "Derived method iteration yields DerivedZero, Overloaded in exact order");

    const MethodInfo* ov0 = il2cpp_class_get_method_from_name(derived_cls, "Overloaded", 0);
    const MethodInfo* ov1 = il2cpp_class_get_method_from_name(derived_cls, "Overloaded", 1);
    const MethodInfo* ov_any = il2cpp_class_get_method_from_name(derived_cls, "Overloaded", -1);
    const MethodInfo* inh_m = il2cpp_class_get_method_from_name(derived_cls, "BaseZero", 0);
    expect(ov0 && ov0->klass == derived_cls && il2cpp_method_get_param_count(ov0) == 0,
           "Overloaded(0) resolves on Derived");
    expect(ov1 && ov1->klass == base_cls && il2cpp_method_get_param_count(ov1) == 1,
           "Overloaded(1) walks to Base");
    expect(ov_any && ov_any->klass == derived_cls, "argc == -1 matches Derived overload first");
    expect(inh_m && inh_m->klass == base_cls, "BaseZero walks to Base");
    expect(il2cpp_class_get_method_from_name(derived_cls, "BaseZero", 2) == nullptr,
           "wrong argc returns nullptr");

    // 7. Register icalls and verify memory stats reflect lazy members + icalls accurately.
    il2cpp_add_internal_call("UnityEngine.Test::Foo(System.Int32)", &dummy_icall);
    il2cpp_add_internal_call("UnityEngine.Test::Bar()", &dummy_icall);

    RadicalDn2CppBridgeMemoryStats st1{};
    radical_dn2cpp_bridge_memory_stats(&st1);
    expect(st1.loaded_field_classes == 2 && st1.loaded_method_classes == 2,
           "memory stats reports 2 loaded field classes and 2 loaded method classes");
    expect(st1.lazy_members_bytes > 0, "lazy_members_bytes > 0 after member queries");
    expect(st1.icalls_bytes > st0.icalls_bytes, "icalls_bytes increased after icall registration");
    expect(st1.total_bytes == st1.static_classes_bytes + st1.static_tables_bytes + st1.lazy_members_bytes +
                                  st1.dynamic_meta_bytes + st1.icalls_bytes,
           "total_bytes equals sum of categories after queries");
    expect(st1.total_blocks > st0.total_blocks, "total_blocks increased after lazy member & icall allocations");

    return g_failures ? 1 : 0;
}

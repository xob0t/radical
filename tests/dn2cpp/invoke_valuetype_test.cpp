// il2cpp_runtime_invoke on value-type receivers (runtime/dn2cpp/dn2cpp_radical.cpp):
// - a small unboxed value type (1 byte) at the end of a page before a PAGE_NOACCESS guard page must not be read past
//   its size by is_boxed_as (no out-of-bounds read);
// - an unboxed struct on the stack whose first pointer-sized field happens to equal its Dn2CppTypeInfo* must not be
//   misclassified as already boxed;
// - mutations made to an unboxed value-type receiver before the method throws must still be written back to the
//   caller's storage (RAII write-back guard);
// - a genuinely GC-boxed value type (including a 1-byte struct) is recognized as boxed and mutated in place.
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include <gc.h>

#define DN2CPP_GC_NO_INLINE_WRITE_BARRIER 1
#include "dn2cpp.h"

// Declarations added by tools/dn2cpp-radical/dn2cpp-radical.patch (repeated identically so this test compiles against
// both patched and unpatched dn2cpp checkouts).
DN2CPP_RT_EXPORT void dn2cpp_set_diag_sink(void (*sink)(int32_t level, const char* line));
void dn2cpp_gc_publish_pending_finalizers();

#include "dn2cpp_radical.cpp"

// Minimal runtime stubs for the symbols dn2cpp_radical.cpp references outside il2cpp_runtime_invoke.
const Dn2CppTypeInfo dn2cpp_object_type = {};
Dn2CppTypeInfo dn2cpp_string_type = {};
const Dn2CppTypeInfo dn2cpp_exception_type = {};
const Dn2CppTypeInfo dn2cpp_valuetype_type = {};
const Dn2CppTypeInfo dn2cpp_array_type = {};
const Dn2CppTypeInfo dn2cpp_delegate_type = {};
const Dn2CppTypeInfo dn2cpp_type_type = {};
static Dn2CppTypeInfo make_vt_ti() {
    Dn2CppTypeInfo ti{};
    ti.flags = DN2CPP_TF_VALUETYPE;
    return ti;
}
const Dn2CppTypeInfo dn2cpp_bool_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_sbyte_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_byte_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_int16_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_uint16_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_char_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_int32_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_uint32_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_int64_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_uint64_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_single_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_double_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_intptr_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_uintptr_type = make_vt_ti();
const Dn2CppTypeInfo dn2cpp_void_type = {};
const Dn2CppTypeInfo dn2cpp_array_ref_type = {};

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

// Record barriers on empty slots since the last managed allocation. An allocation can
// advance the collector, so a barrier before boxing or building a message is too early.
static std::vector<void*> barriers;
void dn2cpp_gc_write_barrier(void* slot) {
    void* base = GC_base(slot);
    if (!base) return;  // upstream dn2cpp_gc_write_barrier_if_heap delegates non-heap addresses here
    const size_t remaining = GC_size(base) - (reinterpret_cast<uintptr_t>(slot) - reinterpret_cast<uintptr_t>(base));
    uintptr_t old = 0;
    std::memcpy(&old, slot, std::min(remaining, sizeof(old)));
    if (!old) barriers.push_back(slot);
}
static bool dirtied_before(void* slot) {
    return std::find(barriers.begin(), barriers.end(), slot) != barriers.end();
}
int64_t dn2cpp_gc_heap_size_bytes() { return 0; }
int64_t dn2cpp_gc_free_bytes() { return 0; }

void* dn2cpp_alloc(size_t size) {
    barriers.clear();
    return GC_MALLOC(size ? size : 1);
}

Dn2CppObject* dn2cpp_box_by_handle(const Dn2CppTypeInfo* ti, const void* data) {
    const size_t sz = ti && ti->instanceSize > 0 ? static_cast<size_t>(ti->instanceSize) : 0;
    auto* box = static_cast<Dn2CppObject*>(dn2cpp_alloc(sizeof(Dn2CppObject) + sz));
    box->type = ti;
    if (data && sz > 0) std::memcpy(reinterpret_cast<uint8_t*>(box) + sizeof(Dn2CppObject), data, sz);
    return box;
}

int g_string_from_chars_calls = 0;

Dn2CppString* dn2cpp_string_from_chars(const char16_t* chars, int32_t len) {
    g_string_from_chars_calls++;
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

int g_arr_create_calls = 0;
int g_newarr_ref_calls = 0;
int g_newarr_i4_calls = 0;
int g_newarr_n_calls = 0;
int g_newarr_n_atomic_calls = 0;
int32_t g_last_newarr_elem_size = 0;
const Dn2CppTypeInfo* g_next_arr_ti = nullptr;

int32_t dn2cpp_prim_code(const Dn2CppTypeInfo* ti) {
    if (ti == &dn2cpp_int32_type) return 8;
    if (ti == &dn2cpp_uint32_type) return 9;
    if (ti == &dn2cpp_byte_type) return 5;
    if (ti == &dn2cpp_single_type) return 12;
    return -1;
}

int32_t dn2cpp_prim_storage_width(int32_t code) {
    switch (code) {
        case 5: return 1;
        case 8:
        case 9:
        case 12: return 4;
        default: return 0;
    }
}

Dn2CppArrayRef* dn2cpp_newarr_ref_t(int32_t len, const Dn2CppTypeInfo* ti) {
    g_newarr_ref_calls++;
    auto* a = static_cast<Dn2CppArrayRef*>(dn2cpp_alloc(sizeof(Dn2CppArrayRef)));
    a->type = ti;
    a->length = static_cast<Dn2CppLength>(len);
    return a;
}

Dn2CppArrayI4* dn2cpp_newarr_i4_t(int32_t len, const Dn2CppTypeInfo* ti) {
    g_newarr_i4_calls++;
    auto* a = static_cast<Dn2CppArrayI4*>(dn2cpp_alloc(sizeof(Dn2CppArrayI4)));
    a->type = ti;
    a->length = static_cast<Dn2CppLength>(len);
    return a;
}

Dn2CppArrayN* dn2cpp_newarr_n_t(int32_t len, int32_t elem_size, const Dn2CppTypeInfo* ti) {
    g_newarr_n_calls++;
    g_last_newarr_elem_size = elem_size;
    auto* a = static_cast<Dn2CppArrayN*>(dn2cpp_alloc(sizeof(Dn2CppArrayN)));
    a->type = ti;
    a->length = static_cast<Dn2CppLength>(len);
    a->elemSize = elem_size;
    return a;
}

Dn2CppArrayN* dn2cpp_newarr_n_atomic_t(int32_t len, int32_t elem_size, const Dn2CppTypeInfo* ti) {
    g_newarr_n_atomic_calls++;
    g_last_newarr_elem_size = elem_size;
    auto* a = static_cast<Dn2CppArrayN*>(dn2cpp_alloc(sizeof(Dn2CppArrayN)));
    a->type = ti;
    a->length = static_cast<Dn2CppLength>(len);
    a->elemSize = elem_size;
    return a;
}

Dn2CppObject* dn2cpp_array_create_instance(Dn2CppType* t, const int32_t* lengths, int32_t rank) {
    g_arr_create_calls++;
    if (!t || !lengths || rank != 1 || lengths[0] < 0) return nullptr;
    auto* a = static_cast<Dn2CppArrayRef*>(dn2cpp_alloc(sizeof(Dn2CppArrayRef)));
    a->type = g_next_arr_ti;
    a->length = static_cast<Dn2CppLength>(lengths[0]);
    return reinterpret_cast<Dn2CppObject*>(a);
}
int32_t dn2cpp_array_length_dyn(Dn2CppObject* o) {
    return o ? reinterpret_cast<Dn2CppArray*>(o)->length : 0;
}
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
static std::string g_last_missing_method;
[[noreturn]] void dn2cpp_throw_null_reference() { std::abort(); }
[[noreturn]] void dn2cpp_throw_missing_method(const char* msg) {
    g_last_missing_method = msg ? msg : "";
    static Dn2CppObject missing_ex{&dn2cpp_exception_type};
    throw Dn2CppException{&missing_ex};
}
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

// 1-byte value type: increments its byte value.
Dn2CppObject* inv_byte_inc(Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) {
    uint8_t* p = reinterpret_cast<uint8_t*>(self) + sizeof(Dn2CppObject);
    *p = uint8_t(*p + 7);
    return nullptr;
}

// 16-byte value type { uintptr_t tag; int32_t value; int32_t pad; }: verifies tag and bumps value.
struct ConfusableStruct {
    uintptr_t tag;
    int32_t value;
    int32_t pad;
};
uintptr_t g_seen_tag = 0;

Dn2CppObject* inv_confusable_bump(Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) {
    auto* s = reinterpret_cast<ConfusableStruct*>(reinterpret_cast<uint8_t*>(self) + sizeof(Dn2CppObject));
    g_seen_tag = s->tag;
    s->value += 5;
    return nullptr;
}

// 4-byte value type: mutates its field to 99 and throws Dn2CppException.
Dn2CppObject* inv_mutate_and_throw(Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) {
    auto* v = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(self) + sizeof(Dn2CppObject));
    *v = 99;
    auto* ex = static_cast<Dn2CppExceptionObject*>(dn2cpp_alloc(sizeof(Dn2CppExceptionObject)));
    ex->type = &dn2cpp_exception_type;
    Dn2CppException e{};
    e.obj = reinterpret_cast<Dn2CppObject*>(ex);
    throw e;
}

void test_bridge_barriers() {
    // An unboxed receiver inside a larger allocation. Its references span several GC blocks.
    struct Large {
        void* first;
        char padding[8192];
        void* last;
    };
    auto mutate = [](Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) -> Dn2CppObject* {
        auto* data = reinterpret_cast<Large*>(self + 1);
        data->first = data->last = dn2cpp_alloc(32);
        return nullptr;
    };
    Dn2CppTypeInfo ti = make_vt_ti();
    ti.instanceSize = sizeof(Large);
    Il2CppClass cls{};
    cls.ti = &ti;
    RadicalMethodDesc md{};
    md.is_instance = 1;
    md.invoker = reinterpret_cast<void*>(+mutate);
    MethodInfo method{&md, &cls};
    auto* holder = static_cast<Dn2CppObject*>(dn2cpp_alloc(sizeof(Dn2CppObject) + sizeof(Large)));
    auto* interior = reinterpret_cast<Large*>(holder + 1);
    Il2CppException* exc = nullptr;
    il2cpp_runtime_invoke(&method, interior, nullptr, &exc);
    expect(!exc && interior->first && interior->last == interior->first && dirtied_before(interior),
           "multi-page receiver write-back dirties its heap destination before copying");
    Large local{};
    il2cpp_runtime_invoke(&method, &local, nullptr, &exc);
    expect(!exc && local.last && barriers.empty(), "stack receiver needs no heap barrier");

    auto check_args = [](Dn2CppObject*, Dn2CppObject** args, const Dn2CppTypeInfo*) -> Dn2CppObject* {
        if (GC_base(args)) {
            expect(args[0] && dirtied_before(&args[0]), "heap argument slot dirtied after boxing and before store");
            expect(args[16] && dirtied_before(&args[16]), "heap reference argument dirtied before store");
        } else {
            expect(args[0] && barriers.empty(), "stack arguments need no heap barrier");
        }
        return args[0];
    };
    RadicalTypeDesc arg{};
    arg.ti = &ti;
    const RadicalTypeDesc* types[17] = {&arg};
    void* params[17] = {&local};
    params[16] = holder;
    md.param_types = types;
    md.is_instance = 0;
    md.invoker = reinterpret_cast<void*>(+check_args);
    for (int count : {16, 17}) {
        md.param_count = count;
        expect(il2cpp_runtime_invoke(&method, nullptr, params, &exc) && !exc, "invoked with boxed arguments");
    }

    auto* named = reinterpret_cast<Dn2CppExceptionObject*>(
        il2cpp_exception_from_name_msg(nullptr, "Test", "Missing", "message"));
    expect(named->message && dirtied_before(&named->message), "named exception message dirtied after allocation");
    md.invoker = nullptr;
    md.name = "Missing";
    auto** out = static_cast<Il2CppException**>(dn2cpp_alloc(sizeof(Il2CppException*)));
    il2cpp_runtime_invoke(&method, nullptr, nullptr, out);
    auto* missing = reinterpret_cast<Dn2CppExceptionObject*>(*out);
    expect(missing && missing->message && dirtied_before(&missing->message),
           "missing-invoker message dirtied after allocation");
    expect(*out && dirtied_before(out), "exception output in heap dirtied before store");

    RadicalFieldDesc desc{};
    desc.offset = sizeof(Dn2CppObject);
    Il2CppType type{nullptr, &cls};
    FieldInfo field{&desc, nullptr, &type};
    auto* dest = static_cast<Large*>(dn2cpp_alloc(sizeof(Large)));
    il2cpp_field_get_value(reinterpret_cast<Il2CppObject*>(holder), &field, dest);
    expect(dest->last == interior->last && dirtied_before(dest), "field getter dirties heap output before copy");
    static void* ref;
    ref = holder;
    desc.static_addr_fn = []() -> void* { return &ref; };
    field.type = nullptr;
    auto** slot = static_cast<void**>(dn2cpp_alloc(sizeof(void*)));
    il2cpp_field_static_get_value(&field, slot);
    expect(*slot == holder && dirtied_before(slot), "static field getter dirties heap output before store");
    ref = nullptr;
}

}  // namespace

int main() {
    GC_INIT();

    // Legacy metadata-only wrappers have no TypeInfo base, but retain a class parent.
    Dn2CppTypeInfo stub{}, emitted{}, iface{};
    iface.flags = DN2CPP_TF_INTERFACE;
    Dn2CppInterfaceEntry entry{&iface, nullptr};
    emitted.base = &dn2cpp_object_type;
    emitted.interfaces = &entry;
    emitted.interfaceCount = 1;
    Il2CppClass child{}, parent{}, contract{};
    parent.ti = &emitted;
    contract.ti = &iface;
    child.ti = &stub;
    child.parent = &parent;
    if (!il2cpp_class_is_subclass_of(&child, &parent, false) ||
        !il2cpp_class_is_subclass_of(&child, &contract, true) ||
        il2cpp_class_is_subclass_of(&child, &contract, false)) return 1;
    child.parent = &child;
    if (il2cpp_class_is_subclass_of(&child, &contract, true)) return 1;

    Dn2CppTypeInfo byte_ti{};
    byte_ti.name = "TinyByte";
    byte_ti.flags = DN2CPP_TF_VALUETYPE;
    byte_ti.instanceSize = 1;

    Dn2CppTypeInfo conf_ti{};
    conf_ti.name = "ConfusableStruct";
    conf_ti.flags = DN2CPP_TF_VALUETYPE;
    conf_ti.instanceSize = sizeof(ConfusableStruct);

    Dn2CppTypeInfo throw_ti{};
    throw_ti.name = "ThrowStruct";
    throw_ti.flags = DN2CPP_TF_VALUETYPE;
    throw_ti.instanceSize = sizeof(int32_t);

    RadicalMethodDesc byte_methods[1] = {};
    byte_methods[0].name = "Inc";
    byte_methods[0].is_instance = 1;
    byte_methods[0].invoker = reinterpret_cast<void*>(&inv_byte_inc);

    RadicalMethodDesc conf_methods[1] = {};
    conf_methods[0].name = "Bump";
    conf_methods[0].is_instance = 1;
    conf_methods[0].invoker = reinterpret_cast<void*>(&inv_confusable_bump);

    RadicalMethodDesc throw_methods[1] = {};
    throw_methods[0].name = "MutateAndThrow";
    throw_methods[0].is_instance = 1;
    throw_methods[0].invoker = reinterpret_cast<void*>(&inv_mutate_and_throw);

    RadicalClassDesc classes[3] = {};
    classes[0].namespaze = "Test";
    classes[0].name = "TinyByte";
    classes[0].ti = &byte_ti;
    classes[0].is_valuetype = true;
    classes[0].instance_size = 1;
    classes[0].methods = byte_methods;
    classes[0].method_count = 1;

    classes[1].namespaze = "Test";
    classes[1].name = "ConfusableStruct";
    classes[1].ti = &conf_ti;
    classes[1].is_valuetype = true;
    classes[1].instance_size = sizeof(ConfusableStruct);
    classes[1].methods = conf_methods;
    classes[1].method_count = 1;

    classes[2].namespaze = "Test";
    classes[2].name = "ThrowStruct";
    classes[2].ti = &throw_ti;
    classes[2].is_valuetype = true;
    classes[2].instance_size = sizeof(int32_t);
    classes[2].methods = throw_methods;
    classes[2].method_count = 1;

    const RadicalClassDesc* class_ptrs[3] = {&classes[0], &classes[1], &classes[2]};
    RadicalAssemblyDesc asms[1] = {};
    asms[0].assembly_name = "TestAsm";
    asms[0].image_name = "TestAsm.dll";
    asms[0].classes = class_ptrs;
    asms[0].class_count = 3;

    const RadicalAssemblyDesc* asm_ptrs[1] = {&asms[0]};
    RadicalModuleRegistration reg{};
    reg.assemblies = asm_ptrs;
    reg.assembly_count = 1;
    dn2cpp_radical_register_module(&reg);
    il2cpp_init("InvokeValueTypeTest");

    size_t asm_count = 0;
    const Il2CppAssembly** domain_asms = il2cpp_domain_get_assemblies(nullptr, &asm_count);
    const Il2CppImage* img = asm_count ? il2cpp_assembly_get_image(domain_asms[0]) : nullptr;
    Il2CppClass* byte_cls = img ? il2cpp_class_from_name(img, "Test", "TinyByte") : nullptr;
    Il2CppClass* conf_cls = img ? il2cpp_class_from_name(img, "Test", "ConfusableStruct") : nullptr;
    Il2CppClass* throw_cls = img ? il2cpp_class_from_name(img, "Test", "ThrowStruct") : nullptr;
    const MethodInfo* inc_m = byte_cls ? il2cpp_class_get_method_from_name(byte_cls, "Inc", 0) : nullptr;
    const MethodInfo* bump_m = conf_cls ? il2cpp_class_get_method_from_name(conf_cls, "Bump", 0) : nullptr;
    const MethodInfo* throw_m = throw_cls ? il2cpp_class_get_method_from_name(throw_cls, "MutateAndThrow", 0) : nullptr;
    expect(inc_m && bump_m && throw_m, "resolved test methods");
    if (!inc_m || !bump_m || !throw_m) return 1;

    test_bridge_barriers();

    // 1. 1-byte unboxed value placed at the very last byte before a PAGE_NOACCESS guard page.
    //    An out-of-bounds 8-byte read in is_boxed_as immediately faults.
    {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const size_t ps = si.dwPageSize;
        uint8_t* pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, ps * 2, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        expect(pages != nullptr, "allocated guard-page pair");
        if (pages) {
            DWORD old_prot = 0;
            VirtualProtect(pages + ps, ps, PAGE_NOACCESS, &old_prot);
            uint8_t* tiny = pages + ps - 1;
            *tiny = 10;
            Il2CppException* exc = nullptr;
            il2cpp_runtime_invoke(inc_m, tiny, nullptr, &exc);
            expect(exc == nullptr && *tiny == 17,
                   "1-byte unboxed value type at end of page invokes without OOB read and writes back");
            VirtualFree(pages, 0, MEM_RELEASE);
        }
    }

    // 2. Stack-allocated unboxed struct whose first field happens to equal &conf_ti must NOT be misclassified as boxed.
    {
        ConfusableStruct s{reinterpret_cast<uintptr_t>(&conf_ti), 10, 0};
        g_seen_tag = 0;
        Il2CppException* exc = nullptr;
        il2cpp_runtime_invoke(bump_m, &s, nullptr, &exc);
        expect(exc == nullptr && g_seen_tag == reinterpret_cast<uintptr_t>(&conf_ti) && s.value == 15,
               "unboxed stack struct with first field == dti is not misclassified as boxed");
    }

    // 3. Unboxed value-type receiver mutated before method throws must still be written back.
    {
        int32_t v = 42;
        Il2CppException* exc = nullptr;
        il2cpp_runtime_invoke(throw_m, &v, nullptr, &exc);
        expect(exc != nullptr && v == 99,
               "unboxed receiver mutations are written back even when the invoked method throws");
    }

    {
        auto* holder = static_cast<Dn2CppObject*>(dn2cpp_alloc(sizeof(Dn2CppObject) + sizeof(void*)));
        auto* value = reinterpret_cast<int32_t*>(holder + 1);
        auto** exc = static_cast<Il2CppException**>(dn2cpp_alloc(sizeof(Il2CppException*)));
        il2cpp_runtime_invoke(throw_m, value, nullptr, exc);
        expect(*exc && *value == 99 && dirtied_before(value), "throwing receiver dirties heap storage on unwind");
        expect(*exc && dirtied_before(exc), "caught exception dirties heap output before store");
    }

    // 4. Genuine GC-boxed 1-byte value type is recognized as boxed and mutated in place.
    {
        uint8_t init = 20;
        Dn2CppObject* box = dn2cpp_box_by_handle(&byte_ti, &init);
        Il2CppException* exc = nullptr;
        il2cpp_runtime_invoke(inc_m, box, nullptr, &exc);
        uint8_t got = *(reinterpret_cast<uint8_t*>(box) + sizeof(Dn2CppObject));
        expect(exc == nullptr && got == 27 && init == 20,
               "GC-boxed 1-byte value type is recognized as boxed and updated in place");
    }

    // Reference fields take the object itself (including null). Value fields require source bytes.
    {
        auto* obj = static_cast<Il2CppObject*>(dn2cpp_alloc(sizeof(Dn2CppObject) + sizeof(void*)));
        RadicalFieldDesc desc{};
        desc.offset = sizeof(Dn2CppObject);
        Il2CppClass ref_cls{};
        ref_cls.ti = &dn2cpp_object_type;
        Il2CppType type{nullptr, &ref_cls};
        FieldInfo field{&desc, nullptr, &type};
        il2cpp_field_set_value(obj, &field, obj);
        Il2CppObject* got = nullptr;
        il2cpp_field_get_value(obj, &field, &got);
        expect(got == obj, "field_set_value stores the reference itself");
        il2cpp_field_set_value(obj, &field, nullptr);
        il2cpp_field_get_value(obj, &field, &got);
        expect(got == nullptr, "field_set_value clears a non-null reference");

        type.klass = class_from_ti(&dn2cpp_int32_type);
        int32_t value = 42, read = 0;
        il2cpp_field_set_value(obj, &field, &value);
        il2cpp_field_set_value(obj, &field, nullptr);
        il2cpp_field_get_value(obj, &field, &read);
        expect(read == value, "field_set_value ignores a null source for a value type");
    }

    // 5. il2cpp_array_new caches SZ-array type info & allocator per Il2CppClass across ref, i4, struct, and pod types.
    {
        Dn2CppTypeInfo ref_elem_ti{};
        ref_elem_ti.name = "Test.RefObj";
        Dn2CppTypeInfo ref_arr_ti{};
        ref_arr_ti.flags = DN2CPP_TF_ARRAY;
        ref_arr_ti.arrayRank = 1;
        ref_arr_ti.elementType = &ref_elem_ti;
        Il2CppClass ref_cls{};
        ref_cls.ti = &ref_elem_ti;

        g_arr_create_calls = g_newarr_ref_calls = g_newarr_i4_calls = g_newarr_n_calls = g_newarr_n_atomic_calls = 0;
        g_next_arr_ti = &ref_arr_ti;
        Il2CppArray* a1 = il2cpp_array_new(&ref_cls, 3);
        Il2CppArray* a2 = il2cpp_array_new(&ref_cls, 5);
        expect(a1 && a2 && g_arr_create_calls == 1 && g_newarr_ref_calls == 1 &&
                   reinterpret_cast<Dn2CppObject*>(a2)->type == &ref_arr_ti && il2cpp_array_length(a2) == 5,
               "il2cpp_array_new caches reference element type and dispatches to dn2cpp_newarr_ref_t");

        // Negative length falls back to dn2cpp_array_create_instance even when cached.
        Il2CppArray* neg = il2cpp_array_new(&ref_cls, static_cast<uintptr_t>(-1));
        expect(neg == nullptr && g_arr_create_calls == 2 && g_newarr_ref_calls == 1,
               "il2cpp_array_new falls back to dn2cpp_array_create_instance on negative length");

        Dn2CppTypeInfo i4_arr_ti{};
        i4_arr_ti.flags = DN2CPP_TF_ARRAY;
        i4_arr_ti.arrayRank = 1;
        i4_arr_ti.elementType = &dn2cpp_int32_type;
        Il2CppClass i4_cls{};
        i4_cls.ti = &dn2cpp_int32_type;
        g_arr_create_calls = 0;
        g_next_arr_ti = &i4_arr_ti;
        Il2CppArray* i1 = il2cpp_array_new(&i4_cls, 2);
        Il2CppArray* i2 = il2cpp_array_new(&i4_cls, 7);
        expect(i1 && i2 && g_arr_create_calls == 1 && g_newarr_i4_calls == 1 &&
                   reinterpret_cast<Dn2CppObject*>(i2)->type == &i4_arr_ti && il2cpp_array_length(i2) == 7,
               "il2cpp_array_new caches Int32 and dispatches to dn2cpp_newarr_i4_t");

        Dn2CppTypeInfo struct_arr_ti{};
        struct_arr_ti.flags = DN2CPP_TF_ARRAY;
        struct_arr_ti.arrayRank = 1;
        struct_arr_ti.elementType = &conf_ti;
        g_arr_create_calls = 0;
        g_next_arr_ti = &struct_arr_ti;
        Il2CppArray* s1 = il2cpp_array_new(conf_cls, 1);
        Il2CppArray* s2 = il2cpp_array_new(conf_cls, 4);
        expect(s1 && s2 && g_arr_create_calls == 1 && g_newarr_n_calls == 1 &&
                   g_last_newarr_elem_size == static_cast<int32_t>(sizeof(ConfusableStruct)) &&
                   reinterpret_cast<Dn2CppObject*>(s2)->type == &struct_arr_ti,
               "il2cpp_array_new caches non-primitive struct and dispatches to GC-scanned dn2cpp_newarr_n_t");

        Dn2CppTypeInfo byte_enum_ti{};
        byte_enum_ti.name = "Test.ByteEnum";
        byte_enum_ti.flags = DN2CPP_TF_VALUETYPE | DN2CPP_TF_ENUM;
        byte_enum_ti.enumOrFinalizer = Dn2CppEnumOrFinalizer::for_enum(&dn2cpp_byte_type);
        Dn2CppTypeInfo pod_arr_ti{};
        pod_arr_ti.flags = DN2CPP_TF_ARRAY;
        pod_arr_ti.arrayRank = 1;
        pod_arr_ti.elementType = &byte_enum_ti;
        Il2CppClass pod_cls{};
        pod_cls.ti = &byte_enum_ti;
        g_arr_create_calls = 0;
        g_next_arr_ti = &pod_arr_ti;
        Il2CppArray* p1 = il2cpp_array_new(&pod_cls, 2);
        Il2CppArray* p2 = il2cpp_array_new(&pod_cls, 9);
        expect(p1 && p2 && g_arr_create_calls == 1 && g_newarr_n_atomic_calls == 1 &&
                   g_last_newarr_elem_size == 1 && reinterpret_cast<Dn2CppObject*>(p2)->type == &pod_arr_ti,
               "il2cpp_array_new caches byte-backed enum and dispatches to atomic dn2cpp_newarr_n_atomic_t");
    }

    // 6. Empty strings return the shared dn2cpp_string_literal(u"", 0) singleton with zero heap allocations.
    {
        g_string_from_chars_calls = 0;
        Il2CppString* e0 = il2cpp_string_new(nullptr);
        Il2CppString* e1 = il2cpp_string_new("");
        Il2CppString* e2 = il2cpp_string_new_len("abc", 0);
        Il2CppString* e3 = il2cpp_string_new_utf16(nullptr, 0);
        Il2CppString* e4 = il2cpp_string_new_utf16(reinterpret_cast<const Il2CppChar*>(u"x"), 0);
        expect(e0 && e0 == e1 && e1 == e2 && e2 == e3 && e3 == e4 && il2cpp_string_length(e0) == 0 &&
                   g_string_from_chars_calls == 0,
               "empty il2cpp_string_new* calls return shared empty literal without heap allocation");
    }

    // 7. Lazy open-addressed hash index in il2cpp_class_from_name:
    //    unqueried images allocate nothing; static + dynamic classes, empty/null namespaces,
    //    duplicate first-match preservation, misses, and high-cardinality lookup.
    {
        Il2CppImage empty_img{};
        expect(!empty_img.class_index_ready.load() && empty_img.class_index.empty(),
               "il2cpp_class_from_name index is lazy before first query");
        expect(il2cpp_class_from_name(&empty_img, "UnityEngine", "Camera") == nullptr &&
                   empty_img.class_index_ready.load() && empty_img.class_index.empty(),
               "il2cpp_class_from_name on empty image returns null without allocating slots");
        expect(il2cpp_class_from_name(nullptr, "UnityEngine", "Camera") == nullptr,
               "il2cpp_class_from_name handles null image");

        Il2CppImage img{};
        RadicalClassDesc d_cam{};
        d_cam.namespaze = "UnityEngine";
        d_cam.name = "Camera";
        Il2CppClass k_cam{};
        k_cam.desc = &d_cam;

        RadicalClassDesc d_root{};
        d_root.namespaze = "";
        d_root.name = "PlayerCore";
        Il2CppClass k_root{};
        k_root.desc = &d_root;

        RadicalClassDesc d_dup1{};
        d_dup1.namespaze = "Game";
        d_dup1.name = "Dup";
        Il2CppClass k_dup1{};
        k_dup1.desc = &d_dup1;

        RadicalClassDesc d_dup2{};
        d_dup2.namespaze = "Game";
        d_dup2.name = "Dup";
        Il2CppClass k_dup2{};
        k_dup2.desc = &d_dup2;

        // Namespace boundary check: ("A.B", "C") vs ("A", "B.C") must not alias.
        RadicalClassDesc d_ab_c{};
        d_ab_c.namespaze = "A.B";
        d_ab_c.name = "C";
        Il2CppClass k_ab_c{};
        k_ab_c.desc = &d_ab_c;

        RadicalClassDesc d_a_bc{};
        d_a_bc.namespaze = "A";
        d_a_bc.name = "B.C";
        Il2CppClass k_a_bc{};
        k_a_bc.desc = &d_a_bc;

        // Null desc->namespaze (treated identically to empty namespace).
        RadicalClassDesc d_nullns{};
        d_nullns.namespaze = nullptr;
        d_nullns.name = "NullNsType";
        Il2CppClass k_nullns{};
        k_nullns.desc = &d_nullns;

        // Nested type: empty namespace, simple metadata name, declaring_type set.
        RadicalClassDesc d_nested{};
        d_nested.namespaze = "";
        d_nested.name = "NestedState";
        Il2CppClass k_nested{};
        k_nested.desc = &d_nested;
        k_nested.declaring_type = &k_cam;

        // Dynamic class (desc == nullptr, e.g. built-in System.Byte in corlib).
        DynamicClassData dyn_byte{};
        dyn_byte.ns = "System";
        dyn_byte.name = "Byte";
        Il2CppClass k_byte{};
        k_byte.dyn = &dyn_byte;

        img.classes = {&k_cam, &k_root, &k_dup1, &k_dup2, &k_ab_c, &k_a_bc, &k_nullns, &k_nested, &k_byte};

        // Add 2,000 additional classes to exercise table growth and collision probing.
        constexpr int kBulk = 2000;
        std::vector<std::string> bulk_names(kBulk);
        std::vector<RadicalClassDesc> bulk_descs(kBulk);
        std::vector<Il2CppClass> bulk_classes(kBulk);
        for (int i = 0; i < kBulk; ++i) {
            bulk_names[i] = "BulkType_" + std::to_string(i);
            bulk_descs[i].namespaze = (i & 1) ? "Bulk.NS" : "";
            bulk_descs[i].name = bulk_names[i].c_str();
            bulk_classes[i].desc = &bulk_descs[i];
            img.classes.push_back(&bulk_classes[i]);
        }

        expect(!img.class_index_ready.load() && img.class_index.empty(),
               "populated image stays unindexed until first il2cpp_class_from_name call");
        expect(il2cpp_class_from_name(&img, "UnityEngine", "Camera") == &k_cam,
               "il2cpp_class_from_name finds static class with namespace");
        expect(img.class_index_ready.load() && img.class_index.size() >= img.classes.size() * 2,
               "il2cpp_class_from_name builds <=50%-load power-of-two index on first query");
        expect(il2cpp_class_from_name(&img, "", "PlayerCore") == &k_root &&
                   il2cpp_class_from_name(&img, nullptr, "PlayerCore") == &k_root &&
                   il2cpp_class_from_name(&img, "", "NullNsType") == &k_nullns &&
                   il2cpp_class_from_name(&img, nullptr, "NullNsType") == &k_nullns,
               "il2cpp_class_from_name treats null and empty namespace identically");
        expect(il2cpp_class_from_name(&img, "", "NestedState") == &k_nested &&
                   il2cpp_class_from_name(&img, nullptr, "NestedState") == &k_nested,
               "il2cpp_class_from_name matches nested types identically to linear scan");
        expect(il2cpp_class_from_name(&img, "Game", "Dup") == &k_dup1,
               "il2cpp_class_from_name preserves first-match semantics on duplicate (ns, name)");
        expect(il2cpp_class_from_name(&img, "A.B", "C") == &k_ab_c &&
                   il2cpp_class_from_name(&img, "A", "B.C") == &k_a_bc,
               "il2cpp_class_from_name keeps namespace/name separator distinct");
        expect(il2cpp_class_from_name(&img, "System", "Byte") == &k_byte,
               "il2cpp_class_from_name finds dynamic built-in class");
        expect(il2cpp_class_from_name(&img, "UnityEngine", "NoSuchClass") == nullptr &&
                   il2cpp_class_from_name(&img, "WrongNs", "Camera") == nullptr &&
                   il2cpp_class_from_name(&img, "UnityEngine", nullptr) == nullptr,
               "il2cpp_class_from_name returns null for missing classes and null name");

        bool bulk_ok = true;
        for (int i = 0; i < kBulk; ++i) {
            const char* ns = (i & 1) ? "Bulk.NS" : "";
            if (il2cpp_class_from_name(&img, ns, bulk_names[i].c_str()) != &bulk_classes[i]) {
                bulk_ok = false;
                break;
            }
        }
        expect(bulk_ok, "il2cpp_class_from_name resolves all 2,000 bulk classes accurately");

        // Concurrent first-lookup stress: 8 threads race on an unindexed image.
        Il2CppImage race_img{};
        race_img.classes = img.classes;
        std::atomic<bool> start_flag{false};
        std::atomic<int> race_errors{0};
        std::vector<std::thread> threads;
        threads.reserve(8);
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t]() {
                while (!start_flag.load(std::memory_order_acquire)) {
                }
                for (int i = t; i < kBulk; i += 8) {
                    const char* ns = (i & 1) ? "Bulk.NS" : "";
                    if (il2cpp_class_from_name(&race_img, ns, bulk_names[i].c_str()) != &bulk_classes[i]) {
                        race_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                if (il2cpp_class_from_name(&race_img, "Game", "Dup") != &k_dup1 ||
                    il2cpp_class_from_name(&race_img, "UnityEngine", "NoSuchClass") != nullptr) {
                    race_errors.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        start_flag.store(true, std::memory_order_release);
        for (auto& th : threads) th.join();
        expect(race_errors.load() == 0 && race_img.class_index_ready.load(),
               "il2cpp_class_from_name concurrent first-lookup race initializes safely");
    }

    // 9. direct_void0 hooks (radical_method_direct_void0 / radical_invoke_direct_void0) & cctor_done caching:
    {
        static int s_direct_calls = 0;
        static Dn2CppObject* s_direct_last_self = nullptr;
        static bool s_direct_throw = false;
        static int s_cctor_calls = 0;
        static bool s_cctor_throw = false;
        static Dn2CppExceptionObject s_thrown_ex{};
        s_thrown_ex.type = &dn2cpp_exception_type;

        auto direct_body = [](Dn2CppObject* self) {
            s_direct_calls++;
            s_direct_last_self = self;
            if (s_direct_throw) throw Dn2CppException{reinterpret_cast<Dn2CppObject*>(&s_thrown_ex)};
        };
        static std::atomic<int8_t> s_cctor_done{0};
        auto cctor_fn = []() {
            if (s_cctor_done.load(std::memory_order_acquire)) return;
            s_cctor_calls++;
            if (s_cctor_throw) throw Dn2CppException{reinterpret_cast<Dn2CppObject*>(&s_thrown_ex)};
            s_cctor_done.store(1, std::memory_order_release);
        };
        void (*direct_ptr)(Dn2CppObject*) = direct_body;
        void (*cctor_ptr)() = cctor_fn;

        Dn2CppTypeInfo ref_ti{};
        ref_ti.name = "Game.DirectTicker";
        ref_ti.instanceSize = sizeof(Dn2CppObject);

        RadicalTypeDesc void_td{&dn2cpp_void_type, "System.Void", nullptr, 0x01, 0, false};
        RadicalMethodDesc mdesc_direct{"Update", &void_td, nullptr, reinterpret_cast<void*>(direct_ptr), 0, 0, 0, 1, 1};
        RadicalMethodDesc mdesc_thunk{"Other", &void_td, nullptr, reinterpret_cast<void*>(direct_ptr), 0, 0, 0, 1, 0};

        // 9a. No .cctor: radical_method_direct_void0 succeeds immediately.
        RadicalClassDesc cdesc_no_cctor{};
        cdesc_no_cctor.ti = &ref_ti;
        cdesc_no_cctor.name = "DirectTicker";
        cdesc_no_cctor.cctor_ensure = nullptr;
        cdesc_no_cctor.cctor_done = nullptr;
        Il2CppClass k_no_cctor{};
        k_no_cctor.desc = &cdesc_no_cctor;
        k_no_cctor.ti = &ref_ti;
        MethodInfo mi_no_cctor{&mdesc_direct, &k_no_cctor};
        MethodInfo mi_thunk{&mdesc_thunk, &k_no_cctor};

        expect(radical_method_direct_void0(&mi_thunk) == nullptr,
               "radical_method_direct_void0 returns null for non-direct_void0 methods");
        void* fn = radical_method_direct_void0(&mi_no_cctor);
        expect(fn == reinterpret_cast<void*>(direct_ptr),
               "radical_method_direct_void0 returns direct body pointer when class has no .cctor");

        Dn2CppObject inst{&ref_ti};
        s_direct_calls = 0;
        s_direct_last_self = nullptr;
        s_direct_throw = false;
        Il2CppException* ex = radical_invoke_direct_void0(fn, reinterpret_cast<Il2CppObject*>(&inst));
        expect(ex == nullptr && s_direct_calls == 1 && s_direct_last_self == &inst,
               "radical_invoke_direct_void0 invokes direct body with exact self and returns null on success");

        // Throwing via direct_void0 is caught and returned without unwinding out of the caller.
        s_direct_throw = true;
        ex = radical_invoke_direct_void0(fn, reinterpret_cast<Il2CppObject*>(&inst));
        expect(ex == reinterpret_cast<Il2CppException*>(&s_thrown_ex) && s_direct_calls == 2,
               "radical_invoke_direct_void0 catches Dn2CppException and returns Il2CppException*");

        // il2cpp_runtime_invoke also handles direct_void0 methods transparently.
        s_direct_throw = false;
        Il2CppException* rt_ex = nullptr;
        Il2CppObject* rt_res =
            il2cpp_runtime_invoke(&mi_no_cctor, &inst, nullptr, &rt_ex);
        expect(rt_ex == nullptr && rt_res == nullptr && s_direct_calls == 3,
               "il2cpp_runtime_invoke dispatches direct_void0 methods directly");

        // 9b. Pending .cctor with generated completion flag: stays null until dn2cpp releases cctor_done.
        s_cctor_done.store(0, std::memory_order_relaxed);
        RadicalClassDesc cdesc_cctor{};
        cdesc_cctor.ti = &ref_ti;
        cdesc_cctor.name = "CctorTicker";
        cdesc_cctor.cctor_ensure = cctor_ptr;
        cdesc_cctor.cctor_done = &s_cctor_done;
        Il2CppClass k_cctor{};
        k_cctor.desc = &cdesc_cctor;
        k_cctor.ti = &ref_ti;
        MethodInfo mi_cctor{&mdesc_direct, &k_cctor};

        expect(radical_method_direct_void0(&mi_cctor) == nullptr,
               "radical_method_direct_void0 returns null while class .cctor has not run");

        s_cctor_calls = 0;
        s_cctor_throw = true;
        rt_ex = nullptr;
        il2cpp_runtime_invoke(&mi_cctor, &inst, nullptr, &rt_ex);
        expect(rt_ex == reinterpret_cast<Il2CppException*>(&s_thrown_ex) && s_cctor_calls == 1 &&
                   radical_method_direct_void0(&mi_cctor) == nullptr,
               "throwing .cctor leaves cctor_done zero and keeps radical_method_direct_void0 null");

        s_cctor_throw = false;
        rt_ex = nullptr;
        il2cpp_runtime_invoke(&mi_cctor, &inst, nullptr, &rt_ex);
        expect(rt_ex == nullptr && s_cctor_calls == 2 && s_direct_calls == 4 &&
                   radical_method_direct_void0(&mi_cctor) == reinterpret_cast<void*>(direct_ptr),
               "released cctor_done unlocks radical_method_direct_void0");

        // Subsequent il2cpp_runtime_invoke skips cctor_ensure() once the real cctor_done flag is released.
        il2cpp_runtime_invoke(&mi_cctor, &inst, nullptr, &rt_ex);
        expect(rt_ex == nullptr && s_cctor_calls == 2 && s_direct_calls == 5,
               "released cctor_done avoids repeating cctor_ensure on subsequent invokes");

        // 9c. External .cctor (started outside the bridge) re-enters the bridge while still running,
        // then throws: recursive guard returns normally without latching done, so bridge must NOT
        // mark completion and later invokes must keep hitting the guard and re-throwing the failure.
        static std::atomic<int8_t> s_ext_done{0};
        static bool s_ext_in_flight = false;
        static bool s_ext_failed = false;
        static int s_ext_guard_calls = 0;
        static Dn2CppObject s_ext_type_init_ex{&dn2cpp_object_type};
        auto ext_ensure = []() {
            s_ext_guard_calls++;
            if (s_ext_done.load(std::memory_order_acquire)) return;
            if (s_ext_failed) throw Dn2CppException{&s_ext_type_init_ex};
            if (s_ext_in_flight) return;  // recursive entry on initializing thread sees partial state
        };
        RadicalClassDesc cdesc_ext{};
        cdesc_ext.ti = &ref_ti;
        cdesc_ext.name = "ReentrantFailTicker";
        cdesc_ext.cctor_ensure = ext_ensure;
        cdesc_ext.cctor_done = &s_ext_done;
        Il2CppClass k_ext{};
        k_ext.desc = &cdesc_ext;
        k_ext.ti = &ref_ti;
        MethodInfo mi_ext{&mdesc_direct, &k_ext};

        // Simulate generated managed call site starting .cctor outside the bridge.
        s_ext_done.store(0, std::memory_order_relaxed);
        s_ext_in_flight = true;
        s_ext_failed = false;
        s_ext_guard_calls = 0;
        int calls_before_reentry = s_direct_calls;

        // Inside the in-flight .cctor, managed code re-enters the bridge (e.g. AddComponent<T>() / Awake).
        il2cpp_runtime_class_init(&k_ext);
        rt_ex = nullptr;
        il2cpp_runtime_invoke(&mi_ext, &inst, nullptr, &rt_ex);
        expect(rt_ex == nullptr && s_direct_calls == calls_before_reentry + 1 && s_ext_guard_calls == 2,
               "re-entering bridge during in-flight external .cctor returns normally from recursive guard");
        expect(radical_method_direct_void0(&mi_ext) == nullptr,
               "re-entering bridge during in-flight external .cctor does not unlock direct_void0");

        // Now the outer .cctor throws and records failure without releasing s_ext_done.
        s_ext_in_flight = false;
        s_ext_failed = true;

        expect(radical_method_direct_void0(&mi_ext) == nullptr,
               "failed external .cctor keeps radical_method_direct_void0 null");
        for (int attempt = 0; attempt < 2; ++attempt) {
            rt_ex = nullptr;
            il2cpp_runtime_invoke(&mi_ext, &inst, nullptr, &rt_ex);
            expect(rt_ex == reinterpret_cast<Il2CppException*>(&s_ext_type_init_ex) &&
                       s_direct_calls == calls_before_reentry + 1 &&
                       s_ext_guard_calls == 3 + attempt,
                   "later invokes after failed external .cctor keep calling guard and re-throwing failure");
        }

        // 9d. Guard without a completion flag (cctor_done == nullptr, e.g. InvalidStaticCctor):
        // never caches completion and never unlocks direct_void0.
        static int s_noflag_calls = 0;
        auto noflag_ensure = []() { s_noflag_calls++; };
        RadicalClassDesc cdesc_noflag{};
        cdesc_noflag.ti = &ref_ti;
        cdesc_noflag.name = "NoFlagCctorTicker";
        cdesc_noflag.cctor_ensure = noflag_ensure;
        cdesc_noflag.cctor_done = nullptr;
        Il2CppClass k_noflag{};
        k_noflag.desc = &cdesc_noflag;
        k_noflag.ti = &ref_ti;
        MethodInfo mi_noflag{&mdesc_direct, &k_noflag};

        s_noflag_calls = 0;
        rt_ex = nullptr;
        il2cpp_runtime_invoke(&mi_noflag, &inst, nullptr, &rt_ex);
        il2cpp_runtime_invoke(&mi_noflag, &inst, nullptr, &rt_ex);
        expect(rt_ex == nullptr && s_noflag_calls == 2 && radical_method_direct_void0(&mi_noflag) == nullptr,
               "cctor_ensure without cctor_done flag is never cached and never unlocks direct_void0");
    }

    // 10. dn2cpp_radical_resolve_icall_slot: lazy resolution, missing-icall throw (without caching
    //     null), shared-slot caching, and concurrent multi-threaded resolution.
    {
        auto dummy_icall_a = []() {};
        auto dummy_icall_b = []() {};
        const char* kName = "UnityEngine.TestSlot::Ping(System.Int32)";

        std::atomic<void*> slot{nullptr};
        bool threw = false;
        g_last_missing_method.clear();
        try {
            (void)dn2cpp_radical_resolve_icall_slot(&slot, kName);
        } catch (Dn2CppException&) {
            threw = true;
        }
        expect(threw && g_last_missing_method == kName && slot.load(std::memory_order_relaxed) == nullptr,
               "resolve_icall_slot throws MissingMethodException on missing icall and leaves slot null");

        il2cpp_add_internal_call(kName, reinterpret_cast<Il2CppMethodPointer>(+dummy_icall_a));
        void* resolved = dn2cpp_radical_resolve_icall_slot(&slot, kName);
        void* expected_a = reinterpret_cast<void*>(+dummy_icall_a);
        expect(resolved == expected_a && slot.load(std::memory_order_relaxed) == expected_a,
               "resolve_icall_slot resolves lazily after registration and populates shared slot");

        // Concurrent multi-threaded resolution on a fresh slot.
        const char* kMtName = "UnityEngine.TestSlot::Concurrent(System.Int32)";
        il2cpp_add_internal_call(kMtName, reinterpret_cast<Il2CppMethodPointer>(+dummy_icall_b));
        void* expected_b = reinterpret_cast<void*>(+dummy_icall_b);
        std::atomic<void*> mt_slot{nullptr};
        std::atomic<bool> start{false};
        std::atomic<int> mt_ok{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&]() {
                while (!start.load(std::memory_order_acquire)) {}
                bool ok = true;
                for (int iter = 0; iter < 64; ++iter) {
                    void* p = mt_slot.load(std::memory_order_relaxed);
                    if (RADICAL_DN2CPP_UNLIKELY(!p)) p = dn2cpp_radical_resolve_icall_slot(&mt_slot, kMtName);
                    if (p != expected_b) ok = false;
                }
                if (ok) mt_ok.fetch_add(1, std::memory_order_relaxed);
            });
        }
        start.store(true, std::memory_order_release);
        for (auto& t : threads) t.join();
        expect(mt_ok.load(std::memory_order_relaxed) == 8 && mt_slot.load(std::memory_order_relaxed) == expected_b,
               "concurrent threads resolving and reading shared icall slot all observe exact target");

        // Early worker spawned BEFORE icall registration / backing-table publication (simulates a
        // managed module-initializer worker started during il2cpp_init() before icalls::bind_all()).
        // Another thread populates the shared slot first (release store); the early worker loads
        // the slot with relaxed semantics (matching Vita/ARM) and invokes the thunk, whose handler
        // executes an acquire fence (C++17 [atomics.fences]/2, matching icalls.cpp and Timed::call).
        static uint32_t early_backing_payload = 0;
        auto early_thunk = +[]() -> uint32_t {
            std::atomic_thread_fence(std::memory_order_acquire);
            return early_backing_payload;
        };
        const char* kEarlyName = "UnityEngine.TestSlot::EarlyWorker()";
        std::atomic<void*> early_slot{nullptr};
        std::atomic<bool> worker_started{false};
        std::atomic<uint32_t> worker_saw{0};
        std::thread early_worker([&]() {
            worker_started.store(true, std::memory_order_release);
            void* p = nullptr;
            while (!(p = early_slot.load(std::memory_order_relaxed))) {
                std::this_thread::yield();
            }
            worker_saw.store(reinterpret_cast<uint32_t (*)()>(p)(), std::memory_order_release);
        });
        while (!worker_started.load(std::memory_order_acquire)) {}
        early_backing_payload = 0xC0FFEE42u;
        il2cpp_add_internal_call(kEarlyName, reinterpret_cast<Il2CppMethodPointer>(early_thunk));
        // A different thread populates the shared slot so the early worker takes the relaxed fast path.
        std::thread populator([&]() {
            (void)dn2cpp_radical_resolve_icall_slot(&early_slot, kEarlyName);
        });
        populator.join();
        early_worker.join();
        expect(worker_saw.load(std::memory_order_acquire) == 0xC0FFEE42u,
               "early worker spawned before bind_all observes published backing state via relaxed slot + acquire fence");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

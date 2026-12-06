// il2cpp_runtime_invoke on value-type receivers (runtime/dn2cpp/dn2cpp_radical.cpp):
// - a small unboxed value type (1 byte) at the end of a page before a PAGE_NOACCESS guard page must not be read past
//   its size by is_boxed_as (no out-of-bounds read);
// - an unboxed struct on the stack whose first pointer-sized field happens to equal its Dn2CppTypeInfo* must not be
//   misclassified as already boxed;
// - mutations made to an unboxed value-type receiver before the method throws must still be written back to the
//   caller's storage (RAII write-back guard);
// - a genuinely GC-boxed value type (including a 1-byte struct) is recognized as boxed and mutated in place.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <gc.h>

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
const Dn2CppTypeInfo dn2cpp_bool_type = {};
const Dn2CppTypeInfo dn2cpp_sbyte_type = {};
const Dn2CppTypeInfo dn2cpp_byte_type = {};
const Dn2CppTypeInfo dn2cpp_int16_type = {};
const Dn2CppTypeInfo dn2cpp_uint16_type = {};
const Dn2CppTypeInfo dn2cpp_char_type = {};
const Dn2CppTypeInfo dn2cpp_int32_type = {};
const Dn2CppTypeInfo dn2cpp_uint32_type = {};
const Dn2CppTypeInfo dn2cpp_int64_type = {};
const Dn2CppTypeInfo dn2cpp_uint64_type = {};
const Dn2CppTypeInfo dn2cpp_single_type = {};
const Dn2CppTypeInfo dn2cpp_double_type = {};
const Dn2CppTypeInfo dn2cpp_intptr_type = {};
const Dn2CppTypeInfo dn2cpp_uintptr_type = {};
const Dn2CppTypeInfo dn2cpp_void_type = {};
const Dn2CppTypeInfo dn2cpp_array_ref_type = {};

void dn2cpp_diag_printf(const char*, ...) {}
void dn2cpp_threadstatic_release() {}
void dn2cpp_sync_ctx_release() {}
void dn2cpp_gc_init() { GC_INIT(); }
void dn2cpp_gc_collect() { GC_gcollect(); }
void dn2cpp_gc_set_incremental_default(int) {}
void dn2cpp_gc_set_incremental_startup_override(int) {}
void dn2cpp_set_diag_sink(void (*)(int32_t, const char*)) {}
void dn2cpp_gc_publish_pending_finalizers() {}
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
    s->length = len;
    if (chars && len > 0) std::memcpy(buf, chars, size_t(len) * sizeof(char16_t));
    buf[len] = 0;
    s->chars = buf;
    return s;
}

Dn2CppObject* dn2cpp_array_create_instance(Dn2CppType*, const int32_t*, int32_t) { return nullptr; }
int32_t dn2cpp_array_length_dyn(Dn2CppObject*) { return 0; }
Dn2CppType* dn2cpp_get_type_from_handle_slow(const Dn2CppTypeInfo*) { return nullptr; }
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
Dn2CppObject* inv_byte_inc(void*, Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) {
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

Dn2CppObject* inv_confusable_bump(void*, Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) {
    auto* s = reinterpret_cast<ConfusableStruct*>(reinterpret_cast<uint8_t*>(self) + sizeof(Dn2CppObject));
    g_seen_tag = s->tag;
    s->value += 5;
    return nullptr;
}

// 4-byte value type: mutates its field to 99 and throws Dn2CppException.
Dn2CppObject* inv_mutate_and_throw(void*, Dn2CppObject* self, Dn2CppObject**, const Dn2CppTypeInfo*) {
    auto* v = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(self) + sizeof(Dn2CppObject));
    *v = 99;
    auto* ex = static_cast<Dn2CppExceptionObject*>(dn2cpp_alloc(sizeof(Dn2CppExceptionObject)));
    ex->type = &dn2cpp_exception_type;
    Dn2CppException e{};
    e.obj = reinterpret_cast<Dn2CppObject*>(ex);
    throw e;
}

}  // namespace

int main() {
    GC_INIT();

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
    byte_methods[0].declaring_ti = &byte_ti;
    byte_methods[0].is_instance = true;
    byte_methods[0].invoker = reinterpret_cast<void*>(&inv_byte_inc);

    RadicalMethodDesc conf_methods[1] = {};
    conf_methods[0].name = "Bump";
    conf_methods[0].declaring_ti = &conf_ti;
    conf_methods[0].is_instance = true;
    conf_methods[0].invoker = reinterpret_cast<void*>(&inv_confusable_bump);

    RadicalMethodDesc throw_methods[1] = {};
    throw_methods[0].name = "MutateAndThrow";
    throw_methods[0].declaring_ti = &throw_ti;
    throw_methods[0].is_instance = true;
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

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

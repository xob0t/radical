// Regression tests for dn2cpp_radical.cpp's thread GC-registration caching and init-thread lifetime:
// 1. If a host initializes on a worker thread that exits without calling il2cpp_thread_detach(),
//    subsequent worker threads (even if the OS/POSIX reuses the thread ID) must NOT inherit the
//    main-thread GC-check bypass and must still register with Boehm GC before allocating.
// 2. If a worker thread has a borrowed external Boehm GC registration (not owned by the bridge),
//    ensure_current_thread_registered() must not cache it; if the external owner later unregisters
//    while the OS thread stays alive, the next invoke/registration call must notice and re-register.
// 3. Bridge-owned registrations stay cached across calls and unregister cleanly on detach/teardown.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <gc.h>

#define DN2CPP_GC_NO_INLINE_WRITE_BARRIER 1
#include "dn2cpp.h"

DN2CPP_RT_EXPORT void dn2cpp_set_diag_sink(void (*sink)(int32_t level, const char* line));
void dn2cpp_gc_publish_pending_finalizers();

#include "dn2cpp_radical.cpp"

// Minimal dn2cpp runtime stubs required by dn2cpp_radical.cpp.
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
std::atomic<int> g_invoke_registered_ok{0};

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

Dn2CppObject* inv_check_gc_registered(Dn2CppObject*, Dn2CppObject**, const Dn2CppTypeInfo*) {
    if (GC_thread_is_registered() != 0) {
        void* p = dn2cpp_alloc(32);
        if (p != nullptr) g_invoke_registered_ok.fetch_add(1, std::memory_order_relaxed);
    }
    return nullptr;
}

void init_runtime_cb() {
    dn2cpp_gc_init();
}

}  // namespace

int main() {
    // Initialize Boehm GC on the process main thread first (so worker threads can cleanly
    // register/unregister with Boehm, matching embedded hosts where a worker invokes il2cpp_init).
    GC_INIT();
    GC_allow_register_threads();

    static Dn2CppTypeInfo worker_ti{};
    worker_ti.name = "WorkerTarget";
    worker_ti.instanceSize = static_cast<int32_t>(sizeof(Dn2CppObject));

    static RadicalTypeDesc void_td{&dn2cpp_void_type, "System.Void", nullptr, 0x01, 0, false};
    static RadicalTypeDesc worker_td{&worker_ti, "Test.WorkerTarget", nullptr, 0x12, 0, false};
    static RadicalMethodDesc methods[1] = {};
    methods[0].name = "Ping";
    methods[0].param_count = 0;
    methods[0].is_instance = 0;
    methods[0].return_type = &void_td;
    methods[0].invoker = reinterpret_cast<void*>(&inv_check_gc_registered);

    static RadicalClassDesc classes[1] = {};
    classes[0].namespaze = "Test";
    classes[0].name = "WorkerTarget";
    classes[0].full_name = "Test.WorkerTarget";
    classes[0].ti = &worker_ti;
    classes[0].byval_type = &worker_td;
    classes[0].methods = methods;
    classes[0].method_count = 1;

    static const RadicalClassDesc* class_ptrs[1] = {&classes[0]};
    static RadicalAssemblyDesc asms[1] = {};
    asms[0].assembly_name = "TestAsm";
    asms[0].image_name = "TestAsm.dll";
    asms[0].classes = class_ptrs;
    asms[0].class_count = 1;

    static const RadicalAssemblyDesc* asm_ptrs[1] = {&asms[0]};
    static RadicalModuleRegistration reg{};
    reg.assemblies = asm_ptrs;
    reg.assembly_count = 1;
    reg.init_runtime = &init_runtime_cb;
    dn2cpp_radical_register_module(&reg);

    // 1. Initialize on a worker thread that exits WITHOUT calling il2cpp_thread_detach().
    //    Its init-thread marker must die with the thread; subsequent workers (even if POSIX/OS
    //    reuses the thread ID) must never get the main-thread GC-check bypass.
    bool init_worker_was_main = false;
    bool init_worker_owned_gc = false;
    {
        std::thread init_worker([&]() {
            il2cpp_init("BridgeThreadTest");
            init_worker_was_main = is_main_thread();
            init_worker_owned_gc = g_tls_thread.owns_gc_registration;
            // Intentionally exit without calling il2cpp_thread_detach().
        });
        init_worker.join();
    }
    expect(init_worker_was_main && init_worker_owned_gc,
           "worker init thread took bridge-owned GC registration and became init thread");
    expect(!is_main_thread(), "process main thread is not misidentified as exited worker init thread");

    size_t asm_count = 0;
    const Il2CppAssembly** domain_asms = il2cpp_domain_get_assemblies(nullptr, &asm_count);
    const Il2CppImage* img = asm_count ? il2cpp_assembly_get_image(domain_asms[0]) : nullptr;
    Il2CppClass* cls = img ? il2cpp_class_from_name(img, "Test", "WorkerTarget") : nullptr;
    const MethodInfo* ping_m = cls ? il2cpp_class_get_method_from_name(cls, "Ping", 0) : nullptr;
    expect(ping_m != nullptr, "resolved Test.WorkerTarget::Ping");
    if (!ping_m) return 1;

    bool reuse_all_ok = true;
    constexpr int kReuseRounds = 32;
    g_invoke_registered_ok.store(0);
    for (int i = 0; i < kReuseRounds; ++i) {
        std::thread w([&]() {
            if (is_main_thread()) reuse_all_ok = false;
            if (GC_thread_is_registered() != 0) reuse_all_ok = false;
            Il2CppException* exc = nullptr;
            il2cpp_runtime_invoke(ping_m, nullptr, nullptr, &exc);
            if (exc != nullptr) reuse_all_ok = false;
            if (GC_thread_is_registered() == 0 || !g_tls_thread.owns_gc_registration) reuse_all_ok = false;
        });
        w.join();
    }
    expect(reuse_all_ok && g_invoke_registered_ok.load() == kReuseRounds,
           "32 subsequent workers never inherit exited init-thread bypass and register cleanly");

    // 2. Borrowed external GC registration on a worker thread:
    //    External owner registers -> bridge invokes (must NOT cache borrowed registration) ->
    //    external owner unregisters while thread stays alive -> bridge invokes again and MUST
    //    re-register the thread before running managed code.
    bool borrowed_ok = true;
    g_invoke_registered_ok.store(0);
    {
        std::thread w([&]() {
            struct GC_stack_base sb;
            if (GC_get_stack_base(&sb) != GC_SUCCESS || GC_register_my_thread(&sb) != GC_SUCCESS) {
                borrowed_ok = false;
                return;
            }
            Il2CppException* exc = nullptr;
            il2cpp_runtime_invoke(ping_m, nullptr, nullptr, &exc);
            if (exc != nullptr || g_tls_thread.owns_gc_registration) {
                borrowed_ok = false;
                GC_unregister_my_thread();
                return;
            }
            // External owner unregisters while the OS thread continues running.
            GC_unregister_my_thread();
            if (GC_thread_is_registered() != 0) {
                borrowed_ok = false;
                return;
            }
            // Next invoke must NOT skip the Boehm check: it must register and take ownership.
            il2cpp_runtime_invoke(ping_m, nullptr, nullptr, &exc);
            if (exc != nullptr || GC_thread_is_registered() == 0 || !g_tls_thread.owns_gc_registration) {
                borrowed_ok = false;
            }
        });
        w.join();
    }
    expect(borrowed_ok && g_invoke_registered_ok.load() == 2,
           "borrowed external GC registration is never cached; re-registers after external unregister");

    // 3. Bridge-owned attach -> detach -> re-invoke lifecycle on the same OS thread.
    bool attach_detach_ok = true;
    g_invoke_registered_ok.store(0);
    {
        std::thread w([&]() {
            Il2CppThread* th = il2cpp_thread_attach(il2cpp_domain_get());
            if (!th || !th->owns_gc_registration || GC_thread_is_registered() == 0) {
                attach_detach_ok = false;
                return;
            }
            Il2CppException* exc = nullptr;
            il2cpp_runtime_invoke(ping_m, nullptr, nullptr, &exc);
            if (exc != nullptr) attach_detach_ok = false;

            il2cpp_thread_detach(th);
            if (th->owns_gc_registration || GC_thread_is_registered() != 0) {
                attach_detach_ok = false;
                return;
            }

            // Re-invoking on the same OS thread after detach re-registers cleanly.
            il2cpp_runtime_invoke(ping_m, nullptr, nullptr, &exc);
            if (exc != nullptr || !th->owns_gc_registration || GC_thread_is_registered() == 0) {
                attach_detach_ok = false;
            }
            il2cpp_thread_detach(th);
        });
        w.join();
    }
    expect(attach_detach_ok && g_invoke_registered_ok.load() == 2,
           "bridge-owned attach/detach/re-invoke lifecycle stays consistent");

    // 4. il2cpp_array_class_get() when element_class->desc == nullptr must not double-append "[]".
    {
        auto check_type_name = [](Il2CppClass* arr, const char* want_name, const char* want_full) {
            if (!arr) return false;
            const char* n = il2cpp_class_get_name(arr);
            char* tn = il2cpp_type_get_name(il2cpp_class_get_type(arr));
            const bool ok = n && tn && std::strcmp(n, want_name) == 0 && std::strcmp(tn, want_full) == 0;
            std::free(tn);
            return ok;
        };

        // Synthesized class with desc == nullptr and dyn->full_name empty (only dyn->name = "Byte").
        Il2CppClass* dyn_byte = alloc_dyn_class();
        dyn_byte->dyn->name = "Byte";
        dyn_byte->dyn->value_size = 1;
        Il2CppClass* byte_arr = il2cpp_array_class_get(dyn_byte, 1);
        expect(check_type_name(byte_arr, "Byte[]", "Byte[]"),
               "il2cpp_array_class_get(desc==null, name='Byte', rank=1) produces 'Byte[]' (not 'Byte[][]')");

        // Rank 2 on the same desc==nullptr class produces "Byte[,]" (not "Byte[,][,]").
        Il2CppClass* byte_arr2d = il2cpp_array_class_get(dyn_byte, 2);
        expect(check_type_name(byte_arr2d, "Byte[,]", "Byte[,]"),
               "il2cpp_array_class_get(desc==null, name='Byte', rank=2) produces 'Byte[,]'");

        // Jagged array over a dynamic array class appends one more "[]".
        Il2CppClass* byte_jagged = il2cpp_array_class_get(byte_arr, 1);
        expect(check_type_name(byte_jagged, "Byte[][]", "Byte[][]"),
               "il2cpp_array_class_get(Byte[], rank=1) produces 'Byte[][]'");

        // Synthesized class with desc == nullptr and dyn->full_name populated ("System.Byte").
        Il2CppClass* dyn_sys_byte = alloc_dyn_class();
        dyn_sys_byte->dyn->ns = "System";
        dyn_sys_byte->dyn->name = "Byte";
        dyn_sys_byte->dyn->full_name = "System.Byte";
        Il2CppClass* sys_byte_arr = il2cpp_array_class_get(dyn_sys_byte, 1);
        expect(check_type_name(sys_byte_arr, "Byte[]", "System.Byte[]"),
               "il2cpp_array_class_get(desc==null, full_name='System.Byte', rank=1) produces 'System.Byte[]'");

        // Null element class produces "Object[]" (not "Object[][]").
        Il2CppClass* null_arr = il2cpp_array_class_get(nullptr, 1);
        expect(check_type_name(null_arr, "Object[]", "Object[]"),
               "il2cpp_array_class_get(nullptr, rank=1) produces 'Object[]' (not 'Object[][]')");
    }

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}

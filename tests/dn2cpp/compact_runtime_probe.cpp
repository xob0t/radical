// Direct C++ runtime unit test linked against the real patched libdn2cpp_runtime.a + libdn2cpp_gc.a.
// Exercises:
//   1. Compact sorted registry & forwarder indexes (exact match, multiple rows with same name in
//      registry order, non-existent names, empty tables via -DTEST_EMPTY_TABLES=1, case-insensitive
//      fallback, UnityEngine facade -> UnityEngine.*Module forwarding).
//   2. Lazy constraint declarations (single & multi registration, duplicate type last-write-wins,
//      null-override semantics, lookup hit/miss, genericDef fallback).
//   3. Open-addressed Dn2CppStringInternPool (interning, IsInterned hit/miss, empty string, null
//      check, rehashing past initial capacity, identity preservation, GC rooting survival).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include <gc.h>
#include "dn2cpp.h"

// This standalone probe links the runtime statically. Count scalar new on the
// calling thread, including first-use initialization outside the managed heap.
static thread_local size_t native_allocations = 0;
void* operator new(size_t n) {
    ++native_allocations;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

Dn2CppString* make_str(const char* ascii) {
    return dn2cpp_string_from_utf8(ascii, static_cast<int32_t>(std::strlen(ascii)));
}

// Synthetic reflection rows & TypeInfos for the non-empty table mode.
Dn2CppTypeReflection make_refl(const char* asmName, int32_t token, const Dn2CppGenericTypeMetadata* gm = nullptr) {
    Dn2CppTypeReflection r{};
    r.assemblyName = asmName;
    r.metadataToken = token;
    r.genericMetadata = gm;
    return r;
}

#if !defined(TEST_EMPTY_TABLES)

Dn2CppTypeReflection r_alpha_a = make_refl("AsmA", 0x02000010);
Dn2CppTypeReflection r_dup_a1 = make_refl("AsmA", 0x02000020);
Dn2CppTypeReflection r_dup_a2 = make_refl("AsmA", 0x02000015);  // lower token, later in registry
Dn2CppTypeReflection r_dup_b = make_refl("AsmB", 0x02000030);
Dn2CppTypeReflection r_dup_c = make_refl("AsmC", 0x02000040);
Dn2CppTypeReflection r_fwd_target = make_refl("TargetAsm", 0x02000050);
Dn2CppTypeReflection r_fwd_target2 = make_refl("TargetAsm2", 0x02000051);
Dn2CppTypeReflection r_unity_comp = make_refl("UnityEngine.CoreModule", 0x02000060);
Dn2CppTypeReflection r_case_type = make_refl("AsmA", 0x02000070);

Dn2CppTypeInfo make_ti(const char* name, const Dn2CppTypeReflection* refl, int32_t flags = 0,
                       const Dn2CppTypeInfo* genDef = nullptr, const Dn2CppTypeInfo* const* genArgs = nullptr,
                       int32_t genArgCount = 0) {
    Dn2CppTypeInfo ti{};
    ti.name = name;
    ti.base = &dn2cpp_object_type;
    ti.genericDef = genDef;
    ti.genericArgs = genArgs;
    ti.instanceSize = 16;
    ti.flags = flags;
    ti.genericArgCount = genArgCount;
    ti.reflectionData = refl;
    return ti;
}

Dn2CppTypeInfo ti_alpha_a = make_ti("Demo.Alpha", &r_alpha_a);
Dn2CppTypeInfo ti_dup_a1 = make_ti("Demo.Dup", &r_dup_a1);
Dn2CppTypeInfo ti_dup_a2 = make_ti("Demo.Dup", &r_dup_a2);
Dn2CppTypeInfo ti_dup_b = make_ti("Demo.Dup", &r_dup_b);
Dn2CppTypeInfo ti_dup_c = make_ti("Demo.Dup", &r_dup_c);
Dn2CppTypeInfo ti_fwd_target = make_ti("Demo.Forwarded", &r_fwd_target);
Dn2CppTypeInfo ti_fwd_target2 = make_ti("Demo.Forwarded", &r_fwd_target2);
Dn2CppTypeInfo ti_unity_comp = make_ti("UnityEngine.FakeComponent", &r_unity_comp);
Dn2CppTypeInfo ti_case_type = make_ti("Demo.MixedCase", &r_case_type);

// Constraint-declaration test types: a generic method `Make<T>() where T : new()` on Demo.Holder,
// plus argument types whose publicDefaultConstructor flag comes purely from
// dn2cpp_register_constraint_declarations (consulted by dn2cpp_constraint_supplement).
Dn2CppMethodGenericParameter g_new_param[1] = {{"T", 16 /* DefaultConstructorConstraint */, nullptr, 0}};
Dn2CppTypeReflection r_arg_plain = make_refl("AsmA", 0x02000081);
Dn2CppTypeInfo ti_arg_ctor_single = make_ti("Demo.ArgSingle", &r_arg_plain);
Dn2CppTypeInfo ti_arg_override = make_ti("Demo.ArgOverride", &r_arg_plain);
Dn2CppTypeInfo ti_arg_null_override = make_ti("Demo.ArgNullOverride", &r_arg_plain);
Dn2CppTypeInfo ti_arg_miss = make_ti("Demo.ArgMiss", &r_arg_plain);
Dn2CppTypeInfo ti_arg_gendef_base =
    make_ti("Demo.ArgGen`1", &r_arg_plain, DN2CPP_TF_GENERICDEF, &ti_arg_gendef_base, nullptr, 1);
const Dn2CppTypeInfo* g_arg_gen_args[1] = {&dn2cpp_int32_type};
Dn2CppTypeInfo ti_arg_gen_closed =
    make_ti("Demo.ArgGen`1[System.Int32]", &r_arg_plain, 0, &ti_arg_gendef_base, g_arg_gen_args, 1);

const Dn2CppTypeInfo* g_m_single_args[1] = {&ti_arg_ctor_single};
const Dn2CppTypeInfo* g_m_override_args[1] = {&ti_arg_override};
const Dn2CppTypeInfo* g_m_null_args[1] = {&ti_arg_null_override};
const Dn2CppTypeInfo* g_m_miss_args[1] = {&ti_arg_miss};
const Dn2CppTypeInfo* g_m_gen_args[1] = {&ti_arg_gen_closed};

extern Dn2CppTypeInfo ti_holder;

Dn2CppMethodInfo make_gen_method_row(const Dn2CppTypeInfo* const* closedArgs) {
    Dn2CppMethodInfo mi{};
    mi.name = "Make";
    mi.declaringType = &ti_holder;
    mi.returnType = &dn2cpp_void_type;
    mi.attrs = DN2CPP_MTHA_PUBLIC | DN2CPP_MTHA_STATIC | DN2CPP_MTHA_GENERIC;
    mi.vtableSlot = -1;
    mi.genericParamCount = 1;
    mi.genericArgs = closedArgs;
    mi.metadataToken = 0x06000001;
    mi.genericParameters = g_new_param;
    return mi;
}

Dn2CppMethodInfo g_holder_methods[6] = {
    make_gen_method_row(nullptr),
    make_gen_method_row(g_m_single_args),
    make_gen_method_row(g_m_override_args),
    make_gen_method_row(g_m_null_args),
    make_gen_method_row(g_m_miss_args),
    make_gen_method_row(g_m_gen_args),
};

Dn2CppTypeReflection make_holder_refl() {
    Dn2CppTypeReflection r = make_refl("AsmA", 0x02000080);
    r.methods = g_holder_methods;
    r.methodCount = 6;
    return r;
}

Dn2CppTypeReflection r_holder = make_holder_refl();
Dn2CppTypeInfo ti_holder = make_ti("Demo.Holder", &r_holder);

const char* const kLiteralNames[] = {
    "Demo.Dup",                    // ~0
    "Demo.Alpha",                  // ~1
    "UnityEngine.FakeComponent",   // ~2
    "Demo.Forwarded",              // ~3
    "Demo.MixedCase",              // ~4
    "Demo.Holder",                 // ~5
};

const Dn2CppTypeForwarder kForwarders[] = {
    {"Demo.Forwarded", "FacadeA", "TargetAsm", 1, true},
    {"Demo.Zeta", "FacadeA", "TargetAsm", 1, true},
    {"Demo.Forwarded", "FacadeB", "TargetAsm2", 1, true},
    {"Demo.Forwarded", "FacadeA", "TargetAsm2", 0, true},  // lower rank than row 0
};

#endif

}  // namespace

// Define the link-time runtime tables normally emitted by the transpiler.
const Dn2CppVirtualMethodTarget* const dn2cpp_virtual_method_targets[] = {nullptr};
const int32_t dn2cpp_virtual_method_target_count = 0;
const Dn2CppGvmRowDispatch dn2cpp_gvm_row_dispatch[] = {{}};
const int32_t dn2cpp_gvm_row_dispatch_count = 0;
const Dn2CppDelegateReflEntry dn2cpp_delegate_refl_registry[] = {{}};
const int32_t dn2cpp_delegate_refl_registry_count = 0;
const Dn2CppItfImplSlots dn2cpp_itf_impl_slots[] = {{}};
const int32_t dn2cpp_itf_impl_slot_count = 0;
const Dn2CppRenamedSlotBody dn2cpp_renamed_slot_bodies[] = {{}};
const int32_t dn2cpp_renamed_slot_body_count = 0;
const Dn2CppRuntimeTemplate* const dn2cpp_runtime_templates = nullptr;
const int32_t dn2cpp_runtime_template_count = 0;
const Dn2CppTypeBind dn2cpp_type_binds[] = {{}};
const int32_t dn2cpp_type_bind_count = 0;
const int32_t dn2cpp_exception_get_message_slot = -1;
const Dn2CppBclMessage dn2cpp_bcl_messages[] = {{}};
const int32_t dn2cpp_bcl_message_count = 0;
const Dn2CppAssemblyRegEntry dn2cpp_assembly_registry[] = {{}};
const int32_t dn2cpp_assembly_registry_count = 0;
const Dn2CppMetadataImage dn2cpp_metadata_image = {};
const void* const dn2cpp_metadata_blocks[] = {nullptr};
const std::size_t dn2cpp_metadata_block_count = 0;
bool dn2cpp_argument_exception_store(Dn2CppObject*, Dn2CppString*, Dn2CppObject*) { return false; }
bool dn2cpp_object_disposed_exception_store(Dn2CppObject*, Dn2CppString*) { return false; }

// Define the link-time type registry globals consumed by libdn2cpp_runtime.a.
#if defined(TEST_EMPTY_TABLES)
const Dn2CppTypeRegEntry dn2cpp_type_registry[] = {{0, 0, nullptr}};
const Dn2CppTypeRegistryInfo dn2cpp_type_registry_info = {0, 0, nullptr, "", nullptr, nullptr, 0};
#else
// Deliberately unsorted with multiple rows sharing "Demo.Dup" and "Demo.Forwarded".
const Dn2CppTypeRegEntry dn2cpp_type_registry[] = {
    {~0, 1u, &ti_dup_c},       // index 0: Demo.Dup in AsmC
    {~4, 1u, &ti_case_type},   // index 1: Demo.MixedCase in AsmA
    {~0, 1u, &ti_dup_a1},      // index 2: Demo.Dup in AsmA (token 0x20)
    {~2, 1u, &ti_unity_comp},  // index 3: UnityEngine.FakeComponent in UnityEngine.CoreModule
    {~3, 1u, &ti_fwd_target2}, // index 4: Demo.Forwarded in TargetAsm2
    {~1, 1u, &ti_alpha_a},     // index 5: Demo.Alpha in AsmA
    {~0, 1u, &ti_dup_b},       // index 6: Demo.Dup in AsmB
    {~3, 1u, &ti_fwd_target},  // index 7: Demo.Forwarded in TargetAsm
    {~0, 1u, &ti_dup_a2},      // index 8: Demo.Dup in AsmA (token 0x15 < 0x20)
    {~5, 1u, &ti_holder},      // index 9: Demo.Holder in AsmA
};
const Dn2CppTypeRegistryInfo dn2cpp_type_registry_info = {
    static_cast<int32_t>(sizeof(dn2cpp_type_registry) / sizeof(dn2cpp_type_registry[0])),
    static_cast<int32_t>(sizeof(kForwarders) / sizeof(kForwarders[0])),
    kForwarders,
    "",
    kLiteralNames,
    nullptr,
    0,
};
#endif

namespace {

#if !defined(TEST_EMPTY_TABLES)
bool try_make_generic_method_passes(const Dn2CppTypeInfo* arg) {
    auto* def_m = static_cast<Dn2CppMethodRef*>(dn2cpp_alloc(sizeof(Dn2CppMethodRef)));
    def_m->type = &dn2cpp_methodinfo_type;
    def_m->method = &g_holder_methods[0];
    def_m->reflectedType = &ti_holder;
    def_m->isGenericDefView = 1;
    Dn2CppArrayRef* args = dn2cpp_newarr_ref(1);
    dn2cpp_gc_store_ref(&args->data[0], reinterpret_cast<Dn2CppObject*>(dn2cpp_get_type_from_handle(arg)));
    try {
        Dn2CppMethodRef* closed = dn2cpp_methodref_make_generic(def_m, args);
        return closed != nullptr;
    } catch (Dn2CppException&) {
        return false;
    }
}
#endif

// Intern table growth allocates a replacement before releasing the old slots.
// Exercise both a small size class across free-list refills and large blocks.
void test_pinned_accounting() {
    for (size_t size : {size_t(512), size_t(16384)}) {
        const auto before = GC_get_non_gc_bytes();
        void* blocks[24]{};
        size_t bytes = 0;
        for (void*& block : blocks) {
            block = dn2cpp_alloc_pinned(size);
            bytes += GC_size(block);
        }
        expect(GC_get_non_gc_bytes() == before + bytes,
               "pinned allocation counts each block at its actual size");
        for (void* block : blocks) dn2cpp_free_pinned(block);
        expect(GC_get_non_gc_bytes() == before, "pinned frees restore the baseline");
    }
}

void test_string_intern_pool() {
    // 1. IsInterned miss before pool is ever populated (zero-capacity fast path).
    Dn2CppString* probe_miss = make_str("never-interned-yet");
    const size_t gc_before = GC_get_total_bytes();
    const size_t native_before = native_allocations;
    auto* miss = dn2cpp_string_is_interned(probe_miss);
    const bool no_alloc = native_allocations == native_before && GC_get_total_bytes() == gc_before;
    expect(miss == nullptr, "IsInterned returns nullptr on empty pool");
    expect(no_alloc, "first empty IsInterned lookup avoids native and pinned allocations");

    // 2. Null checks throw ArgumentNullException.
    bool caught_intern_null = false;
    try {
        dn2cpp_string_intern(nullptr);
    } catch (Dn2CppException&) {
        caught_intern_null = true;
    }
    bool caught_is_interned_null = false;
    try {
        dn2cpp_string_is_interned(nullptr);
    } catch (Dn2CppException&) {
        caught_is_interned_null = true;
    }
    expect(caught_intern_null && caught_is_interned_null, "Intern/IsInterned(nullptr) throw");

    // 3. Empty string handling (both u"" and null chars with length == 0).
    Dn2CppString* empty1 = make_str("");
    Dn2CppString* empty2 = static_cast<Dn2CppString*>(dn2cpp_alloc(sizeof(Dn2CppString)));
    empty2->type = &dn2cpp_string_type;
    empty2->length = static_cast<Dn2CppLength>(0);
    empty2->chars = nullptr;
    Dn2CppString* interned_empty = dn2cpp_string_intern(empty1);
    expect(interned_empty == empty1, "Intern(empty1) returns empty1");
    expect(dn2cpp_string_is_interned(empty2) == empty1, "IsInterned(empty2 with null chars) returns empty1");
    expect(dn2cpp_string_intern(empty2) == empty1, "Intern(empty2) preserves empty1 identity");

    // 4. Exact identity preservation on equal-content distinct strings.
    Dn2CppString* s1 = make_str("hello-intern");
    Dn2CppString* s2 = make_str("hello-intern");
    expect(s1 != s2, "two distinct Dn2CppString instances created");
    expect(dn2cpp_string_is_interned(s1) == nullptr, "IsInterned misses before Intern");
    expect(dn2cpp_string_intern(s1) == s1, "Intern(s1) returns s1");
    expect(dn2cpp_string_is_interned(s2) == s1, "IsInterned(s2) returns s1");
    expect(dn2cpp_string_intern(s2) == s1, "Intern(s2) returns s1");

    // 5. Rehash stress past multiple doublings (64 -> 128 -> 256 -> 512 -> 1024) + GC rooting.
    constexpr int kCount = 700;
    std::vector<uintptr_t> expected_addrs(kCount);
    for (int i = 0; i < kCount; ++i) {
        std::string txt = "intern-key-" + std::to_string(i) + "-" + std::to_string((i * 2654435761u) & 0xFFFFu);
        Dn2CppString* fresh = make_str(txt.c_str());
        if (dn2cpp_string_is_interned(fresh) != nullptr) {
            expect(false, "fresh unique string unexpectedly already interned");
            return;
        }
        Dn2CppString* res = dn2cpp_string_intern(fresh);
        if (res != fresh) {
            expect(false, "first Intern of fresh unique string did not return itself");
            return;
        }
        expected_addrs[i] = reinterpret_cast<uintptr_t>(res);
    }

    // Force multiple garbage collections with NO live stack/heap refs outside the pinned intern slot table.
    for (int g = 0; g < 3; ++g) {
        void* junk = dn2cpp_alloc(4096);
        (void)junk;
        dn2cpp_gc_collect();
    }

    bool all_survived = true;
    for (int i = 0; i < kCount; ++i) {
        std::string txt = "intern-key-" + std::to_string(i) + "-" + std::to_string((i * 2654435761u) & 0xFFFFu);
        Dn2CppString* copy = make_str(txt.c_str());
        Dn2CppString* found = dn2cpp_string_is_interned(copy);
        Dn2CppString* again = dn2cpp_string_intern(copy);
        if (found == nullptr || again != found || reinterpret_cast<uintptr_t>(found) != expected_addrs[i]) {
            all_survived = false;
            break;
        }
    }
    expect(all_survived, "all 700 interned strings survived multi-rehash + 3 GC collections with exact identity");
}

}  // namespace

int main() {
    dn2cpp_runtime_init();
    test_pinned_accounting();

#if defined(TEST_EMPTY_TABLES)
    // Empty registry & forwarder tables: every lookup must cleanly return nullptr without crashing.
    expect(dn2cpp_type_get_by_name(make_str("Demo.Alpha, AsmA"), 0, 0, "AsmA") == nullptr,
           "empty registry: exact lookup returns nullptr");
    expect(dn2cpp_type_get_by_name(make_str("demo.alpha, AsmA"), 0, 1, "AsmA") == nullptr,
           "empty registry: case-insensitive lookup returns nullptr");
    expect(dn2cpp_type_get_by_name(make_str("UnityEngine.FakeComponent, UnityEngine"), 0, 0, "AsmA") == nullptr,
           "empty registry: UnityEngine facade lookup returns nullptr");
    expect(dn2cpp_assembly_get_type("AsmA", make_str("Demo.Alpha"), 0, 0) == nullptr,
           "empty registry: Assembly.GetType returns nullptr");
    test_string_intern_pool();
    std::printf("COMPACT_RUNTIME_PROBE_EMPTY_OK\n");
#else
    // 1. Compact sorted registry lookup: exact match, multi-row same-name in registry order, non-existent, ignoreCase.
    Dn2CppType* t_alpha = dn2cpp_type_get_by_name(make_str("Demo.Alpha, AsmA"), 0, 0, "AsmA");
    expect(t_alpha && t_alpha->typeInfo == &ti_alpha_a, "exact match Demo.Alpha in AsmA");

    Dn2CppType* t_dup_a = dn2cpp_type_get_by_name(make_str("Demo.Dup, AsmA"), 0, 0, "AsmA");
    Dn2CppType* t_dup_b = dn2cpp_type_get_by_name(make_str("Demo.Dup, AsmB"), 0, 0, "AsmA");
    Dn2CppType* t_dup_c = dn2cpp_type_get_by_name(make_str("Demo.Dup, AsmC"), 0, 0, "AsmA");
    expect(t_dup_a && t_dup_a->typeInfo == &ti_dup_a2, "same-name Demo.Dup in AsmA picks lower metadataToken");
    expect(t_dup_b && t_dup_b->typeInfo == &ti_dup_b, "same-name Demo.Dup in AsmB resolves correctly");
    expect(t_dup_c && t_dup_c->typeInfo == &ti_dup_c, "same-name Demo.Dup in AsmC resolves correctly");

    // Non-existent names: before first, between, after last, prefix/suffix.
    expect(dn2cpp_type_get_by_name(make_str("AAA.BeforeFirst, AsmA"), 0, 0, "AsmA") == nullptr, "miss before first");
    expect(dn2cpp_type_get_by_name(make_str("Demo.Between, AsmA"), 0, 0, "AsmA") == nullptr, "miss between entries");
    expect(dn2cpp_type_get_by_name(make_str("ZZZ.AfterLast, AsmA"), 0, 0, "AsmA") == nullptr, "miss after last");
    expect(dn2cpp_type_get_by_name(make_str("Demo.Alph, AsmA"), 0, 0, "AsmA") == nullptr, "miss prefix");
    expect(dn2cpp_type_get_by_name(make_str("Demo.AlphaExtra, AsmA"), 0, 0, "AsmA") == nullptr, "miss suffix");

    // Case-insensitive fallback.
    Dn2CppType* t_ci = dn2cpp_type_get_by_name(make_str("demo.mixedcase, AsmA"), 0, 1, "AsmA");
    expect(t_ci && t_ci->typeInfo == &ti_case_type, "case-insensitive registry lookup finds Demo.MixedCase");
    expect(dn2cpp_type_get_by_name(make_str("demo.mixedcase, AsmA"), 0, 0, "AsmA") == nullptr,
           "case-sensitive lookup rejects wrong case");

    // 2. Compact sorted forwarders lookup (multiple rows with same name, rank tie-break, ignoreCase, miss).
    Dn2CppType* t_fwd_a = dn2cpp_type_get_by_name(make_str("Demo.Forwarded, FacadeA"), 0, 0, "AsmA");
    Dn2CppType* t_fwd_b = dn2cpp_type_get_by_name(make_str("Demo.Forwarded, FacadeB"), 0, 0, "AsmA");
    Dn2CppType* t_fwd_ci = dn2cpp_type_get_by_name(make_str("demo.forwarded, FacadeB"), 0, 1, "AsmA");
    expect(t_fwd_a && t_fwd_a->typeInfo == &ti_fwd_target, "forwarder FacadeA -> TargetAsm (highest rank)");
    expect(t_fwd_b && t_fwd_b->typeInfo == &ti_fwd_target2, "forwarder FacadeB -> TargetAsm2");
    expect(t_fwd_ci && t_fwd_ci->typeInfo == &ti_fwd_target2, "case-insensitive forwarder lookup");
    expect(dn2cpp_type_get_by_name(make_str("Demo.Missing, FacadeA"), 0, 0, "AsmA") == nullptr, "forwarder miss");

    // 3. UnityEngine facade forwarding to UnityEngine.*Module when no explicit forwarder row exists.
    Dn2CppType* t_unity = dn2cpp_type_get_by_name(make_str("UnityEngine.FakeComponent, UnityEngine"), 0, 0, "AsmA");
    Dn2CppType* t_unity_ci = dn2cpp_type_get_by_name(make_str("unityengine.fakecomponent, UnityEngine"), 0, 1, "AsmA");
    expect(t_unity && t_unity->typeInfo == &ti_unity_comp, "UnityEngine facade resolves to UnityEngine.CoreModule");
    expect(t_unity_ci && t_unity_ci->typeInfo == &ti_unity_comp, "case-insensitive UnityEngine facade resolves");
    expect(dn2cpp_type_get_by_name(make_str("UnityEngine.MissingComp, UnityEngine"), 0, 0, "AsmA") == nullptr,
           "UnityEngine facade miss returns nullptr");

    // 4. Lazy constraint declarations: single & multi registration, duplicate last-write-wins,
    //    null metadata override, genericDef fallback, and miss.
    static Dn2CppGenericTypeMetadata meta_has_ctor = {nullptr, 0, nullptr, nullptr, 0, true, true, false};
    static Dn2CppGenericTypeMetadata meta_no_ctor = {nullptr, 0, nullptr, nullptr, 0, true, false, false};

    // Before any registration: constraint supplement misses (so Make<T> rejects all args lacking ctor metadata).
    expect(!try_make_generic_method_passes(&ti_arg_ctor_single),
           "before constraint registration, ArgSingle fails new() constraint");

    // Span 1: ArgSingle=true, ArgOverride=false, ArgNullOverride=true, ArgGen`1=true.
    static const Dn2CppConstraintDeclaration span1[] = {
        {&ti_arg_ctor_single, &meta_has_ctor},
        {&ti_arg_override, &meta_no_ctor},
        {&ti_arg_null_override, &meta_has_ctor},
        {&ti_arg_gendef_base, &meta_has_ctor},
    };
    dn2cpp_register_constraint_declarations(span1, 4);
    expect(try_make_generic_method_passes(&ti_arg_ctor_single), "span1 hit: ArgSingle passes new()");
    expect(!try_make_generic_method_passes(&ti_arg_override), "span1 hit: ArgOverride=false fails new()");
    expect(try_make_generic_method_passes(&ti_arg_null_override), "span1 hit: ArgNullOverride=true passes new()");
    expect(try_make_generic_method_passes(&ti_arg_gen_closed), "genericDef fallback: ArgGen<int> hits ArgGen`1");
    expect(!try_make_generic_method_passes(&ti_arg_miss), "unregistered ArgMiss fails new()");

    // Span 2: overrides ArgOverride -> true (last-write-wins across spans and within span),
    // and overrides ArgNullOverride -> nullptr.
    static const Dn2CppConstraintDeclaration span2[] = {
        {&ti_arg_override, &meta_no_ctor},
        {&ti_arg_override, &meta_has_ctor},
        {&ti_arg_null_override, nullptr},
    };
    dn2cpp_register_constraint_declarations(span2, 3);
    expect(try_make_generic_method_passes(&ti_arg_override),
           "multi-span + intra-span duplicate last-write-wins: ArgOverride now passes new()");
    expect(!try_make_generic_method_passes(&ti_arg_null_override),
           "null-metadata override clears prior supplement for ArgNullOverride");
    expect(try_make_generic_method_passes(&ti_arg_ctor_single),
           "unrelated span1 entry ArgSingle preserved after rebuild");

    // 5. Open-addressed Dn2CppStringInternPool.
    test_string_intern_pool();
    std::printf("COMPACT_RUNTIME_PROBE_OK\n");
#endif

    return g_failures ? 1 : 0;
}

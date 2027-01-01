// Radical <-> dn2cpp C ABI Bridge (MIT License).
// Included as the RuntimeHeader by dn2cpp's RadicalBackend; bridges dn2cpp's
// runtime metadata, GC, and generated code to Radical's il2cpp_api.h surface.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "dn2cpp.h"

#if defined(_WIN32) && defined(RADICAL_DN2CPP_BUILD_DLL)
#define RADICAL_DN2CPP_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define RADICAL_DN2CPP_EXPORT __attribute__((visibility("default")))
#else
#define RADICAL_DN2CPP_EXPORT
#endif

#if defined(__GNUC__) || defined(__clang__)
#define RADICAL_DN2CPP_COLD_NOINLINE __attribute__((noinline, cold))
#define RADICAL_DN2CPP_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define RADICAL_DN2CPP_COLD_NOINLINE
#define RADICAL_DN2CPP_UNLIKELY(x) (x)
#endif

// Explicit hidden visibility for generated per-icall cache slots (`_rad_icall_<id>`) on ELF targets
// so declarations inside `#pragma GCC visibility push(hidden)` (generated.h inline bodies), split
// body TUs, and metadata TU definitions match without visibility warnings or GOT indirection.
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__) && (defined(__GNUC__) || defined(__clang__))
#define RADICAL_DN2CPP_ICALL_SLOT_VIS __attribute__((visibility("hidden")))
#else
#define RADICAL_DN2CPP_ICALL_SLOT_VIS
#endif

// Fast-path load ordering for shared per-icall cache slots (`_rad_icall_<id>`):
// - On PS Vita / ARM, all icall targets are static immutable `.text` addresses (direct C++
//   implementations, `Timed<F>::call`, or static `stubs_arm.S` thunks). Every entry point that
//   reads `bind_all()`-initialized state (`radical_stub_called`, `radical_icall_entered`,
//   `implementation`, `Timed<F>::call`) executes `std::atomic_thread_fence(memory_order_acquire)`,
//   which synchronizes-with `dn2cpp_radical_resolve_icall_slot`'s release store via the relaxed
//   slot load (C++17 [atomics.fences]/2). Thus normal implemented icalls pay zero `dmb ish` while
//   remaining race-free even for early module-initializer workers started before `icalls::bind_all()`.
// - On x86/x86-64 (and other targets with dynamically emitted JIT thunks), `memory_order_acquire`
//   compiles to a plain MOV with zero barrier cost and orders JIT thunk code/table publication.
#if defined(__vita__) || defined(__arm__)
#define RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER std::memory_order_relaxed
#else
#define RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER std::memory_order_acquire
#endif

// Forward declarations matching runtime/scripting/il2cpp_api.h.
struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct Il2CppType;
struct MethodInfo;
struct FieldInfo;
struct Il2CppObject;
struct Il2CppString;
struct Il2CppArray;
struct Il2CppException;
struct Il2CppThread;
struct Il2CppReflectionType;

typedef void (*Il2CppMethodPointer)();
typedef uint16_t Il2CppChar;
#if defined(_WIN32)
typedef wchar_t Il2CppNativeChar;
#else
typedef char Il2CppNativeChar;
#endif

struct Il2CppStackFrameInfo {
    const MethodInfo* method;
    uintptr_t raw_ip;
    int sourceCodeLineNumber;
    int ilOffset;
    const char* filePath;
};
typedef void (*Il2CppFrameWalkFunc)(const Il2CppStackFrameInfo* info, void* user_data);
typedef const Il2CppNativeChar* (*Il2CppSetFindPlugInCallback)(const Il2CppNativeChar*);
typedef void (*Il2CppLogCallback)(const char*);
typedef void* Il2CppGCHandle;

// Read-only C-heap memory breakdown reported by the dn2cpp bridge (runtime/dn2cpp/dn2cpp_radical.cpp).
// Mirrors RadicalDn2CppBridgeMemoryStats in runtime/scripting/il2cpp_api.h.
struct RadicalDn2CppBridgeMemoryStats {
    uint64_t static_classes_bytes;
    uint64_t static_tables_bytes;
    uint64_t lazy_members_bytes;
    uint64_t dynamic_meta_bytes;
    uint64_t icalls_bytes;
    uint64_t total_bytes;
    uint64_t total_blocks;
    uint32_t static_class_count;
    uint32_t dynamic_class_count;
    uint32_t loaded_field_classes;
    uint32_t loaded_method_classes;
};

// ---------------------------------------------------------------------------
// Static Descriptors Emitted by RadicalBackend (tools/dn2cpp-radical)
// ---------------------------------------------------------------------------

struct RadicalTypeDesc {
    const Dn2CppTypeInfo* ti;
    const char* full_name;
    const RadicalTypeDesc* element_type;  // non-null for SZArray (0x1d), MDArray (0x14), Pointer (0x0f)
    uint8_t type_enum;                    // ECMA-335 Il2CppTypeEnum (0x01..0x1e)
    uint8_t array_rank;                   // 1 for SZArray, rank for MDArray, 0 otherwise
    bool byref;
};

constexpr uint32_t kRadicalInvalidFieldOffset = 0xffffffffu;

struct RadicalFieldDesc {
    const char* name;
    const RadicalTypeDesc* type;
    void* (*static_addr_fn)();   // non-null for static/thread-static fields with emitted storage
    const Dn2CppTypeInfo* const* custom_attrs;
    uint32_t offset;             // instance: byte offset (boxed offset for value types); kRadicalInvalidFieldOffset if unavailable/static
    uint16_t flags;              // ECMA-335 FieldAttributes
    uint16_t custom_attr_count;
};

constexpr uint8_t kRadicalDirectNone = 0u;   // dn2cpp invoker thunk
constexpr uint8_t kRadicalDirectVoid0 = 1u;  // direct void(*)(Dn2CppObject*) ref-type 0-arg instance body
constexpr uint8_t kRadicalDirectBool0 = 2u;  // direct int32_t(*)(Dn2CppObject*) ref-type 0-arg bool instance body
constexpr uint8_t kRadicalDirectObj0 = 3u;   // direct Dn2CppObject*(*)(Dn2CppObject*) ref-type 0-arg ref-return instance body

struct RadicalMethodDesc {
    const char* name;
    const RadicalTypeDesc* return_type;
    const RadicalTypeDesc* const* param_types;
    void* invoker;               // dn2cpp invoker thunk (direct_kind == 0), or direct body pointer (direct_kind != 0)
    uint16_t param_count;
    uint16_t flags;              // ECMA-335 MethodAttributes
    uint16_t iflags;             // ECMA-335 MethodImplAttributes
    uint8_t is_instance;
    uint8_t direct_kind;         // kRadicalDirect* (0=thunk, 1=void0, 2=bool0, 3=obj0)
};

struct RadicalClassDesc {
    const Dn2CppTypeInfo* ti;
    const char* namespaze;
    const char* name;
    const char* full_name;       // IL2CPP-style full name ('/' for nested)
    const char* clr_full_name;   // CLR/MS-NRBF full name when distinct from full_name, else nullptr
    const Dn2CppTypeInfo* parent_ti;
    const Dn2CppTypeInfo* declaring_ti;
    const RadicalTypeDesc* byval_type;
    const RadicalTypeDesc* enum_basetype;
    const RadicalFieldDesc* fields;
    const RadicalMethodDesc* methods;
    void (*cctor_ensure)();
    const std::atomic<int8_t>* cctor_done;  // dn2cpp's own X__done flag (released only after .cctor finishes), or nullptr
    int32_t instance_size;
    int32_t value_size;
    uint32_t il_flags;           // ECMA-335 TypeAttributes
    uint32_t field_count;
    uint32_t method_count;
    uint16_t value_align;
    uint16_t assembly_index;     // index into RadicalModuleRegistration::assemblies
    bool is_valuetype;
    bool is_enum;
    bool is_abstract;
    bool is_generic;
};

static_assert(sizeof(void*) == 4 || sizeof(void*) == 8, "Unexpected pointer width");
static_assert(sizeof(RadicalTypeDesc) == (sizeof(void*) == 4 ? 16u : 32u));
static_assert(sizeof(RadicalFieldDesc) == (sizeof(void*) == 4 ? 24u : 40u));
static_assert(sizeof(RadicalMethodDesc) == (sizeof(void*) == 4 ? 24u : 40u));
static_assert(sizeof(RadicalClassDesc) == (sizeof(void*) == 4 ? 80u : 136u));

struct RadicalAssemblyDesc {
    const char* assembly_name;   // e.g. "Assembly-CSharp"
    const char* image_name;      // e.g. "Assembly-CSharp.dll"
    const RadicalClassDesc* const* classes;
    uint32_t class_count;
};

struct RadicalModuleRegistration {
    const RadicalAssemblyDesc* const* assemblies;
    uint32_t assembly_count;
    void (*init_runtime)();          // runs dn2cpp InitCalls + module cctors
    void (*reset_thread_statics)();  // zeros generated scalar thread_local [ThreadStatic] slots on detach
    int32_t (*stream_read)(Dn2CppObject* stream, Dn2CppArrayN* buf, int32_t offset, int32_t count);
    void (*stream_write)(Dn2CppObject* stream, Dn2CppArrayN* buf, int32_t offset, int32_t count);
    const Dn2CppTypeInfo* serialization_exception_ti;
    // System.ExecutionEngineException, what il2cpp_runtime_invoke raises for a method without an invoker; null in a
    // module generated before it was rooted (System.Exception is raised then).
    const Dn2CppTypeInfo* execution_engine_exception_ti;
};

// Called by generated epilogue inside il2cpp_init().
extern "C" void dn2cpp_radical_register_module(const RadicalModuleRegistration* reg);
extern "C" const RadicalModuleRegistration* dn2cpp_radical_get_module_reg();

// Called by generated RadicalCallIntrinsics sites for UnityEngine.* / game InternalCalls.
extern "C" void* dn2cpp_radical_resolve_icall(const char* name);

// Cold out-of-line slow path for shared per-icall cache slots emitted by RadicalCallIntrinsics.
// Fast path at every callsite loads `*slot` with RADICAL_DN2CPP_ICALL_SLOT_LOAD_ORDER
// (`memory_order_relaxed` on Vita/ARM, eliminating ARMv7 DMB ISH and inline resolve/throw code;
// `memory_order_acquire` on x86-64/other) and calls this helper only when `*slot == nullptr`.
//
// Memory-ordering soundness (C++17 + ARMv7 Cortex-A9):
// - Concurrent fast-path loads and slow-path release stores access the same `std::atomic<void*>`
//   slot, so slot reads/writes are race-free atomic operations.
// - On Vita/ARM, there are no dynamically generated JIT thunks: implemented icalls bind directly
//   to immutable `.text` functions, and every wrapper/thunk reading `bind_all()`-initialized state
//   (`Timed<F>::call`, `radical_stub_called`, `radical_icall_entered`, `implementation`) executes
//   `std::atomic_thread_fence(std::memory_order_acquire)` on entry. By C++17 [atomics.fences]/2,
//   `slot->store(p, release)` synchronizes-with that acquire fence across the relaxed slot load,
//   which transitively orders `il2cpp_add_internal_call` and all `bind_all()` backing-table writes
//   even for an early module-initializer worker, with zero `dmb ish` on normal implemented icalls.
extern "C" RADICAL_DN2CPP_COLD_NOINLINE void* dn2cpp_radical_resolve_icall_slot(
    std::atomic<void*>* slot, const char* name);

// Clean-room MS-NRBF BinaryFormatter entry points (runtime/dn2cpp/dn2cpp_nrbf.cpp).
extern "C" void dn2cpp_radical_bf_serialize(Dn2CppObject* stream, Dn2CppObject* graph);
extern "C" Dn2CppObject* dn2cpp_radical_bf_deserialize(Dn2CppObject* stream);

// Provided by generated epilogue (generated.cpp).
extern "C" void dn2cpp_radical_bootstrap_generated();

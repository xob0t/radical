// The IL2CPP embedding API, as function pointers.
//
// On PC these come from the game's own GameAssembly.dll by name; on the Vita they are linked
// from the dn2cpp runtime (runtime/dn2cpp, hosts/vita/il2cpp_static.cpp). The types are opaque here on purpose: Radical holds no
// copy of Unity's libil2cpp headers. Object layouts we rely on are in managed.h, each with
// the check that proves it at run time.
#pragma once

#include <cstddef>
#include <cstdint>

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

// Read-only C-heap memory breakdown reported by optional hook radical_dn2cpp_bridge_memory_stats
// (zeroed when running against a shipped Unity libil2cpp GameAssembly.dll).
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

// METHOD_IMPL_ATTRIBUTE_INTERNAL_CALL, from ECMA-335 II.23.1.11.
constexpr uint32_t kMethodImplInternalCall = 0x1000;
// FIELD_ATTRIBUTE_STATIC, ECMA-335 II.23.1.5.
constexpr int kFieldStatic = 0x0010;
// More FieldAttributes and TypeAttributes, ECMA-335 II.23.1.5 and II.23.1.15.
constexpr int kFieldAccessMask = 0x0007;
constexpr int kFieldPublic = 0x0006;
constexpr int kFieldInitOnly = 0x0020;
constexpr int kFieldLiteral = 0x0040;
constexpr int kFieldNotSerialized = 0x0080;
constexpr int kTypeSerializable = 0x2000;

// Element types, ECMA-335 II.23.1.16.
enum Il2CppTypeEnum : int {
    IL2CPP_TYPE_VOID = 0x01,
    IL2CPP_TYPE_BOOLEAN = 0x02,
    IL2CPP_TYPE_CHAR = 0x03,
    IL2CPP_TYPE_I1 = 0x04,
    IL2CPP_TYPE_U1 = 0x05,
    IL2CPP_TYPE_I2 = 0x06,
    IL2CPP_TYPE_U2 = 0x07,
    IL2CPP_TYPE_I4 = 0x08,
    IL2CPP_TYPE_U4 = 0x09,
    IL2CPP_TYPE_I8 = 0x0a,
    IL2CPP_TYPE_U8 = 0x0b,
    IL2CPP_TYPE_R4 = 0x0c,
    IL2CPP_TYPE_R8 = 0x0d,
    IL2CPP_TYPE_STRING = 0x0e,
    IL2CPP_TYPE_PTR = 0x0f,
    IL2CPP_TYPE_BYREF = 0x10,
    IL2CPP_TYPE_VALUETYPE = 0x11,
    IL2CPP_TYPE_CLASS = 0x12,
    IL2CPP_TYPE_VAR = 0x13,
    IL2CPP_TYPE_ARRAY = 0x14,
    IL2CPP_TYPE_GENERICINST = 0x15,
    IL2CPP_TYPE_TYPEDBYREF = 0x16,
    IL2CPP_TYPE_I = 0x18,
    IL2CPP_TYPE_U = 0x19,
    IL2CPP_TYPE_FNPTR = 0x1b,
    IL2CPP_TYPE_OBJECT = 0x1c,
    IL2CPP_TYPE_SZARRAY = 0x1d,
    IL2CPP_TYPE_MVAR = 0x1e,
};

// X(return type, name, parameters, required)
#define RADICAL_IL2CPP_FUNCTIONS(X)                                                                  \
    X(int, il2cpp_init, (const char* domain_name), true)                                             \
    X(void, il2cpp_set_data_dir, (const char* data_path), true)                                      \
    X(void, il2cpp_set_config_dir, (const char* config_path), true)                                  \
    X(void, il2cpp_set_config, (const char* executable_path), true)                                  \
    X(void, il2cpp_set_commandline_arguments, (int argc, const char* const argv[], const char* basedir), true) \
    X(void, il2cpp_set_find_plugin_callback, (Il2CppSetFindPlugInCallback method), false)            \
    X(void, il2cpp_register_log_callback, (Il2CppLogCallback method), false)                         \
    X(void, il2cpp_add_internal_call, (const char* name, Il2CppMethodPointer method), true)          \
    X(Il2CppMethodPointer, il2cpp_resolve_icall, (const char* name), true)                           \
    X(void, il2cpp_free, (void* ptr), true)                                                          \
    X(Il2CppDomain*, il2cpp_domain_get, (), true)                                                    \
    X(const Il2CppAssembly**, il2cpp_domain_get_assemblies, (const Il2CppDomain* domain, size_t* size), true) \
    X(const Il2CppImage*, il2cpp_assembly_get_image, (const Il2CppAssembly* assembly), true)         \
    X(const char*, il2cpp_image_get_name, (const Il2CppImage* image), true)                          \
    X(size_t, il2cpp_image_get_class_count, (const Il2CppImage* image), true)                        \
    X(const Il2CppClass*, il2cpp_image_get_class, (const Il2CppImage* image, size_t index), true)    \
    X(Il2CppClass*, il2cpp_class_from_name, (const Il2CppImage* image, const char* ns, const char* name), true) \
    X(const MethodInfo*, il2cpp_class_get_methods, (Il2CppClass* klass, void** iter), true)          \
    X(const MethodInfo*, il2cpp_class_get_method_from_name, (Il2CppClass* klass, const char* name, int argc), true) \
    X(FieldInfo*, il2cpp_class_get_fields, (Il2CppClass* klass, void** iter), true)                  \
    X(FieldInfo*, il2cpp_class_get_field_from_name, (Il2CppClass* klass, const char* name), true)    \
    X(const char*, il2cpp_class_get_name, (Il2CppClass* klass), true)                                \
    X(const char*, il2cpp_class_get_namespace, (Il2CppClass* klass), true)                           \
    X(Il2CppClass*, il2cpp_class_get_parent, (Il2CppClass* klass), true)                             \
    X(Il2CppClass*, il2cpp_class_get_declaring_type, (Il2CppClass* klass), true)                     \
    X(const Il2CppImage*, il2cpp_class_get_image, (Il2CppClass* klass), true)                        \
    X(Il2CppClass*, il2cpp_class_from_type, (const Il2CppType* type), true)                          \
    X(const Il2CppType*, il2cpp_class_get_type, (Il2CppClass* klass), true)                          \
    X(Il2CppClass*, il2cpp_class_from_system_type, (Il2CppReflectionType* type), true)               \
    X(Il2CppClass*, il2cpp_class_get_element_class, (Il2CppClass* klass), true)                      \
    X(bool, il2cpp_class_is_valuetype, (const Il2CppClass* klass), true)                             \
    X(bool, il2cpp_class_is_enum, (const Il2CppClass* klass), true)                                  \
    X(bool, il2cpp_class_is_subclass_of, (Il2CppClass* klass, Il2CppClass* klassc, bool check_interfaces), true) \
    X(int32_t, il2cpp_class_value_size, (Il2CppClass* klass, uint32_t* align), true)                 \
    X(int32_t, il2cpp_class_instance_size, (Il2CppClass* klass), true)                               \
    X(const char*, il2cpp_method_get_name, (const MethodInfo* method), true)                         \
    X(uint32_t, il2cpp_method_get_flags, (const MethodInfo* method, uint32_t* iflags), true)         \
    X(uint32_t, il2cpp_method_get_param_count, (const MethodInfo* method), true)                     \
    X(const Il2CppType*, il2cpp_method_get_param, (const MethodInfo* method, uint32_t index), true)  \
    X(const Il2CppType*, il2cpp_method_get_return_type, (const MethodInfo* method), true)            \
    X(Il2CppClass*, il2cpp_method_get_class, (const MethodInfo* method), true)                       \
    X(int, il2cpp_type_get_type, (const Il2CppType* type), true)                                     \
    X(bool, il2cpp_type_is_byref, (const Il2CppType* type), true)                                    \
    X(char*, il2cpp_type_get_name, (const Il2CppType* type), true)                                   \
    X(Il2CppObject*, il2cpp_type_get_object, (const Il2CppType* type), true)                         \
    X(size_t, il2cpp_field_get_offset, (FieldInfo* field), true)                                     \
    X(const char*, il2cpp_field_get_name, (FieldInfo* field), true)                                  \
    X(const Il2CppType*, il2cpp_field_get_type, (FieldInfo* field), true)                            \
    X(int, il2cpp_field_get_flags, (FieldInfo* field), true)                                         \
    X(Il2CppObject*, il2cpp_object_new, (const Il2CppClass* klass), true)                            \
    X(Il2CppClass*, il2cpp_object_get_class, (Il2CppObject* obj), true)                              \
    X(Il2CppObject*, il2cpp_runtime_invoke, (const MethodInfo* method, void* obj, void** params, Il2CppException** exc), true) \
    X(void, il2cpp_runtime_class_init, (Il2CppClass* klass), true)                                   \
    X(Il2CppString*, il2cpp_string_new, (const char* str), true)                                     \
    X(Il2CppString*, il2cpp_string_new_utf16, (const Il2CppChar* text, int32_t len), true)           \
    X(int32_t, il2cpp_string_length, (Il2CppString* str), true)                                      \
    X(Il2CppChar*, il2cpp_string_chars, (Il2CppString* str), true)                                   \
    X(Il2CppArray*, il2cpp_array_new, (Il2CppClass* element_class, uintptr_t length), true)          \
    X(uint32_t, il2cpp_array_length, (Il2CppArray* array), true)                                     \
    X(void, il2cpp_format_exception, (const Il2CppException* ex, char* message, int message_size), true) \
    X(void, il2cpp_format_stack_trace, (const Il2CppException* ex, char* output, int output_size), true) \
    X(void, il2cpp_raise_exception, (Il2CppException* ex), true)                                     \
    X(Il2CppException*, il2cpp_exception_from_name_msg, (const Il2CppImage* image, const char* ns, const char* name, const char* msg), true) \
    X(void, il2cpp_current_thread_walk_frame_stack, (Il2CppFrameWalkFunc func, void* user_data), false) \
    X(Il2CppGCHandle, il2cpp_gchandle_new, (Il2CppObject* obj, bool pinned), true)                   \
    X(Il2CppGCHandle, il2cpp_gchandle_new_weakref, (Il2CppObject* obj, bool track_resurrection), true) \
    X(Il2CppObject*, il2cpp_gchandle_get_target, (Il2CppGCHandle handle), true)                      \
    X(void, il2cpp_gchandle_free, (Il2CppGCHandle handle), true)                                         X(void, il2cpp_gc_wbarrier_set_field, (Il2CppObject* obj, void** targetAddress, void* object), true)     X(Il2CppClass*, il2cpp_method_get_declaring_type, (const MethodInfo* method), true)                  X(bool, il2cpp_method_is_instance, (const MethodInfo* method), true)                                 X(int, il2cpp_class_get_flags, (const Il2CppClass* klass), true)                                     X(bool, il2cpp_class_is_generic, (const Il2CppClass* klass), true)                                   X(int, il2cpp_class_get_rank, (const Il2CppClass* klass), true)                                      X(const char*, il2cpp_class_get_assemblyname, (const Il2CppClass* klass), true)                      X(void, il2cpp_field_set_value, (Il2CppObject* obj, FieldInfo* field, void* value), true)            X(void, il2cpp_field_get_value, (Il2CppObject* obj, FieldInfo* field, void* value), true)            X(void, il2cpp_field_static_get_value, (FieldInfo* field, void* value), true)                        X(uint32_t, il2cpp_array_object_header_size, (), true)                                               X(void*, il2cpp_object_unbox, (Il2CppObject* obj), true)                                             X(Il2CppObject*, il2cpp_value_box, (Il2CppClass* klass, void* data), true)                           X(Il2CppThread*, il2cpp_thread_current, (), true) \
    /* runtime/player/stats: memory figures for the log */                                          \
    X(int64_t, il2cpp_gc_get_heap_size, (), false)                                                   \
    X(int64_t, il2cpp_gc_get_used_size, (), false)                                                   \
    /* runtime/scripting/managed: the table that keeps wrappers alive */                            \
    X(void*, il2cpp_gc_alloc_fixed, (size_t size), true)                                             \
    /* runtime/player/probe_wrappers: collections and attached threads */                           \
    X(void, il2cpp_gc_collect, (int max_generations), false)                                         \
    X(void, il2cpp_gc_start_incremental_collection, (), false)                                       \
    X(void, il2cpp_gc_set_max_time_slice_ns, (int64_t ns), false)                                    \
    X(Il2CppThread*, il2cpp_thread_attach, (Il2CppDomain * domain), false)                           \
    X(void, il2cpp_thread_detach, (Il2CppThread * thread), false)                                    \
    /* runtime/scripting/gc: the incremental GC's slice at a frame's end */                         \
    X(bool, il2cpp_gc_is_incremental, (), false)                                                     \
    X(int32_t, il2cpp_gc_collect_a_little, (), false)                                                \
    X(int64_t, il2cpp_gc_get_max_time_slice_ns, (), false)                                           \
    X(bool, il2cpp_gc_is_disabled, (), false)                                                        \
    X(void, il2cpp_gc_disable, (), false)                                                            \
    X(void, il2cpp_gc_enable, (), false)                                                             \
    /* runtime/assets: managed field deserialization, Resources */                                   \
    X(bool, il2cpp_field_has_attribute, (FieldInfo* field, Il2CppClass* attr_class), true)            \
    X(int, il2cpp_class_array_element_size, (const Il2CppClass* klass), true)                        \
    X(const Il2CppType*, il2cpp_class_enum_basetype, (Il2CppClass* klass), true)                 \
    X(bool, il2cpp_class_is_abstract, (const Il2CppClass* klass), true)                              \
    X(Il2CppClass*, il2cpp_array_class_get, (Il2CppClass* element_class, uint32_t rank), true)       \
    X(Il2CppString*, il2cpp_string_new_len, (const char* str, uint32_t length), true)                \
    /* optional backend hook (dn2cpp): the attributes of one type a class declares, constructing  */ \
    /* only those; null when the lookup failed (runtime/scripting/managed, for RequireComponent)    */ \
    X(Il2CppArray*, radical_custom_attrs_of_type, (Il2CppClass* klass, Il2CppClass* attr_class), false) \
    /* optional backend hook (dn2cpp): whether il2cpp_runtime_invoke can call the method (its row */ \
    /* has an invoker); without the hook every method found is assumed callable                    */ \
    X(bool, radical_method_invokable, (const MethodInfo* method), false)                             \
    /* optional backend hook: per-array payload pointer for runtimes with multiple array layouts */  \
    X(void*, il2cpp_array_data_ptr, (Il2CppArray* array), false)                                     \
    /* optional backend hook (dn2cpp): where the runtime's own diagnostic lines go (level 0 info, */ \
    /* 1 warning), such as a failed array type check; a shipped libil2cpp has none                */ \
    X(void, radical_set_diag_sink, (void (*sink)(int32_t level, const char* line)), false)           \
    /* optional backend hook (dn2cpp): set Boehm GC_rate (returns previous rate; <=0 queries only) */ \
    X(int32_t, radical_gc_set_rate, (int32_t rate), false)                                           \
    /* optional backend hooks (dn2cpp): direct void(self), bool(self), and obj(self) entry points */ \
    /* for zero-arg reference-type instance methods whose .cctor has already completed, plus      */ \
    /* minimal try/catch callers for the already-registered main thread (returning any thrown     */ \
    /* Il2CppException*, else nullptr; direct bool avoids boxing System.Boolean per MoveNext)     */ \
    X(void*, radical_method_direct_void0, (const MethodInfo* method), false)                         \
    X(Il2CppException*, radical_invoke_direct_void0, (void* fn, Il2CppObject* self), false)          \
    X(void*, radical_method_direct_bool0, (const MethodInfo* method), false)                         \
    X(Il2CppException*, radical_invoke_direct_bool0, (void* fn, Il2CppObject* self, bool* out_result), false) \
    X(void*, radical_method_direct_obj0, (const MethodInfo* method), false)                          \
    X(Il2CppException*, radical_invoke_direct_obj0, (void* fn, Il2CppObject* self, Il2CppObject** out_result), false) \
    /* optional backend hook (dn2cpp): C-heap memory breakdown of the bridge's metadata tables */    \
    X(void, radical_dn2cpp_bridge_memory_stats, (RadicalDn2CppBridgeMemoryStats* out), false)

namespace il2cpp {

#define RADICAL_DECLARE_FN(ret, name, params, required) \
    using name##_fn = ret(*) params;                    \
    extern name##_fn name;
RADICAL_IL2CPP_FUNCTIONS(RADICAL_DECLARE_FN)
#undef RADICAL_DECLARE_FN

// Fills every pointer through `resolve`. Returns false if a required function is missing;
// each missing one is logged.
bool load(void* (*resolve)(const char* name, void* ctx), void* ctx);

}  // namespace il2cpp

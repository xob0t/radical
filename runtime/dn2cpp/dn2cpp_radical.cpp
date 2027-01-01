// Radical <-> dn2cpp C ABI Bridge implementation (MIT License).
// Exports every symbol in runtime/scripting/il2cpp_api.h (RADICAL_IL2CPP_FUNCTIONS)
// backed by dn2cpp's runtime, Boehm GC, and RadicalBackend metadata tables.
#include "dn2cpp_radical.h"
#include "win32_shim_logic.h"
#include "../core/mutex.h"  // the bridge builds with runtime/dn2cpp on the include path only

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef DN2CPP_USE_BOEHM_GC
#include <gc.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cwchar>
#include <windows.h>
#elif defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#else
#include <dlfcn.h>
#endif

// The GC's mode: Boehm's incremental mode (dn2cpp's generated code and runtime barrier every reference store into the
// heap: dn2cpp_gc_write_barrier), with this time slice in ms, or 0 for collections that stop the world for their whole
// mark. Builds set them (hosts/vita/game.cmake: the pack's vita.gc_time_slice_ms); RADICAL_GC_INCREMENTAL=0/1 (or
// dn2cpp's DN2CPP_GC_INCREMENTAL) and DN2CPP_GC_TIME_LIMIT_MS override them at run time.
#ifndef RADICAL_DN2CPP_GC_INCREMENTAL
#define RADICAL_DN2CPP_GC_INCREMENTAL 1
#endif
#ifndef RADICAL_DN2CPP_GC_TIME_SLICE_MS
#define RADICAL_DN2CPP_GC_TIME_SLICE_MS 3
#endif

// dn2cpp_gc.cpp (the patch): a line to the host's diagnostics sink (radical_set_diag_sink).
void dn2cpp_diag_printf(const char* fmt, ...);

#if defined(_WIN32) && defined(DN2CPP_USE_BOEHM_GC)
// dn2cpp_gc_pc.c (gc/barrier_verify.inc): the missed-barrier check, RADICAL_GC_VERIFY_BARRIERS=1.
extern "C" int radical_gc_verify_barriers_start(void (*report)(const char* line),
                                                const char* (*describe)(const void* type));
extern "C" size_t radical_gc_root_bytes(void);
#endif

// Defined in dn2cpp_gc.cpp (dn2cpp_runtime_internal.h): releases per-thread
// GC-rooted [ThreadStatic] storage and SynchronizationContext on detach/exit.
extern void dn2cpp_threadstatic_release();
extern void dn2cpp_sync_ctx_release();

// Concrete opaque structs exposed through il2cpp_api.h.
struct Il2CppDomain {
    const char* name;
};

struct Il2CppImage {
    const RadicalAssemblyDesc* desc = nullptr;
    std::vector<Il2CppClass*> classes;
    // Lazy open-addressed hash table over top-level `classes`, keyed by (namespace, name), built on
    // first il2cpp_class_from_name() query. `classes` is populated once in build_tables() during
    // il2cpp_init() and never mutated afterwards.
    mutable std::atomic<bool> class_index_ready{false};
    mutable std::vector<Il2CppClass*> class_index;
};

struct Il2CppAssembly {
    Il2CppImage* image;
    const char* name;
};

struct Il2CppType {
    const RadicalTypeDesc* desc;
    Il2CppClass* klass;
};

struct FieldInfo {
    const RadicalFieldDesc* desc;
    Il2CppClass* parent;
    Il2CppType* type;
};

struct MethodInfo {
    const RadicalMethodDesc* desc;
    Il2CppClass* klass;
};

// Dynamic class metadata, allocated out-of-line only for synthesized classes (desc == nullptr:
// built-in primitives, arrays, pointers, placeholders) so static classes do not pay for empty strings.
struct DynamicClassData {
    std::string ns;
    std::string name;
    std::string full_name;
    int32_t array_elem_size = 0;
    int32_t value_size = 0;
    uint32_t value_align = 0;
    uint8_t rank = 0;
    RadicalTypeDesc type_desc{};
};

struct Il2CppClass {
    const RadicalClassDesc* desc = nullptr;
    const Dn2CppTypeInfo* ti = nullptr;
    Il2CppImage* image = nullptr;
    Il2CppClass* parent = nullptr;
    Il2CppClass* declaring_type = nullptr;
    Il2CppClass* element_class = nullptr;
    Il2CppType* byval_arg = nullptr;
    Il2CppType* enum_basetype = nullptr;
    DynamicClassData* dyn = nullptr;
    Il2CppType byval_storage{};
    // Cached SZ-array allocation plan for il2cpp_array_new(this, length):
    // 0 = uncached, 1 = ref, 2 = i4, 3 = struct (GC-scanned), 4 = pod (atomic), 5 = fallback.
    const Dn2CppTypeInfo* sz_array_ti = nullptr;
    // Lazy field/method arrays: null until first query (counts live in desc->field_count / method_count).
    std::unique_ptr<FieldInfo[]> fields;
    std::unique_ptr<MethodInfo[]> methods;
    int32_t sz_array_elem_size = 0;
    std::atomic<bool> fields_loaded{false};
    std::atomic<bool> methods_loaded{false};
    std::atomic<uint8_t> sz_array_kind{0};
};

static_assert(sizeof(Il2CppClass) == (sizeof(void*) == 4 ? 64u : 120u),
              "Keep Il2CppClass compact (14 pointers + 8 bytes; no embedded std::vector)");

namespace {

Il2CppDomain g_domain{"RadicalDn2Cpp"};
const RadicalModuleRegistration* g_reg = nullptr;
bool g_initialized = false;

#if defined(__vita__)
std::atomic<bool> g_main_thread_ready{false};
uintptr_t g_main_stack_lo = 0;
uintptr_t g_main_stack_size = 0;
#endif

}  // namespace

struct Il2CppThread {
    bool attached = false;
    bool owns_gc_registration = false;
    bool is_init_thread = false;

    void ensure_registered() {
#if defined(DN2CPP_USE_BOEHM_GC) && defined(GC_THREADS)
        // Cache only bridge-owned registrations. If an external owner registered this thread with
        // Boehm GC, keep querying GC_thread_is_registered() so we re-register if that owner later
        // unregisters while the OS thread continues running.
        if (owns_gc_registration) return;
        if (GC_is_init_called()) {
            if (GC_thread_is_registered()) return;
            struct GC_stack_base sb;
            if (GC_get_stack_base(&sb) == GC_SUCCESS) {
                if (GC_register_my_thread(&sb) == GC_SUCCESS) {
                    owns_gc_registration = true;
                }
            }
        }
#endif
    }

    void detach() {
        if (is_init_thread) {
            is_init_thread = false;
#if defined(__vita__)
            // Tie the Vita stack-range marker to the owning thread's lifetime (both explicit
            // il2cpp_thread_detach and implicit thread-exit TLS teardown) so a later thread
            // reusing this stack address cannot inherit the main-thread fast path.
            g_main_thread_ready.store(false, std::memory_order_release);
#endif
        }
        if (attached || owns_gc_registration) {
            // Reset generated scalar thread_local [ThreadStatic] slots first so reattaching on the same
            // OS thread observes default(T) rather than stale values from the previous attachment.
            if (g_reg && g_reg->reset_thread_statics) {
                g_reg->reset_thread_statics();
            }
            dn2cpp_threadstatic_release();
            dn2cpp_sync_ctx_release();
        }
        if (owns_gc_registration) {
#if defined(DN2CPP_USE_BOEHM_GC) && defined(GC_THREADS)
            if (GC_is_init_called() && GC_thread_is_registered()) {
                GC_unregister_my_thread();
            }
#endif
            owns_gc_registration = false;
        }
        attached = false;
    }

    ~Il2CppThread() { detach(); }
};

namespace {

thread_local Il2CppThread g_tls_thread{};

std::vector<Il2CppAssembly*> g_assemblies;
std::vector<Il2CppImage*> g_images;
// Static Pass-1 classes live in one contiguous allocation and are indexed by sorted flat tables
// (string_view keys point directly into static .rodata full_name strings, avoiding per-class heap copies).
// Dynamic classes/types (~1-3% of total) use pointer-stable deques and small fallback maps.
std::unique_ptr<Il2CppClass[]> g_static_classes;
size_t g_static_class_count = 0;
std::deque<Il2CppClass> g_dyn_classes;
std::deque<DynamicClassData> g_dyn_class_data;
std::deque<Il2CppType> g_dyn_types;

std::vector<std::pair<const Dn2CppTypeInfo*, Il2CppClass*>> g_static_ti_to_class;
std::vector<std::pair<std::string_view, Il2CppClass*>> g_static_name_to_class;
std::vector<std::pair<const RadicalTypeDesc*, Il2CppType*>> g_static_td_to_type;

std::unordered_map<const Dn2CppTypeInfo*, Il2CppClass*> g_dyn_ti_to_class;
std::unordered_map<std::string_view, Il2CppClass*> g_dyn_name_to_class;
std::unordered_map<const RadicalTypeDesc*, Il2CppType*> g_dyn_td_to_type;

std::atomic<bool> g_tables_ready{false};

// O(1) accounting for lazily allocated FieldInfo[] / MethodInfo[] arrays (guarded by g_meta_mu).
uint64_t g_loaded_field_bytes = 0;
uint64_t g_loaded_method_bytes = 0;
uint32_t g_loaded_field_classes = 0;
uint32_t g_loaded_method_classes = 0;

struct BridgeHeap {
    uint64_t cost = 0;
    uint64_t blocks = 0;

    static uint64_t block_cost(size_t n) { return n ? static_cast<uint64_t>((n + 8 + 15) & ~size_t(15)) : 0; }
    void add(size_t n) {
        if (!n) return;
        blocks++;
        cost += block_cost(n);
    }
    void add_repeated(size_t count, size_t n) {
        if (!count || !n) return;
        blocks += count;
        cost += static_cast<uint64_t>(count) * block_cost(n);
    }
    void add_string(const std::string& s) {
        if (s.capacity() > 15) add(s.capacity() + 1);
    }
    template <typename V>
    void add_vector(const V& v) {
        add(v.capacity() * sizeof(typename V::value_type));
    }
    template <typename C>
    void add_unordered(const C& c) {
        add_repeated(c.size(), sizeof(void*) + sizeof(size_t) + sizeof(typename C::value_type));
        if (c.bucket_count() > 1) add(c.bucket_count() * sizeof(void*));
    }
};

inline uint32_t class_field_count(const Il2CppClass* k) {
    return (k && k->fields && k->desc) ? k->desc->field_count : 0u;
}

inline uint32_t class_method_count(const Il2CppClass* k) {
    return (k && k->methods && k->desc) ? k->desc->method_count : 0u;
}

inline bool is_main_thread() {
#if defined(__vita__)
    if (!g_main_thread_ready.load(std::memory_order_acquire)) return false;
    if (g_main_stack_size != 0) {
        char anchor;
        return (reinterpret_cast<uintptr_t>(&anchor) - g_main_stack_lo) < g_main_stack_size;
    }
    return false;
#else
    return g_tls_thread.is_init_thread;
#endif
}

// 256-entry main-thread direct-mapped cache for Dn2CppTypeInfo* -> Il2CppClass* (2 KiB on ARMv7, 4 KiB on x64).
// Avoids g_meta_mu locking and the ~15-step binary search on hot il2cpp_object_get_class() calls.
struct TiCacheEntry {
    const Dn2CppTypeInfo* ti = nullptr;
    Il2CppClass* klass = nullptr;
};
constexpr size_t kTiCacheSize = 256;
constexpr size_t kTiCacheMask = kTiCacheSize - 1;
TiCacheEntry g_main_ti_cache[kTiCacheSize];

inline size_t ti_cache_slot(const Dn2CppTypeInfo* ti) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(ti);
    return ((p >> 4) ^ (p >> 12)) & kTiCacheMask;
}

template <typename K, typename V>
V find_sorted(const std::vector<std::pair<K, V>>& table, const K& key) {
    auto it = std::lower_bound(table.begin(), table.end(), key,
                               [](const std::pair<K, V>& a, const K& b) { return a.first < b; });
    return (it != table.end() && it->first == key) ? it->second : nullptr;
}

Il2CppClass* lookup_class_by_ti(const Dn2CppTypeInfo* ti) {
    if (Il2CppClass* k = find_sorted(g_static_ti_to_class, ti)) return k;
    auto it = g_dyn_ti_to_class.find(ti);
    return it != g_dyn_ti_to_class.end() ? it->second : nullptr;
}

Il2CppClass* lookup_class_by_name(std::string_view name) {
    if (Il2CppClass* k = find_sorted(g_static_name_to_class, name)) return k;
    auto it = g_dyn_name_to_class.find(name);
    return it != g_dyn_name_to_class.end() ? it->second : nullptr;
}

Il2CppType* lookup_type_by_td(const RadicalTypeDesc* td) {
    if (Il2CppType* t = find_sorted(g_static_td_to_type, td)) return t;
    auto it = g_dyn_td_to_type.find(td);
    return it != g_dyn_td_to_type.end() ? it->second : nullptr;
}

Il2CppClass* alloc_dyn_class() {
    Il2CppClass& k = g_dyn_classes.emplace_back();
    k.dyn = &g_dyn_class_data.emplace_back();
    return &k;
}

Il2CppType* alloc_dyn_type(const RadicalTypeDesc* desc, Il2CppClass* klass) {
    return &g_dyn_types.emplace_back(Il2CppType{desc, klass});
}

struct ArrayKey {
    Il2CppClass* elem;
    uint32_t rank;
    bool operator==(const ArrayKey& o) const { return elem == o.elem && rank == o.rank; }
};
struct ArrayKeyHash {
    size_t operator()(const ArrayKey& k) const {
        return std::hash<void*>()(k.elem) ^ (static_cast<size_t>(k.rank) * 2654435761u);
    }
};
radical::platform::RecursiveMutex g_meta_mu;
std::unordered_map<ArrayKey, Il2CppClass*, ArrayKeyHash> g_array_classes;

radical::platform::Mutex g_icall_mu;
std::unordered_map<std::string, Il2CppMethodPointer> g_icalls;

Il2CppLogCallback g_log_cb = nullptr;
Il2CppSetFindPlugInCallback g_plugin_cb = nullptr;
std::string g_data_dir;
std::string g_config_dir;
std::string g_config_exe;
std::vector<uint16_t> g_command_line_u16;
int64_t g_max_time_slice_ns = 3000000;
bool g_stop_limit_pinned = false;  // true when RADICAL_GC_STOP_LIMIT_MS explicitly pins Boehm's stop limit
#ifdef __vita__
int64_t g_stop_limit_cap_ns = 2000000;  // cap default world-stop limit to 2 ms so pauses stay under 4 ms on Vita
#else
int64_t g_stop_limit_cap_ns = 0;        // uncapped on PC (follow frame slice)
#endif
inline void ensure_current_thread_registered() {
    if (is_main_thread()) return;
    g_tls_thread.ensure_registered();
}

std::string utf16_to_utf8(const char16_t* s, int32_t len) {
    std::string out;
    if (!s || len <= 0) return out;
    out.reserve(static_cast<size_t>(len));
    for (int32_t i = 0; i < len; ++i) {
        uint32_t cp = static_cast<uint16_t>(s[i]);
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t lo = static_cast<uint16_t>(s[i + 1]);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                ++i;
            }
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::vector<char16_t> utf8_to_utf16(const char* utf8, size_t len) {
    std::vector<char16_t> out;
    if (!utf8 || len == 0) return out;
    out.reserve(len);
    const auto* p = reinterpret_cast<const uint8_t*>(utf8);
    size_t i = 0;
    while (i < len) {
        uint32_t cp = 0;
        uint8_t c = p[i];
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < len) {
            cp = ((c & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
            cp = ((c & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
            cp = ((c & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) | ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

static void split_ns_and_name(const std::string& full, std::string& out_ns, std::string& out_name) {
    // Nested types use '/' (e.g. "UnityEngine.Outer/Inner"): only split '.' before the first '/'.
    size_t slash = full.find('/');
    size_t search_end = (slash == std::string::npos) ? full.size() : slash;
    size_t dot = full.rfind('.', search_end == 0 ? 0 : search_end - 1);
    if (dot != std::string::npos && dot < search_end) {
        out_ns = full.substr(0, dot);
        out_name = full.substr(dot + 1);
    } else {
        out_ns.clear();
        out_name = full;
    }
}

Il2CppClass* class_from_full_name(const std::string& raw_name) {
    if (raw_name.empty()) return nullptr;
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    std::string full = raw_name;
    if (!full.empty() && full.back() == '&') full.pop_back();
    if (Il2CppClass* existing = lookup_class_by_name(full)) return existing;

    Il2CppClass* k = alloc_dyn_class();
    DynamicClassData* d = k->dyn;
    d->full_name = full;
    g_dyn_name_to_class.emplace(std::string_view(d->full_name), k);

    // Handle SZArray ("T[]"), MDArray ("T[,]"), and Pointer ("T*").
    if (full.size() >= 2 && full.compare(full.size() - 2, 2, "[]") == 0) {
        k->element_class = class_from_full_name(full.substr(0, full.size() - 2));
        d->rank = 1;
        d->type_desc.type_enum = 0x1d;
        split_ns_and_name(full, d->ns, d->name);
    } else if (!full.empty() && full.back() == ']' && full.find('[') != std::string::npos) {
        size_t lb = full.rfind('[');
        uint8_t rank = 1;
        for (size_t i = lb + 1; i + 1 < full.size(); ++i) {
            if (full[i] == ',') ++rank;
        }
        k->element_class = class_from_full_name(full.substr(0, lb));
        d->rank = rank;
        d->type_desc.type_enum = 0x14;
        split_ns_and_name(full, d->ns, d->name);
    } else if (!full.empty() && full.back() == '*') {
        k->element_class = class_from_full_name(full.substr(0, full.size() - 1));
        d->type_desc.type_enum = 0x0f;
        split_ns_and_name(full, d->ns, d->name);
    } else {
        size_t slash = full.rfind('/');
        if (slash != std::string::npos) {
            k->declaring_type = class_from_full_name(full.substr(0, slash));
            d->ns.clear();
            d->name = full.substr(slash + 1);
        } else {
            split_ns_and_name(full, d->ns, d->name);
        }
        d->type_desc.type_enum = 0x12;
    }

    d->type_desc.full_name = d->full_name.c_str();
    d->type_desc.byref = false;
    k->byval_storage = Il2CppType{&d->type_desc, k};
    k->byval_arg = &k->byval_storage;
    return k;
}

Il2CppClass* class_from_ti(const Dn2CppTypeInfo* ti) {
    if (!ti) return nullptr;
    const bool on_main = is_main_thread();
    if (g_tables_ready.load(std::memory_order_acquire)) {
        if (on_main) {
            const TiCacheEntry& e = g_main_ti_cache[ti_cache_slot(ti)];
            if (e.ti == ti) return e.klass;
        }
        // g_static_ti_to_class is immutable once build_tables() finishes.
        if (Il2CppClass* k = find_sorted(g_static_ti_to_class, ti)) {
            if (on_main) g_main_ti_cache[ti_cache_slot(ti)] = {ti, k};
            return k;
        }
    }
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (Il2CppClass* existing = lookup_class_by_ti(ti)) {
        if (on_main && g_tables_ready.load(std::memory_order_relaxed)) {
            g_main_ti_cache[ti_cache_slot(ti)] = {ti, existing};
        }
        return existing;
    }
    // Synthesize a lightweight wrapper for runtime-intrinsic Dn2CppTypeInfo (e.g. primitives/arrays).
    Il2CppClass* k = alloc_dyn_class();
    DynamicClassData* d = k->dyn;
    k->ti = ti;
    d->full_name = ti->name ? ti->name : "";
    for (char& ch : d->full_name) {
        if (ch == '+') ch = '/';
    }
    const bool is_array = (ti->flags & DN2CPP_TF_ARRAY) != 0;
    size_t slash = d->full_name.rfind('/');
    if (!is_array && slash != std::string::npos) {
        k->declaring_type = class_from_full_name(d->full_name.substr(0, slash));
        d->ns.clear();
        d->name = d->full_name.substr(slash + 1);
    } else {
        split_ns_and_name(d->full_name, d->ns, d->name);
    }
    d->rank = static_cast<uint8_t>(ti->arrayRank);
    d->type_desc.ti = ti;
    d->type_desc.full_name = d->full_name.c_str();
    d->type_desc.byref = false;
    if (ti == &dn2cpp_void_type) { d->type_desc.type_enum = 0x01; }
    else if (ti == &dn2cpp_bool_type) { d->type_desc.type_enum = 0x02; d->value_size = 1; d->value_align = 1; }
    else if (ti == &dn2cpp_char_type) { d->type_desc.type_enum = 0x03; d->value_size = 2; d->value_align = 2; }
    else if (ti == &dn2cpp_sbyte_type) { d->type_desc.type_enum = 0x04; d->value_size = 1; d->value_align = 1; }
    else if (ti == &dn2cpp_byte_type) { d->type_desc.type_enum = 0x05; d->value_size = 1; d->value_align = 1; }
    else if (ti == &dn2cpp_int16_type) { d->type_desc.type_enum = 0x06; d->value_size = 2; d->value_align = 2; }
    else if (ti == &dn2cpp_uint16_type) { d->type_desc.type_enum = 0x07; d->value_size = 2; d->value_align = 2; }
    else if (ti == &dn2cpp_int32_type) { d->type_desc.type_enum = 0x08; d->value_size = 4; d->value_align = 4; }
    else if (ti == &dn2cpp_uint32_type) { d->type_desc.type_enum = 0x09; d->value_size = 4; d->value_align = 4; }
    else if (ti == &dn2cpp_int64_type) { d->type_desc.type_enum = 0x0a; d->value_size = 8; d->value_align = alignof(int64_t); }
    else if (ti == &dn2cpp_uint64_type) { d->type_desc.type_enum = 0x0b; d->value_size = 8; d->value_align = alignof(uint64_t); }
    else if (ti == &dn2cpp_single_type) { d->type_desc.type_enum = 0x0c; d->value_size = 4; d->value_align = 4; }
    else if (ti == &dn2cpp_double_type) { d->type_desc.type_enum = 0x0d; d->value_size = 8; d->value_align = alignof(double); }
    else if (ti == &dn2cpp_string_type) { d->type_desc.type_enum = 0x0e; }
    else if (ti == &dn2cpp_intptr_type) { d->type_desc.type_enum = 0x18; d->value_size = sizeof(intptr_t); d->value_align = alignof(intptr_t); }
    else if (ti == &dn2cpp_uintptr_type) { d->type_desc.type_enum = 0x19; d->value_size = sizeof(uintptr_t); d->value_align = alignof(uintptr_t); }
    else if (ti == &dn2cpp_object_type) { d->type_desc.type_enum = 0x1c; }
    else if (ti->flags & DN2CPP_TF_ARRAY) { d->type_desc.type_enum = (ti->arrayRank == 1) ? 0x1d : 0x14; }
    else if (ti->flags & DN2CPP_TF_VALUETYPE) { d->type_desc.type_enum = 0x11; }
    else { d->type_desc.type_enum = 0x12; }

    k->byval_storage = Il2CppType{&d->type_desc, k};
    k->byval_arg = &k->byval_storage;
    g_dyn_ti_to_class[ti] = k;
    if (!d->full_name.empty() && !lookup_class_by_name(d->full_name)) {
        g_dyn_name_to_class.emplace(std::string_view(d->full_name), k);
    }
    if (ti->base) k->parent = class_from_ti(ti->base);
    if (ti->elementType) k->element_class = class_from_ti(ti->elementType);
    if (ti->enum_underlying()) k->enum_basetype = class_from_ti(ti->enum_underlying())->byval_arg;
    return k;
}

Il2CppType* type_from_desc(const RadicalTypeDesc* td) {
    if (!td) return nullptr;
    if (g_tables_ready.load(std::memory_order_acquire)) {
        if (Il2CppType* existing = find_sorted(g_static_td_to_type, td)) return existing;
    }
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (Il2CppType* existing = lookup_type_by_td(td)) return existing;
    // Arrays and pointers have no type info of their own, only a name, and building the element
    // class from the name loses what the element descriptor knows (System.Byte's type info, say).
    // Resolve the element descriptor first, so its real class owns its name before the by-name
    // lookup could leave a placeholder there, and take the element class from it.
    Il2CppType* et = !td->ti && td->element_type ? type_from_desc(td->element_type) : nullptr;
    Il2CppClass* klass = td->ti ? class_from_ti(td->ti) : class_from_full_name(td->full_name ? td->full_name : "");
    if (et && klass) {
        Il2CppClass* ek = et->klass;
        Il2CppClass* cur = klass->element_class;
        if (ek && cur != ek && (!cur || (!cur->ti && !cur->desc))) klass->element_class = ek;
    }
    Il2CppType* t = alloc_dyn_type(td, klass);
    g_dyn_td_to_type[td] = t;
    return t;
}

template <typename K, typename V>
void sort_and_dedup_last(std::vector<std::pair<K, V>>& table) {
    std::stable_sort(table.begin(), table.end(),
                     [](const std::pair<K, V>& a, const std::pair<K, V>& b) { return a.first < b.first; });
    size_t w = 0;
    for (size_t i = 0; i < table.size(); ++i) {
        if (w > 0 && table[w - 1].first == table[i].first) table[w - 1].second = table[i].second;
        else table[w++] = table[i];
    }
    table.resize(w);
    table.shrink_to_fit();
}

template <typename K, typename V>
void sort_and_dedup_first(std::vector<std::pair<K, V>>& table) {
    std::stable_sort(table.begin(), table.end(),
                     [](const std::pair<K, V>& a, const std::pair<K, V>& b) { return a.first < b.first; });
    size_t w = 0;
    for (size_t i = 0; i < table.size(); ++i) {
        if (w == 0 || table[w - 1].first != table[i].first) table[w++] = table[i];
    }
    table.resize(w);
    table.shrink_to_fit();
}

void build_tables() {
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (!g_reg) return;
    size_t total_classes = 0;
    for (uint32_t ai = 0; ai < g_reg->assembly_count; ++ai) {
        total_classes += g_reg->assemblies[ai]->class_count;
    }
    g_static_classes = std::make_unique<Il2CppClass[]>(total_classes);
    g_static_class_count = total_classes;
    g_images.reserve(g_reg->assembly_count);
    g_assemblies.reserve(g_reg->assembly_count);
    g_static_ti_to_class.reserve(total_classes);
    g_static_name_to_class.reserve(total_classes);
    g_static_td_to_type.reserve(total_classes);

    // Pass 1: create all images, assemblies, and static class shells in one contiguous block.
    size_t next_cls = 0;
    for (uint32_t ai = 0; ai < g_reg->assembly_count; ++ai) {
        const RadicalAssemblyDesc* ad = g_reg->assemblies[ai];
        auto* img = new Il2CppImage{};
        img->desc = ad;
        img->classes.reserve(ad->class_count);
        auto* asm_obj = new Il2CppAssembly{img, ad->assembly_name};
        g_images.push_back(img);
        g_assemblies.push_back(asm_obj);

        for (uint32_t ci = 0; ci < ad->class_count; ++ci) {
            const RadicalClassDesc* cd = ad->classes[ci];
            Il2CppClass* k = &g_static_classes[next_cls++];
            k->desc = cd;
            k->ti = cd->ti;
            k->image = img;
            img->classes.push_back(k);
            if (cd->ti) g_static_ti_to_class.emplace_back(cd->ti, k);
            if (cd->full_name && *cd->full_name) {
                g_static_name_to_class.emplace_back(std::string_view(cd->full_name), k);
            }
            if (cd->byval_type && (!cd->byval_type->ti || cd->byval_type->ti == cd->ti)) {
                k->byval_storage = Il2CppType{cd->byval_type, k};
                g_static_td_to_type.emplace_back(cd->byval_type, &k->byval_storage);
            }
        }
    }
    sort_and_dedup_last(g_static_ti_to_class);
    sort_and_dedup_last(g_static_name_to_class);
    sort_and_dedup_first(g_static_td_to_type);

    // Pass 2: register the built-in System.* types (primitives, string, object) under their names, so
    // il2cpp_class_from_name finds them (managed::find_class("System", "Byte") for TextAsset.bytes /
    // il2cpp_array_new). This runs before Pass 3 wires field and method types: an array type such as
    // "System.Byte[]" builds its element class by name, and if "System.Byte" isn't registered yet it
    // gets a placeholder class (no image, not a primitive) that keeps the name for good.
    Il2CppImage* corlib = nullptr;
    for (Il2CppImage* img : g_images) {
        if (img->desc && img->desc->assembly_name &&
            (std::strcmp(img->desc->assembly_name, "System.Private.CoreLib") == 0 ||
             std::strcmp(img->desc->assembly_name, "mscorlib") == 0)) {
            corlib = img;
            break;
        }
    }
    if (!corlib && !g_images.empty()) corlib = g_images.front();
    if (corlib) {
        const Dn2CppTypeInfo* builtins[] = {
            &dn2cpp_void_type, &dn2cpp_bool_type, &dn2cpp_char_type,
            &dn2cpp_sbyte_type, &dn2cpp_byte_type,
            &dn2cpp_int16_type, &dn2cpp_uint16_type,
            &dn2cpp_int32_type, &dn2cpp_uint32_type,
            &dn2cpp_int64_type, &dn2cpp_uint64_type,
            &dn2cpp_single_type, &dn2cpp_double_type,
            &dn2cpp_string_type, &dn2cpp_intptr_type, &dn2cpp_uintptr_type,
            &dn2cpp_object_type, &dn2cpp_type_type,
        };
        bool corlib_grew = false;
        for (const Dn2CppTypeInfo* bti : builtins) {
            Il2CppClass* bk = class_from_ti(bti);
            if (bk && !bk->image) {
                bk->image = corlib;
                corlib->classes.push_back(bk);
                corlib_grew = true;
            }
        }
        if (corlib_grew) corlib->classes.shrink_to_fit();
    }

    // Pass 3: wire parents, declaring types, and type descriptors.
    // Field and method tables are populated lazily on first query to keep il2cpp_init C heap low.
    for (Il2CppImage* img : g_images) {
        for (Il2CppClass* k : img->classes) {
            const RadicalClassDesc* cd = k->desc;
            if (!cd) continue;  // a built-in from Pass 2: class_from_ti already wired it
            k->parent = cd->parent_ti ? class_from_ti(cd->parent_ti) : nullptr;
            k->declaring_type = cd->declaring_ti ? class_from_ti(cd->declaring_ti) : nullptr;
            k->byval_arg = type_from_desc(cd->byval_type);
            if (k->byval_arg && !k->byval_arg->klass) k->byval_arg->klass = k;
            k->enum_basetype = type_from_desc(cd->enum_basetype);
        }
    }
    std::memset(g_main_ti_cache, 0, sizeof(g_main_ti_cache));
    g_tables_ready.store(true, std::memory_order_release);
}

void ensure_fields(Il2CppClass* k) {
    if (!k || k->fields_loaded.load(std::memory_order_acquire)) return;
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (k->fields_loaded.load(std::memory_order_relaxed)) return;
    const RadicalClassDesc* cd = k->desc;
    if (cd && cd->field_count > 0 && cd->fields) {
        auto arr = std::make_unique<FieldInfo[]>(cd->field_count);
        for (uint32_t fi = 0; fi < cd->field_count; ++fi) {
            const RadicalFieldDesc* fd = &cd->fields[fi];
            arr[fi].desc = fd;
            arr[fi].parent = k;
            arr[fi].type = type_from_desc(fd->type);
        }
        k->fields = std::move(arr);
        g_loaded_field_bytes += BridgeHeap::block_cost(size_t(cd->field_count) * sizeof(FieldInfo));
        g_loaded_field_classes++;
    }
    k->fields_loaded.store(true, std::memory_order_release);
}

void ensure_methods(Il2CppClass* k) {
    if (!k || k->methods_loaded.load(std::memory_order_acquire)) return;
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (k->methods_loaded.load(std::memory_order_relaxed)) return;
    const RadicalClassDesc* cd = k->desc;
    if (cd && cd->method_count > 0 && cd->methods) {
        auto arr = std::make_unique<MethodInfo[]>(cd->method_count);
        for (uint32_t mi = 0; mi < cd->method_count; ++mi) {
            arr[mi].desc = &cd->methods[mi];
            arr[mi].klass = k;
        }
        k->methods = std::move(arr);
        g_loaded_method_bytes += BridgeHeap::block_cost(size_t(cd->method_count) * sizeof(MethodInfo));
        g_loaded_method_classes++;
    }
    k->methods_loaded.store(true, std::memory_order_release);
}

Dn2CppObject* box_value_for_ti(const Dn2CppTypeInfo* ti, const void* data) {
    if (!ti || !data) return nullptr;
    // dn2cpp boxes sub-32-bit enums as 4-byte int32_t (ti->instanceSize == 4), whereas IL2CPP callers
    // pass a pointer to the enum's narrow underlying storage (1 or 2 bytes). Widen safely before boxing.
    if (const Dn2CppTypeInfo* under = ti->enum_underlying(); under && ti->instanceSize == static_cast<int32_t>(sizeof(int32_t))) {
        int32_t widened = 0;
        if (under == &dn2cpp_sbyte_type) {
            widened = static_cast<int32_t>(*static_cast<const int8_t*>(data));
            return dn2cpp_box_by_handle(ti, &widened);
        }
        if (under == &dn2cpp_byte_type || under == &dn2cpp_bool_type) {
            widened = static_cast<int32_t>(*static_cast<const uint8_t*>(data));
            return dn2cpp_box_by_handle(ti, &widened);
        }
        if (under == &dn2cpp_int16_type) {
            widened = static_cast<int32_t>(*static_cast<const int16_t*>(data));
            return dn2cpp_box_by_handle(ti, &widened);
        }
        if (under == &dn2cpp_uint16_type || under == &dn2cpp_char_type) {
            widened = static_cast<int32_t>(*static_cast<const uint16_t*>(data));
            return dn2cpp_box_by_handle(ti, &widened);
        }
    }
    return dn2cpp_box_by_handle(ti, const_cast<void*>(data));
}

bool ti_is_subclass_of(const Dn2CppTypeInfo* sub, const Dn2CppTypeInfo* target, bool check_interfaces) {
    if (!sub || !target) return false;
    if (sub == target) return true;
    if (target == &dn2cpp_object_type) return true;
    if ((target->flags & DN2CPP_TF_SYSTEM_ARRAY) && (sub->flags & DN2CPP_TF_ARRAY)) return true;
    for (const Dn2CppTypeInfo* cur = sub->base; cur; cur = cur->base) {
        if (cur == target) return true;
    }
    if (check_interfaces && (target->flags & DN2CPP_TF_INTERFACE)) {
        for (const Dn2CppTypeInfo* cur = sub; cur; cur = cur->base) {
            for (int32_t i = 0; i < cur->interfaceCount; ++i) {
                if (cur->interfaces[i].itf == target) return true;
            }
        }
    }
    return false;
}

inline const char* class_namespace_cstr(const Il2CppClass* k) {
    return k->desc ? (k->desc->namespaze ? k->desc->namespaze : "") : (k->dyn ? k->dyn->ns.c_str() : "");
}

inline const char* class_name_cstr(const Il2CppClass* k) {
    return (k->desc && k->desc->name) ? k->desc->name : (k->dyn ? k->dyn->name.c_str() : "");
}

// FNV-1a hash over (ns, separator, name): 32-bit on 32-bit targets (e.g. PS Vita ARMv7) to avoid
// 64-bit multiplies, 64-bit otherwise.
size_t hash_ns_name(const char* ns, const char* name) {
#if SIZE_MAX == UINT32_MAX
    constexpr size_t kOffset = 2166136261u;
    constexpr size_t kPrime = 16777619u;
#else
    constexpr size_t kOffset = 14695981039346656037ULL;
    constexpr size_t kPrime = 1099511628211ULL;
#endif
    size_t h = kOffset;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(ns); *p; ++p) {
        h ^= *p;
        h *= kPrime;
    }
    h ^= 0xffu;
    h *= kPrime;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(name); *p; ++p) {
        h ^= *p;
        h *= kPrime;
    }
    return h;
}

// Only top-level TypeDefinitions belong in Il2CppImage::class_index (matching Unity's
// Image::GetTypeFromName / il2cpp_class_from_name). Nested classes (including ones whose
// enclosing type was pruned or is an open generic, leaving declaring_type == nullptr),
// closed generic instantiations (IL2CPP_TYPE_GENERICINST), and array/pointer types are
// excluded so they cannot shadow top-level classes or match (ns, "Name`1").
// il2cpp_image_get_class_count() / il2cpp_image_get_class() still expose every entry in
// image->classes so callers walking declaring_type continue to discover nested types.
bool is_indexable_top_level_class(const Il2CppClass* k) {
    if (!k || k->declaring_type != nullptr || k->element_class != nullptr) return false;
    if (k->desc != nullptr) {
        // ECMA-335 II.23.1.15 TypeAttributes.VisibilityMask (0x07):
        // 0x00 = NotPublic, 0x01 = Public; 0x02..0x07 = NestedPublic..NestedFamORAssem.
        if ((k->desc->il_flags & 0x07u) >= 0x02u) return false;
        if (k->desc->byval_type != nullptr) {
            const uint8_t te = k->desc->byval_type->type_enum;
            if (te == 0x15u || te == 0x1du || te == 0x14u || te == 0x0fu) return false;
        }
        if (k->desc->full_name != nullptr && std::strchr(k->desc->full_name, '/') != nullptr) return false;
    }
    return true;
}

void ensure_class_index(const Il2CppImage* image) {
    if (image->class_index_ready.load(std::memory_order_acquire)) return;
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (image->class_index_ready.load(std::memory_order_relaxed)) return;
    size_t n = 0;
    for (Il2CppClass* k : image->classes) {
        if (is_indexable_top_level_class(k)) ++n;
    }
    if (n > 0) {
        size_t cap = 8;
        while (cap < n * 2) cap <<= 1;
        image->class_index.assign(cap, nullptr);
        const size_t mask = cap - 1;
        for (Il2CppClass* k : image->classes) {
            if (!is_indexable_top_level_class(k)) continue;
            const char* kns = class_namespace_cstr(k);
            const char* knm = class_name_cstr(k);
            size_t slot = hash_ns_name(kns, knm) & mask;
            bool dup = false;
            while (Il2CppClass* cur = image->class_index[slot]) {
                if (std::strcmp(class_namespace_cstr(cur), kns) == 0 &&
                    std::strcmp(class_name_cstr(cur), knm) == 0) {
                    dup = true;
                    break;
                }
                slot = (slot + 1) & mask;
            }
            if (!dup) image->class_index[slot] = k;
        }
    }
    image->class_index_ready.store(true, std::memory_order_release);
}

}  // namespace

extern "C" {

RADICAL_DN2CPP_EXPORT void dn2cpp_radical_register_module(const RadicalModuleRegistration* reg) { g_reg = reg; }

RADICAL_DN2CPP_EXPORT const RadicalModuleRegistration* dn2cpp_radical_get_module_reg() {
    if (!g_reg) dn2cpp_radical_bootstrap_generated();
    return g_reg;
}

RADICAL_DN2CPP_EXPORT void* dn2cpp_radical_resolve_icall(const char* name) {
    if (!name) return nullptr;
    std::lock_guard<radical::platform::Mutex> lk(g_icall_mu);
    auto it = g_icalls.find(name);
    if (it != g_icalls.end()) return reinterpret_cast<void*>(it->second);
    const char* lp = std::strchr(name, '(');
    if (lp) {
        std::string short_name(name, static_cast<size_t>(lp - name));
        auto it2 = g_icalls.find(short_name);
        if (it2 != g_icalls.end()) return reinterpret_cast<void*>(it2->second);
    }
    return nullptr;
}

RADICAL_DN2CPP_EXPORT RADICAL_DN2CPP_COLD_NOINLINE void* dn2cpp_radical_resolve_icall_slot(
    std::atomic<void*>* slot, const char* name) {
    void* fn = dn2cpp_radical_resolve_icall(name);
    if (!fn) dn2cpp_throw_missing_method(name ? name : "");
    if (slot) slot->store(fn, std::memory_order_release);
    return fn;
}

// ---------------------------------------------------------------------------
// Complete RADICAL_IL2CPP_FUNCTIONS C ABI
// ---------------------------------------------------------------------------

namespace {

#if defined(_WIN32) && defined(DN2CPP_USE_BOEHM_GC)
void gc_verify_report(const char* line) { dn2cpp_diag_printf("gc verify: %s", line); }

// The name of the type at `type` if it and its name lie in this module's image (where every emitted type lives),
// else null. Called with the GC's lock held: no allocation.
const char* gc_verify_describe(const void* type) {
    static uintptr_t lo = 0, hi = 0;
    if (hi == 0) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&gc_verify_describe), &m) || m == nullptr)
            return nullptr;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const char*>(m) + dos->e_lfanew);
        lo = reinterpret_cast<uintptr_t>(m);
        hi = lo + nt->OptionalHeader.SizeOfImage;
    }
    auto inside = [](const void* p, size_t n) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(p);
        return a >= lo && a < hi && hi - a >= n;
    };
    if (!inside(type, sizeof(Dn2CppTypeInfo))) return nullptr;
    const char* name = static_cast<const Dn2CppTypeInfo*>(type)->name;
    if (!inside(name, 1)) return nullptr;
    for (size_t n = 0; inside(name + n, 1); ++n)
        if (name[n] == '\0') return name;
    return nullptr;
}
#endif

#if defined(_WIN32) && defined(DN2CPP_USE_BOEHM_GC)
// RADICAL_GC_PROFILE=1 on PC: one line a collection, with its stops of the world (hosts/vita/game_main.cpp times the
// Vita's in more detail). The event callback runs with the GC's lock held, mostly with the world stopped: it only
// reads the clock and adds, and logs at the collection's end, when the world runs again.
struct GcStops {
    double stop_at = 0;
    unsigned stops = 0;
    double longest_ms = 0, total_ms = 0;
    double run_longest_ms = 0, run_total_ms = 0;
    unsigned long run_stops = 0, run_collections = 0;
};
GcStops g_gc_stops;
GC_on_collection_event_proc g_gc_stops_chained = nullptr;

double gc_now_ms() {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * 1000.0 / double(f.QuadPart);
}

void GC_CALLBACK gc_stops_event(GC_EventType ev) {
    GcStops& g = g_gc_stops;
    if (ev == GC_EVENT_PRE_STOP_WORLD) g.stop_at = gc_now_ms();
    if (g_gc_stops_chained) g_gc_stops_chained(ev);
    if (ev == GC_EVENT_POST_START_WORLD && g.stop_at > 0) {
        const double ms = gc_now_ms() - g.stop_at;
        g.stop_at = 0;
        g.stops++;
        g.total_ms += ms;
        if (ms > g.longest_ms) g.longest_ms = ms;
    }
    if (ev == GC_EVENT_RECLAIM_END) {
        g.run_collections++;
        g.run_stops += g.stops;
        g.run_total_ms += g.total_ms;
        if (g.longest_ms > g.run_longest_ms) g.run_longest_ms = g.longest_ms;
        dn2cpp_diag_printf("gc: collection %lu (%s): %u stop(s) of the world, longest %.2f ms, %.2f ms in all; static "
                           "roots %.1f MiB; run: %lu collections, %lu stops, longest %.2f ms, %.1f ms in all",
                           static_cast<unsigned long>(GC_get_gc_no()), GC_is_incremental_mode() ? "incremental" : "whole",
                           g.stops, g.longest_ms, g.total_ms, double(radical_gc_root_bytes()) / 1048576.0,
                           g.run_collections, g.run_stops, g.run_longest_ms, g.run_total_ms);
        g.stops = 0;
        g.longest_ms = g.total_ms = 0;
    }
}
#endif

#ifdef DN2CPP_USE_BOEHM_GC
void apply_gc_stop_limit_ns(int64_t ns) {
    if (ns < 200000) ns = 200000;  // 0.2 ms floor so every stop makes forward progress
    struct GC_timeval_s tv;
    tv.tv_ms = static_cast<unsigned long>(ns / 1000000);
    tv.tv_nsec = static_cast<unsigned long>(ns % 1000000);
    GC_set_time_limit_tv(tv);
}

bool parse_positive_double(const char* s, double min_v, double max_v, double* out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || *end || !(v >= min_v) || v > max_v) return false;
    *out = v;
    return true;
}

bool parse_int_range(const char* s, int min_v, int max_v, int* out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (end == s || *end || v < min_v || v > max_v) return false;
    *out = static_cast<int>(v);
    return true;
}
#endif

// After the runtime's init, which chose the GC's mode (RADICAL_DN2CPP_GC_INCREMENTAL, or DN2CPP_GC_INCREMENTAL).
void configure_gc() {
#ifdef DN2CPP_USE_BOEHM_GC
    const bool incremental = GC_is_incremental_mode() != 0;
    if (incremental) {
        // On PS Vita, default Boehm MAX_PRIOR_ATTEMPTS=1 sends every non-full collection's second stop to
        // GC_never_stop_func (10-18 ms unbounded stops), GC_rate=10 causes ~1.5-2.5 ms collect_a_little steps,
        // and a 2 ms stop cap keeps timed world stops under 4 ms. On faster PC CPUs, keep upstream defaults
        // (attempts=1, rate=10, frame_slice cap) so PC does not incur extra stop/rescan cycles, while still
        // allowing all knobs to be overridden by environment variables on every platform.
#ifdef __vita__
        int attempts = 5;
        int rate = 4;
        const int64_t platform_stop_cap_ns = 2000000;
#else
        int attempts = 1;
        int rate = 10;
        const int64_t platform_stop_cap_ns = 0;  // use frame slice
#endif
        parse_int_range(std::getenv("RADICAL_GC_MAX_PRIOR_ATTEMPTS"), 1, 64, &attempts);
        GC_set_max_prior_attempts(attempts);

        parse_int_range(std::getenv("RADICAL_GC_RATE"), 1, 100, &rate);
        GC_set_rate(rate);

        // Frame slice (gc::frame_slice) defaults to the build's time slice (typically 3 ms). World-stop timeout
        // defaults to min(frame_slice, platform_stop_cap_ns) when capped (2 ms on Vita, frame_slice on PC).
        const int default_slice_ms = RADICAL_DN2CPP_GC_TIME_SLICE_MS > 0 ? RADICAL_DN2CPP_GC_TIME_SLICE_MS : 3;
        const char* lim = std::getenv("DN2CPP_GC_TIME_LIMIT_MS");
        if (lim && *lim) {
            g_max_time_slice_ns = static_cast<int64_t>(GC_get_time_limit()) * 1000000;
            g_stop_limit_cap_ns = 0;
        } else {
            g_max_time_slice_ns = static_cast<int64_t>(default_slice_ms) * 1000000;
            g_stop_limit_cap_ns = platform_stop_cap_ns;
            const int64_t stop_ns = (g_stop_limit_cap_ns > 0 && g_max_time_slice_ns > g_stop_limit_cap_ns)
                                        ? g_stop_limit_cap_ns
                                        : g_max_time_slice_ns;
            apply_gc_stop_limit_ns(stop_ns);
        }

        double stop_ms = 0;
        if (parse_positive_double(std::getenv("RADICAL_GC_STOP_LIMIT_MS"), 0.2, 100.0, &stop_ms)) {
            g_stop_limit_pinned = true;
            apply_gc_stop_limit_ns(static_cast<int64_t>(stop_ms * 1000000.0 + 0.5));
        }

        const struct GC_timeval_s tv = GC_get_time_limit_tv();
        const double actual_stop_ms = double(tv.tv_ms) + double(tv.tv_nsec) / 1e6;
        dn2cpp_diag_printf("dn2cpp: GC incremental (stop limit %.2f ms, frame slice %.1f ms, max prior attempts %d, "
                           "rate %d)",
                           actual_stop_ms, double(g_max_time_slice_ns) / 1e6, GC_get_max_prior_attempts(),
                           GC_get_rate());
    } else {
        dn2cpp_diag_printf("dn2cpp: GC stops the world for each mark");
    }
#if defined(_WIN32)
    if (const char* e = std::getenv("RADICAL_GC_PROFILE"); e && *e && std::strcmp(e, "0") != 0) {
        g_gc_stops_chained = GC_get_on_collection_event();
        GC_set_on_collection_event(gc_stops_event);
    }
    if (const char* e = std::getenv("RADICAL_GC_VERIFY_BARRIERS"); e && *e && std::strcmp(e, "0") != 0) {
        if (radical_gc_verify_barriers_start(gc_verify_report, gc_verify_describe))
            dn2cpp_diag_printf("gc verify: on: each mark's start compares the heap with its last copy");
        else
            dn2cpp_diag_printf("gc verify: off: the GC isn't incremental (DN2CPP_GC_INCREMENTAL=0?)");
    }
#endif
#endif
}

#ifdef RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG
// With RADICAL_FIXED_DT on Linux, replace getentropy(2) in dn2cpp's POSIX
// SystemNative_GetCryptographicallySecureRandomBytes with the same fixed xorshift64 stream
// that hosts/pc/main.cpp injects for BCryptGenRandom so deterministic runs replay identically.
bool fixed_dt_deterministic_rng() {
    static const bool enabled = []() {
        const char* e = std::getenv("RADICAL_FIXED_DT");
        return e && *e && std::strcmp(e, "0") != 0;
    }();
    return enabled;
}

radical::platform::Mutex g_fixed_rng_mu;
uint64_t g_fixed_rng_state = 0x9E3779B97F4A7C15ull;
#endif  // RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG

}  // namespace

#ifdef RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG
extern "C" {
int32_t __real_SystemNative_GetCryptographicallySecureRandomBytes(uint8_t* buffer, int32_t bufferLength);

int32_t __wrap_SystemNative_GetCryptographicallySecureRandomBytes(uint8_t* buffer, int32_t bufferLength) {
    if (!fixed_dt_deterministic_rng()) {
        return __real_SystemNative_GetCryptographicallySecureRandomBytes(buffer, bufferLength);
    }
    if (!buffer || bufferLength < 0) return -1;
    std::lock_guard<radical::platform::Mutex> lk(g_fixed_rng_mu);
    for (int32_t i = 0; i < bufferLength; ++i) {
        g_fixed_rng_state ^= g_fixed_rng_state << 13;
        g_fixed_rng_state ^= g_fixed_rng_state >> 7;
        g_fixed_rng_state ^= g_fixed_rng_state << 17;
        buffer[i] = static_cast<uint8_t>(g_fixed_rng_state >> 24);
    }
    return 0;
}
}  // extern "C"
#endif  // RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG

RADICAL_DN2CPP_EXPORT int il2cpp_init(const char* domain_name) {
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    if (domain_name && *domain_name) g_domain.name = domain_name;
    if (!g_initialized) {
        g_initialized = true;
#if defined(DN2CPP_USE_BOEHM_GC) && defined(GC_THREADS)
        const bool gc_was_init = GC_is_init_called() != 0;
#else
        const bool gc_was_init = false;
#endif
        dn2cpp_radical_bootstrap_generated();
        dn2cpp_gc_set_incremental_default(RADICAL_DN2CPP_GC_INCREMENTAL);
        // RADICAL_GC_INCREMENTAL=0/1 overrides the build's mode (the console's run settings take RADICAL_ names only).
        if (const char* e = std::getenv("RADICAL_GC_INCREMENTAL"); e && (e[0] == '0' || e[0] == '1') && !e[1])
            dn2cpp_gc_set_incremental_startup_override(e[0] == '1');
        if (g_reg && g_reg->init_runtime) g_reg->init_runtime();
        configure_gc();
#ifdef RADICAL_DN2CPP_WRAP_SYSTEM_NATIVE_RNG
        if (fixed_dt_deterministic_rng()) {
            dn2cpp_diag_printf("dn2cpp: deterministic mode: SystemNative_GetCryptographicallySecureRandomBytes fixed");
        }
#endif
        build_tables();
        g_tls_thread.attached = true;
        g_tls_thread.ensure_registered();
        // Only enable the main-thread GC-check bypass when this thread's GC registration belongs to
        // this runtime (primordial GC_INIT thread or bridge-owned registration), never for a borrowed
        // external registration.
        const bool can_bypass_gc_check = !gc_was_init || g_tls_thread.owns_gc_registration;
        if (can_bypass_gc_check) {
#if defined(__vita__)
            g_main_stack_lo = 0;
            g_main_stack_size = 0;
            SceKernelThreadInfo info{};
            info.size = sizeof(info);
            if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) >= 0 && info.stack && info.stackSize > 0) {
                char anchor;
                const uintptr_t sp = reinterpret_cast<uintptr_t>(&anchor);
                const uintptr_t lo = reinterpret_cast<uintptr_t>(info.stack);
                const uintptr_t sz = static_cast<uintptr_t>(info.stackSize);
                if ((sp - lo) < sz) {
                    g_main_stack_lo = lo;
                    g_main_stack_size = sz;
                    g_tls_thread.is_init_thread = true;
                    g_main_thread_ready.store(true, std::memory_order_release);
                }
            }
#else
            g_tls_thread.is_init_thread = true;
#endif
        }
    }
    return 1;
}

RADICAL_DN2CPP_EXPORT void il2cpp_set_data_dir(const char* data_path) { g_data_dir = data_path ? data_path : ""; }
RADICAL_DN2CPP_EXPORT void il2cpp_set_config_dir(const char* config_path) { g_config_dir = config_path ? config_path : ""; }
RADICAL_DN2CPP_EXPORT void il2cpp_set_config(const char* executable_path) { g_config_exe = executable_path ? executable_path : ""; }
RADICAL_DN2CPP_EXPORT void il2cpp_set_commandline_arguments(int argc, const char* const argv[], const char* basedir) {
    (void)basedir;
    // Build a Windows CommandLineToArgvW-compatible UTF-16 command line so Environment.GetCommandLineArgs()
    // returns the host-configured arguments on targets without an OS command line (PS Vita).
    const std::string joined = radical::win32shim::format_windows_command_line(argc, argv);
    std::vector<char16_t> u16 = utf8_to_utf16(joined.c_str(), joined.size());
    g_command_line_u16.clear();
    g_command_line_u16.reserve(u16.size() + 1);
    for (char16_t c : u16) g_command_line_u16.push_back(static_cast<uint16_t>(c));
    g_command_line_u16.push_back(0);
}
extern "C" const uint16_t* radical_dn2cpp_get_command_line_utf16() {
    if (g_command_line_u16.size() <= 1) return nullptr;
    return g_command_line_u16.data();
}
RADICAL_DN2CPP_EXPORT void il2cpp_set_find_plugin_callback(Il2CppSetFindPlugInCallback method) { g_plugin_cb = method; }
RADICAL_DN2CPP_EXPORT void il2cpp_register_log_callback(Il2CppLogCallback method) { g_log_cb = method; }
RADICAL_DN2CPP_EXPORT void radical_set_diag_sink(void (*sink)(int32_t level, const char* line)) {
    dn2cpp_set_diag_sink(sink);
}

#ifdef RADICAL_DN2CPP_WRAP_PINVOKE
namespace {

struct HostPInvokeResolver {
    Dn2CppObject* resolver = nullptr;  // GC-rooted by dn2cpp's own g_pinvoke_resolvers list
    Dn2CppPInvokeResolverInvoke invoke = nullptr;
};
radical::platform::Mutex g_local_resolvers_mu;
std::unordered_map<std::string, HostPInvokeResolver> g_local_resolvers;

// Resolves a P/Invoke module name through the host's il2cpp_set_find_plugin_callback (PC host's
// Plugins/x86_64 and --plugins lookup). Returns an empty string if no callback is set or if the
// callback did not map the name to a different path.
std::string resolve_host_plugin(const char* module_name) {
    if (!g_plugin_cb || !module_name || !*module_name || std::strcmp(module_name, "__Internal") == 0) return {};
#ifdef _WIN32
    std::vector<char16_t> u16 = utf8_to_utf16(module_name, std::strlen(module_name));
    std::wstring wname(u16.size(), L'\0');
    for (size_t i = 0; i < u16.size(); ++i) wname[i] = static_cast<wchar_t>(u16[i]);
    const wchar_t* res = g_plugin_cb(wname.c_str());
    if (!res || res == wname.c_str() || std::wcscmp(res, wname.c_str()) == 0) return {};
    const size_t rlen = std::wcslen(res);
    return utf16_to_utf8(reinterpret_cast<const char16_t*>(res), static_cast<int32_t>(rlen));
#else
    const char* res = g_plugin_cb(module_name);
    if (!res || res == module_name || std::strcmp(res, module_name) == 0) return {};
    return std::string(res);
#endif
}

#ifdef _WIN32
HMODULE load_plugin_altered_search(const std::string& utf8_path) {
    std::vector<char16_t> u16 = utf8_to_utf16(utf8_path.c_str(), utf8_path.size());
    std::wstring wpath(u16.size(), L'\0');
    for (size_t i = 0; i < u16.size(); ++i) wpath[i] = static_cast<wchar_t>(u16[i]);
    return ::LoadLibraryExW(wpath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}
#endif

}  // namespace

// Itanium C++ ABI mangling of Dn2CppPInvokeResolverInvoke's intptr_t return differs between
// Win64 LLP64 (`long long` -> `x`) and Unix LP64 (`long` -> `l`).
#if defined(_WIN32)
#define RADICAL_PINVOKE_SET_RESOLVER_MANGLED _Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFxS2_P12Dn2CppStringS0_iiE
#elif defined(__LP64__)
#define RADICAL_PINVOKE_SET_RESOLVER_MANGLED _Z27dn2cpp_pinvoke_set_resolverPKcP12Dn2CppObjectPFlS2_P12Dn2CppStringS0_iiE
#else
#error "Unsupported ABI for RADICAL_DN2CPP_WRAP_PINVOKE"
#endif
#define RADICAL_CONCAT_IMPL(a, b) a##b
#define RADICAL_CONCAT(a, b) RADICAL_CONCAT_IMPL(a, b)
#define RADICAL_REAL_PINVOKE_SET_RESOLVER RADICAL_CONCAT(__real_, RADICAL_PINVOKE_SET_RESOLVER_MANGLED)
#define RADICAL_WRAP_PINVOKE_SET_RESOLVER RADICAL_CONCAT(__wrap_, RADICAL_PINVOKE_SET_RESOLVER_MANGLED)

extern "C" {
void RADICAL_REAL_PINVOKE_SET_RESOLVER(const char* assemblyName, Dn2CppObject* resolver,
                                       Dn2CppPInvokeResolverInvoke invoke);
void* __real__Z31dn2cpp_native_library_load_namePKciii(const char* name, int32_t throwOnError,
                                                       int32_t searchPathHasValue, int32_t searchPathValue);
void* __real__Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii(Dn2CppString* name, int32_t throwOnError,
                                                                      int32_t searchPathHasValue,
                                                                      int32_t searchPathValue);
void* __real__Z22dn2cpp_pinvoke_resolvePKcS0_S0_ii(const char* moduleName, const char* entryPoint,
                                                   const char* assemblyName, int32_t searchPathHasValue,
                                                   int32_t searchPathValue);

void RADICAL_WRAP_PINVOKE_SET_RESOLVER(const char* assemblyName, Dn2CppObject* resolver,
                                       Dn2CppPInvokeResolverInvoke invoke) {
    // Serialize with both concurrent SetDllImportResolver calls and P/Invoke lookups so a second thread
    // can never observe duplicate-registration before g_local_resolvers publishes the resolver.
    std::lock_guard<radical::platform::Mutex> lk(g_local_resolvers_mu);
    // Let dn2cpp validate arguments, check duplicates, and GC-root the resolver first.
    RADICAL_REAL_PINVOKE_SET_RESOLVER(assemblyName, resolver, invoke);
    g_local_resolvers[assemblyName] = HostPInvokeResolver{resolver, invoke};
}

void* __wrap__Z31dn2cpp_native_library_load_namePKciii(const char* name, int32_t throwOnError,
                                                       int32_t searchPathHasValue, int32_t searchPathValue) {
    const std::string mapped = resolve_host_plugin(name);
    if (!mapped.empty()) {
#ifdef _WIN32
        if (searchPathHasValue == 0) {
            if (HMODULE mod = load_plugin_altered_search(mapped)) return static_cast<void*>(mod);
        }
#endif
        return __real__Z31dn2cpp_native_library_load_namePKciii(mapped.c_str(), throwOnError, searchPathHasValue,
                                                                searchPathValue);
    }
    return __real__Z31dn2cpp_native_library_load_namePKciii(name, throwOnError, searchPathHasValue, searchPathValue);
}

void* __wrap__Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii(Dn2CppString* name, int32_t throwOnError,
                                                                      int32_t searchPathHasValue,
                                                                      int32_t searchPathValue) {
    if (!name) {
        return __real__Z34dn2cpp_native_library_load_by_nameP12Dn2CppStringiii(name, throwOnError, searchPathHasValue,
                                                                              searchPathValue);
    }
    const std::string narrow = utf16_to_utf8(reinterpret_cast<const char16_t*>(name->chars), name->length);
    return __wrap__Z31dn2cpp_native_library_load_namePKciii(narrow.c_str(), throwOnError, searchPathHasValue,
                                                            searchPathValue);
}

void* __wrap__Z22dn2cpp_pinvoke_resolvePKcS0_S0_ii(const char* moduleName, const char* entryPoint,
                                                   const char* assemblyName, int32_t searchPathHasValue,
                                                   int32_t searchPathValue) {
    // 1. Honor any managed DllImportResolver registered for this assembly first, passing the
    //    original declared moduleName (never the host-mapped plugin path).
    HostPInvokeResolver local{};
    if (assemblyName) {
        std::lock_guard<radical::platform::Mutex> lk(g_local_resolvers_mu);
        auto it = g_local_resolvers.find(assemblyName);
        if (it != g_local_resolvers.end()) local = it->second;
    }
    void* handle = nullptr;
    if (local.resolver && local.invoke && moduleName) {
        Dn2CppString* managedName =
            dn2cpp_string_from_utf8(moduleName, static_cast<int32_t>(std::strlen(moduleName)));
        handle = reinterpret_cast<void*>(
            local.invoke(local.resolver, managedName, assemblyName, searchPathHasValue, searchPathValue));
    }
    // 2. Fall back to host plugin lookup + dn2cpp's platform loader.
    if (!handle) {
        handle = __wrap__Z31dn2cpp_native_library_load_namePKciii(moduleName, 1, searchPathHasValue, searchPathValue);
    }
#ifdef _WIN32
    void* symbol = reinterpret_cast<void*>(::GetProcAddress(static_cast<HMODULE>(handle), entryPoint));
#else
    void* symbol = ::dlsym(handle, entryPoint);
#endif
    if (!symbol) dn2cpp_throw_entry_point_not_found(entryPoint);
    return symbol;
}
}  // extern "C"
#endif  // RADICAL_DN2CPP_WRAP_PINVOKE

RADICAL_DN2CPP_EXPORT void il2cpp_add_internal_call(const char* name, Il2CppMethodPointer method) {
    if (!name) return;
    std::lock_guard<radical::platform::Mutex> lk(g_icall_mu);
    g_icalls[name] = method;
    const char* lp = std::strchr(name, '(');
    if (lp) {
        std::string short_name(name, static_cast<size_t>(lp - name));
        if (g_icalls.find(short_name) == g_icalls.end()) {
            g_icalls[short_name] = method;
        }
    }
}

RADICAL_DN2CPP_EXPORT Il2CppMethodPointer il2cpp_resolve_icall(const char* name) {
    return reinterpret_cast<Il2CppMethodPointer>(dn2cpp_radical_resolve_icall(name));
}

RADICAL_DN2CPP_EXPORT void il2cpp_free(void* ptr) { std::free(ptr); }

RADICAL_DN2CPP_EXPORT Il2CppDomain* il2cpp_domain_get() { return &g_domain; }

RADICAL_DN2CPP_EXPORT const Il2CppAssembly** il2cpp_domain_get_assemblies(const Il2CppDomain* domain, size_t* size) {
    (void)domain;
    if (size) *size = g_assemblies.size();
    return g_assemblies.empty() ? nullptr : const_cast<const Il2CppAssembly**>(g_assemblies.data());
}

RADICAL_DN2CPP_EXPORT const Il2CppImage* il2cpp_assembly_get_image(const Il2CppAssembly* assembly) {
    return assembly ? assembly->image : nullptr;
}

RADICAL_DN2CPP_EXPORT const char* il2cpp_image_get_name(const Il2CppImage* image) {
    return (image && image->desc && image->desc->image_name) ? image->desc->image_name : "";
}

RADICAL_DN2CPP_EXPORT size_t il2cpp_image_get_class_count(const Il2CppImage* image) {
    return image ? image->classes.size() : 0;
}

RADICAL_DN2CPP_EXPORT const Il2CppClass* il2cpp_image_get_class(const Il2CppImage* image, size_t index) {
    if (!image || index >= image->classes.size()) return nullptr;
    return image->classes[index];
}

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_class_from_name(const Il2CppImage* image, const char* ns, const char* name) {
    if (!image || !name) return nullptr;
    ensure_class_index(image);
    const size_t cap = image->class_index.size();
    if (cap == 0) return nullptr;
    const char* want_ns = ns ? ns : "";
    const size_t mask = cap - 1;
    size_t slot = hash_ns_name(want_ns, name) & mask;
    while (Il2CppClass* k = image->class_index[slot]) {
        if (std::strcmp(class_namespace_cstr(k), want_ns) == 0 &&
            std::strcmp(class_name_cstr(k), name) == 0) {
            return k;
        }
        slot = (slot + 1) & mask;
    }
    return nullptr;
}

RADICAL_DN2CPP_EXPORT const MethodInfo* il2cpp_class_get_methods(Il2CppClass* klass, void** iter) {
    if (!klass || !iter) return nullptr;
    ensure_methods(klass);
    const uint32_t count = class_method_count(klass);
    uintptr_t idx = reinterpret_cast<uintptr_t>(*iter);
    if (idx >= count) return nullptr;
    *iter = reinterpret_cast<void*>(idx + 1);
    return &klass->methods[idx];
}

RADICAL_DN2CPP_EXPORT const MethodInfo* il2cpp_class_get_method_from_name(Il2CppClass* klass, const char* name, int argc) {
    if (!klass || !name) return nullptr;
    for (Il2CppClass* cur = klass; cur; cur = cur->parent) {
        ensure_methods(cur);
        const uint32_t count = class_method_count(cur);
        for (uint32_t i = 0; i < count; ++i) {
            const MethodInfo& m = cur->methods[i];
            if (std::strcmp(m.desc->name, name) == 0 &&
                (argc < 0 || static_cast<int>(m.desc->param_count) == argc)) {
                return &m;
            }
        }
    }
    return nullptr;
}

RADICAL_DN2CPP_EXPORT FieldInfo* il2cpp_class_get_fields(Il2CppClass* klass, void** iter) {
    if (!klass || !iter) return nullptr;
    ensure_fields(klass);
    const uint32_t count = class_field_count(klass);
    uintptr_t idx = reinterpret_cast<uintptr_t>(*iter);
    if (idx >= count) return nullptr;
    *iter = reinterpret_cast<void*>(idx + 1);
    return &klass->fields[idx];
}

RADICAL_DN2CPP_EXPORT FieldInfo* il2cpp_class_get_field_from_name(Il2CppClass* klass, const char* name) {
    if (!klass || !name) return nullptr;
    for (Il2CppClass* cur = klass; cur; cur = cur->parent) {
        ensure_fields(cur);
        const uint32_t count = class_field_count(cur);
        for (uint32_t i = 0; i < count; ++i) {
            FieldInfo& f = cur->fields[i];
            if (std::strcmp(f.desc->name, name) == 0) return &f;
        }
    }
    return nullptr;
}

RADICAL_DN2CPP_EXPORT const char* il2cpp_class_get_name(Il2CppClass* klass) {
    if (!klass) return "";
    return klass->desc ? klass->desc->name : (klass->dyn ? klass->dyn->name.c_str() : "");
}

RADICAL_DN2CPP_EXPORT const char* il2cpp_class_get_namespace(Il2CppClass* klass) {
    if (!klass) return "";
    if (klass->desc) return klass->desc->namespaze ? klass->desc->namespaze : "";
    return klass->dyn ? klass->dyn->ns.c_str() : "";
}

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_class_get_parent(Il2CppClass* klass) { return klass ? klass->parent : nullptr; }
RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_class_get_declaring_type(Il2CppClass* klass) { return klass ? klass->declaring_type : nullptr; }
RADICAL_DN2CPP_EXPORT const Il2CppImage* il2cpp_class_get_image(Il2CppClass* klass) { return klass ? klass->image : nullptr; }
RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_class_from_type(const Il2CppType* type) { return type ? type->klass : nullptr; }
RADICAL_DN2CPP_EXPORT const Il2CppType* il2cpp_class_get_type(Il2CppClass* klass) { return klass ? klass->byval_arg : nullptr; }

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_class_from_system_type(Il2CppReflectionType* type) {
    if (!type) return nullptr;
    auto* rt = reinterpret_cast<Dn2CppType*>(type);
    return class_from_ti(rt->typeInfo);
}

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_class_get_element_class(Il2CppClass* klass) {
    return klass ? klass->element_class : nullptr;
}

RADICAL_DN2CPP_EXPORT bool il2cpp_class_is_valuetype(const Il2CppClass* klass) {
    if (!klass) return false;
    if (klass->desc) return klass->desc->is_valuetype;
    return klass->ti && ((klass->ti->flags & DN2CPP_TF_VALUETYPE) != 0);
}

RADICAL_DN2CPP_EXPORT bool il2cpp_class_is_enum(const Il2CppClass* klass) {
    if (!klass) return false;
    if (klass->desc) return klass->desc->is_enum;
    return klass->ti && ((klass->ti->flags & DN2CPP_TF_ENUM) != 0);
}

RADICAL_DN2CPP_EXPORT bool il2cpp_class_is_subclass_of(Il2CppClass* klass, Il2CppClass* klassc, bool check_interfaces) {
    if (!klass || !klassc) return false;
    if (klass == klassc) return true;
    if (klass->ti && klassc->ti) {
        if (ti_is_subclass_of(klass->ti, klassc->ti, check_interfaces)) return true;
        if (klass->ti->base) return false;
    }
    // Older metadata-only stubs have a descriptor parent but no TypeInfo base.
    Il2CppClass* cur = klass->parent;
    for (int depth = 0; cur && depth < 128; ++depth, cur = cur->parent) {
        if (cur == klassc) return true;
        if (cur->ti && klassc->ti && ti_is_subclass_of(cur->ti, klassc->ti, check_interfaces)) return true;
    }
    return false;
}

RADICAL_DN2CPP_EXPORT int32_t il2cpp_class_value_size(Il2CppClass* klass, uint32_t* align) {
    if (!klass) return 0;
    if (klass->desc) {
        if (align) *align = klass->desc->value_align ? klass->desc->value_align : 4u;
        return klass->desc->value_size;
    }
    if (klass->dyn && klass->dyn->value_size > 0) {
        if (align) *align = klass->dyn->value_align ? klass->dyn->value_align : 4u;
        return klass->dyn->value_size;
    }
    if (align) *align = 4u;
    if (klass->ti && klass->ti->enum_underlying()) {
        Il2CppClass* under = class_from_ti(klass->ti->enum_underlying());
        if (under) return il2cpp_class_value_size(under, align);
    }
    return klass->ti ? klass->ti->instanceSize : 0;
}

RADICAL_DN2CPP_EXPORT int32_t il2cpp_class_instance_size(Il2CppClass* klass) {
    if (!klass) return 0;
    if (klass->desc) return klass->desc->instance_size;
    if (klass->ti == &dn2cpp_object_type) return static_cast<int32_t>(sizeof(Dn2CppObject));
    return klass->ti ? klass->ti->instanceSize : static_cast<int32_t>(sizeof(Dn2CppObject));
}

RADICAL_DN2CPP_EXPORT const char* il2cpp_method_get_name(const MethodInfo* method) {
    return (method && method->desc) ? method->desc->name : "";
}

RADICAL_DN2CPP_EXPORT uint32_t il2cpp_method_get_flags(const MethodInfo* method, uint32_t* iflags) {
    if (!method || !method->desc) {
        if (iflags) *iflags = 0;
        return 0;
    }
    if (iflags) *iflags = method->desc->iflags;
    return method->desc->flags;
}

RADICAL_DN2CPP_EXPORT uint32_t il2cpp_method_get_param_count(const MethodInfo* method) {
    return (method && method->desc) ? method->desc->param_count : 0;
}

RADICAL_DN2CPP_EXPORT const Il2CppType* il2cpp_method_get_param(const MethodInfo* method, uint32_t index) {
    if (!method || !method->desc || !method->desc->param_types || index >= method->desc->param_count) return nullptr;
    return type_from_desc(method->desc->param_types[index]);
}

RADICAL_DN2CPP_EXPORT const Il2CppType* il2cpp_method_get_return_type(const MethodInfo* method) {
    if (!method || !method->desc) return nullptr;
    return type_from_desc(method->desc->return_type);
}

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_method_get_class(const MethodInfo* method) { return method ? method->klass : nullptr; }
RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_method_get_declaring_type(const MethodInfo* method) { return method ? method->klass : nullptr; }
RADICAL_DN2CPP_EXPORT bool il2cpp_method_is_instance(const MethodInfo* method) { return method && method->desc && method->desc->is_instance; }

RADICAL_DN2CPP_EXPORT int il2cpp_type_get_type(const Il2CppType* type) {
    return (type && type->desc) ? type->desc->type_enum : 0x01;
}

RADICAL_DN2CPP_EXPORT bool il2cpp_type_is_byref(const Il2CppType* type) {
    return type && type->desc && type->desc->byref;
}

RADICAL_DN2CPP_EXPORT char* il2cpp_type_get_name(const Il2CppType* type) {
    const char* s = (type && type->desc && type->desc->full_name) ? type->desc->full_name : "";
    size_t len = std::strlen(s);
    char* out = static_cast<char*>(std::malloc(len + 1));
    std::memcpy(out, s, len + 1);
    return out;
}

RADICAL_DN2CPP_EXPORT Il2CppObject* il2cpp_type_get_object(const Il2CppType* type) {
    if (!type || !type->desc || !type->desc->ti) return nullptr;
    return reinterpret_cast<Il2CppObject*>(dn2cpp_get_type_from_handle(type->desc->ti));
}

RADICAL_DN2CPP_EXPORT size_t il2cpp_field_get_offset(FieldInfo* field) {
    if (!field || !field->desc) return 0;
    return field->desc->offset == kRadicalInvalidFieldOffset ? static_cast<size_t>(-1) : static_cast<size_t>(field->desc->offset);
}
RADICAL_DN2CPP_EXPORT const char* il2cpp_field_get_name(FieldInfo* field) { return (field && field->desc) ? field->desc->name : ""; }
RADICAL_DN2CPP_EXPORT const Il2CppType* il2cpp_field_get_type(FieldInfo* field) { return field ? field->type : nullptr; }
RADICAL_DN2CPP_EXPORT int il2cpp_field_get_flags(FieldInfo* field) { return (field && field->desc) ? field->desc->flags : 0; }

RADICAL_DN2CPP_EXPORT Il2CppObject* il2cpp_object_new(const Il2CppClass* klass) {
    if (!klass) return nullptr;
    size_t sz = static_cast<size_t>(il2cpp_class_instance_size(const_cast<Il2CppClass*>(klass)));
    if (sz < sizeof(Dn2CppObject)) sz = sizeof(Dn2CppObject);
    auto* o = static_cast<Dn2CppObject*>(dn2cpp_alloc(sz));
    o->type = klass->ti;
    if (klass->ti && (klass->ti->flags & DN2CPP_TF_VALUETYPE) == 0 && klass->ti->finalizer() != nullptr)
        dn2cpp_register_finalizer(o);
    return reinterpret_cast<Il2CppObject*>(o);
}

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_object_get_class(Il2CppObject* obj) {
    if (!obj) return nullptr;
    return class_from_ti(reinterpret_cast<Dn2CppObject*>(obj)->type);
}

// Whether il2cpp_runtime_invoke can call the method: callers that may meet a method this build couldn't compile ask
// first instead of taking the exception.
namespace {
// System.Object's constructor does nothing, and dn2cpp's System.Object is a built-in type with no compiled body: a
// serialized class without a parameterless constructor of its own reaches it when the engine looks one up by name.
bool is_object_ctor(const MethodInfo* method) {
    const Dn2CppTypeInfo* dti = method->klass ? method->klass->ti : nullptr;
    return dti == &dn2cpp_object_type && method->desc->is_instance &&
           method->desc->param_count == 0 && method->desc->name && std::strcmp(method->desc->name, ".ctor") == 0;
}
}  // namespace

RADICAL_DN2CPP_EXPORT bool radical_method_invokable(const MethodInfo* method) {
    return method && method->desc && (method->desc->invoker || is_object_ctor(method));
}

RADICAL_DN2CPP_EXPORT Il2CppString* il2cpp_string_new(const char* str);

namespace {
Dn2CppExceptionObject* new_exception(const Dn2CppTypeInfo* ti, const char* msg) {
    size_t sz = sizeof(Dn2CppExceptionObject);
    if (ti->instanceSize > 0 && static_cast<size_t>(ti->instanceSize) > sz) sz = static_cast<size_t>(ti->instanceSize);
    auto* ex = static_cast<Dn2CppExceptionObject*>(dn2cpp_alloc(sz));
    ex->type = ti;
    auto* message = reinterpret_cast<Dn2CppString*>(il2cpp_string_new(msg));
    dn2cpp_gc_write_barrier(&ex->message);
    ex->message = message;
    return ex;
}

void store_exception(Il2CppException** dst, Dn2CppObject* ex) {
    dn2cpp_gc_write_barrier_if_heap(dst);
    *dst = reinterpret_cast<Il2CppException*>(ex);
}

// A method whose row has no invoker (its body was never compiled, or the backend can't call it by reflection): as
// libil2cpp does for a method without AOT code, the call raises a System.ExecutionEngineException naming it, so the
// caller (managed::invoke) sees a failure instead of a null result. Logged once per method to the diagnostics sink.
// Runs on a thread already registered with the collector (il2cpp_runtime_invoke registers it first), since the
// exception is a managed allocation.
Dn2CppObject* no_invoker_exception(const MethodInfo* method) {
    const char* ns = method->klass ? il2cpp_class_get_namespace(method->klass) : "";
    const char* cls = method->klass ? il2cpp_class_get_name(method->klass) : "?";
    char msg[512];
    std::snprintf(msg, sizeof msg, "Attempting to call method '%s%s%s::%s' for which no invoker was generated "
                  "(not compiled, or a signature the backend can't invoke)",
                  ns && *ns ? ns : "", ns && *ns ? "." : "", cls ? cls : "?",
                  method->desc->name ? method->desc->name : "?");
    bool emit_msg = false;
    bool emit_cap = false;
    {
        static radical::platform::Mutex logged_mutex;
        static std::unordered_set<const MethodInfo*> logged;
        static bool cap_notified = false;
        std::lock_guard<radical::platform::Mutex> lock(logged_mutex);
        if (logged.find(method) == logged.end()) {
            if (logged.size() < 512) {
                logged.insert(method);
                emit_msg = true;
            } else if (!cap_notified) {
                cap_notified = true;
                emit_cap = true;
            }
        }
    }
    if (emit_msg) {
        dn2cpp_diag_printf("il2cpp_runtime_invoke: %s", msg);
    } else if (emit_cap) {
        dn2cpp_diag_printf(
            "il2cpp_runtime_invoke: more than 512 distinct no-invoker methods; further ones not logged");
    }
    // The backend roots System.ExecutionEngineException and hands its type over in the module registration; a module
    // generated before that has none, and gets System.Exception.
    const RadicalModuleRegistration* reg = dn2cpp_radical_get_module_reg();
    const Dn2CppTypeInfo* ti =
        reg && reg->execution_engine_exception_ti ? reg->execution_engine_exception_ti : &dn2cpp_exception_type;
    return new_exception(ti, msg);
}

// A value type's instance method takes its receiver boxed, as libil2cpp's runtime_invoke does (the invoker steps over
// the object header). A caller may pass a pointer to the unboxed value instead (Mono's convention): that one is boxed
// for the call and the value copied back after it, so the method's writes land in the caller's storage.
// Identify genuine heap boxes via Boehm's GC_base/GC_size before reading the object header so we never read past a
// small unboxed value type or misclassify an unboxed struct whose first bytes happen to equal `ti`.
bool is_boxed_as(const void* obj, const Dn2CppTypeInfo* ti) {
    if (!obj || !ti) return false;
#ifdef DN2CPP_USE_BOEHM_GC
    if (GC_base(const_cast<void*>(obj)) != obj) return false;
    const size_t min_size = sizeof(Dn2CppObject) + static_cast<size_t>(ti->instanceSize > 0 ? ti->instanceSize : 0);
    if (GC_size(obj) < min_size) return false;
#else
#error "dn2cpp_radical requires DN2CPP_USE_BOEHM_GC for safe boxed value-type detection"
#endif
    return reinterpret_cast<const Dn2CppObject*>(obj)->type == ti;
}
using Dn2CppInvoker = Dn2CppObject* (*)(Dn2CppObject* self, Dn2CppObject** args, const Dn2CppTypeInfo* retTi);

inline bool class_cctor_is_done(const Il2CppClass* klass) {
    if (!klass || !klass->desc || !klass->desc->cctor_ensure) return true;
    // Only trust dn2cpp's own completion flag (released by dn2cpp_cctor_run_once after the body returns normally).
    // A normal return from cctor_ensure() alone does not prove completion: a recursive re-entry from an in-flight
    // initializer started outside the bridge also returns normally and may later fail.
    return klass->desc->cctor_done &&
           klass->desc->cctor_done->load(std::memory_order_acquire) != 0;
}

inline void ensure_class_cctor(Il2CppClass* klass) {
    if (!klass || !klass->desc || !klass->desc->cctor_ensure) return;
    if (klass->desc->cctor_done &&
        klass->desc->cctor_done->load(std::memory_order_acquire) != 0)
        return;
    klass->desc->cctor_ensure();
}

// The caller can supply stack storage or an interior pointer into a managed object.
// Boehm rescans a large object in full if even one of its blocks is dirty.
void copy_to_caller(void* dst, const void* src, size_t size) {
    dn2cpp_gc_write_barrier_if_heap(dst);
    std::memcpy(dst, src, size);
}

[[gnu::noinline, gnu::cold]] Il2CppObject* runtime_invoke_slow(const MethodInfo* method, void* obj, void** params,
                                                               Dn2CppInvoker inv, const Dn2CppTypeInfo* dti,
                                                               const Dn2CppTypeInfo* ret_ti) {
    const uint32_t pc = method->desc->param_count;
    // Root freshly boxed arguments in GC-scanned storage (stack for <= 16 args, GC heap otherwise)
    // so a collection triggered while boxing arg[k] cannot reclaim arg[0..k-1].
    Dn2CppObject* stack_boxed[16] = {};
    Dn2CppObject** boxed = nullptr;
    if (pc > 0) {
        if (pc <= 16) {
            boxed = stack_boxed;
        } else {
            boxed = static_cast<Dn2CppObject**>(dn2cpp_alloc(pc * sizeof(Dn2CppObject*)));
        }
    }
    for (uint32_t i = 0; i < pc; ++i) {
        if (!params || !params[i]) continue;
        const RadicalTypeDesc* ptd = method->desc->param_types ? method->desc->param_types[i] : nullptr;
        const Dn2CppTypeInfo* pti = ptd ? ptd->ti : nullptr;
        auto* arg = reinterpret_cast<Dn2CppObject*>(params[i]);
        if (pti && !ptd->byref && (pti->flags & DN2CPP_TF_VALUETYPE))
            arg = box_value_for_ti(pti, params[i]);
        // Boxing can advance the collector, so dirty each heap slot after boxing, just before its store.
        if (boxed != stack_boxed) dn2cpp_gc_write_barrier(&boxed[i]);
        boxed[i] = arg;
    }
    Dn2CppObject* self = reinterpret_cast<Dn2CppObject*>(obj);
    // Copy mutated bytes back to an unboxed value-type receiver even when the invoked method throws.
    struct UnboxedWriteBack {
        void* dst = nullptr;
        Dn2CppObject* box = nullptr;
        size_t size = 0;
        ~UnboxedWriteBack() {
            if (dst && box && size > 0)
                copy_to_caller(dst, reinterpret_cast<const uint8_t*>(box) + sizeof(Dn2CppObject), size);
        }
    } write_back;
    if (obj && method->desc->is_instance && dti && (dti->flags & DN2CPP_TF_VALUETYPE) && !is_boxed_as(obj, dti)) {
        self = dn2cpp_box_by_handle(dti, obj);
        if (self && dti->instanceSize > 0) {
            write_back.dst = obj;
            write_back.box = self;
            write_back.size = static_cast<size_t>(dti->instanceSize);
        }
    }
    Dn2CppObject* res = inv(self, boxed, ret_ti);
    // Keep `boxed` and the receiver live on stack across the entire call so the GC scans them until inv() returns.
    Dn2CppObject* const* volatile keep_boxed = boxed;
    Dn2CppObject* volatile keep_self = self;
    (void)keep_boxed;
    (void)keep_self;
    return reinterpret_cast<Il2CppObject*>(res);
}
}  // namespace

RADICAL_DN2CPP_EXPORT void* radical_method_direct_void0(const MethodInfo* method) {
    if (!method || !method->desc || !method->desc->invoker || method->desc->direct_kind != kRadicalDirectVoid0)
        return nullptr;
    if (!class_cctor_is_done(method->klass)) return nullptr;
    return method->desc->invoker;
}

RADICAL_DN2CPP_EXPORT Il2CppException* radical_invoke_direct_void0(void* fn, Il2CppObject* self) {
    if (!fn) return nullptr;
    auto* obj = reinterpret_cast<Dn2CppObject*>(self);
    try {
        reinterpret_cast<void (*)(Dn2CppObject*)>(fn)(obj);
        Dn2CppObject* volatile keep_self = obj;
        (void)keep_self;
        return nullptr;
    } catch (Dn2CppException& e) {
        return reinterpret_cast<Il2CppException*>(e.obj);
    }
}

RADICAL_DN2CPP_EXPORT void* radical_method_direct_bool0(const MethodInfo* method) {
    if (!method || !method->desc || !method->desc->invoker || method->desc->direct_kind != kRadicalDirectBool0)
        return nullptr;
    if (!class_cctor_is_done(method->klass)) return nullptr;
    return method->desc->invoker;
}

RADICAL_DN2CPP_EXPORT Il2CppException* radical_invoke_direct_bool0(void* fn, Il2CppObject* self, bool* out_result) {
    if (out_result) *out_result = false;
    if (!fn) return nullptr;
    auto* obj = reinterpret_cast<Dn2CppObject*>(self);
    try {
        const int32_t r = reinterpret_cast<int32_t (*)(Dn2CppObject*)>(fn)(obj);
        Dn2CppObject* volatile keep_self = obj;
        (void)keep_self;
        if (out_result) *out_result = (r != 0);
        return nullptr;
    } catch (Dn2CppException& e) {
        return reinterpret_cast<Il2CppException*>(e.obj);
    }
}

RADICAL_DN2CPP_EXPORT void* radical_method_direct_obj0(const MethodInfo* method) {
    if (!method || !method->desc || !method->desc->invoker || method->desc->direct_kind != kRadicalDirectObj0)
        return nullptr;
    if (!class_cctor_is_done(method->klass)) return nullptr;
    return method->desc->invoker;
}

RADICAL_DN2CPP_EXPORT Il2CppException* radical_invoke_direct_obj0(void* fn, Il2CppObject* self,
                                                                  Il2CppObject** out_result) {
    if (out_result) *out_result = nullptr;
    if (!fn) return nullptr;
    auto* obj = reinterpret_cast<Dn2CppObject*>(self);
    try {
        Dn2CppObject* r = reinterpret_cast<Dn2CppObject* (*)(Dn2CppObject*)>(fn)(obj);
        Dn2CppObject* volatile keep_self = obj;
        (void)keep_self;
        if (out_result) *out_result = reinterpret_cast<Il2CppObject*>(r);
        return nullptr;
    } catch (Dn2CppException& e) {
        return reinterpret_cast<Il2CppException*>(e.obj);
    }
}

RADICAL_DN2CPP_EXPORT Il2CppObject* il2cpp_runtime_invoke(const MethodInfo* method, void* obj, void** params,
                                                          Il2CppException** exc) {
    if (exc) *exc = nullptr;
    if (!method || !method->desc) return nullptr;
    if (!method->desc->invoker && is_object_ctor(method)) return nullptr;

    void* raw_inv = method->desc->invoker;

    try {
        ensure_current_thread_registered();
        if (!raw_inv) {
            if (exc) store_exception(exc, no_invoker_exception(method));
            return nullptr;
        }
        ensure_class_cctor(method->klass);
        const uint8_t dk = method->desc->direct_kind;
        if (dk != kRadicalDirectNone) {
            auto* self = reinterpret_cast<Dn2CppObject*>(obj);
            if (dk == kRadicalDirectVoid0) {
                reinterpret_cast<void (*)(Dn2CppObject*)>(raw_inv)(self);
                Dn2CppObject* volatile keep_self = self;
                (void)keep_self;
                return nullptr;
            }
            if (dk == kRadicalDirectBool0) {
                const int32_t r = reinterpret_cast<int32_t (*)(Dn2CppObject*)>(raw_inv)(self);
                Dn2CppObject* volatile keep_self = self;
                (void)keep_self;
                uint8_t b = r != 0 ? 1u : 0u;
                return reinterpret_cast<Il2CppObject*>(dn2cpp_box_by_handle(&dn2cpp_bool_type, &b));
            }
            if (dk == kRadicalDirectObj0) {
                Dn2CppObject* res = reinterpret_cast<Dn2CppObject* (*)(Dn2CppObject*)>(raw_inv)(self);
                Dn2CppObject* volatile keep_self = self;
                (void)keep_self;
                return reinterpret_cast<Il2CppObject*>(res);
            }
        }
        auto inv = reinterpret_cast<Dn2CppInvoker>(raw_inv);
        const uint32_t pc = method->desc->param_count;
        const Dn2CppTypeInfo* dti = method->klass ? method->klass->ti : nullptr;
        const Dn2CppTypeInfo* ret_ti = method->desc->return_type ? method->desc->return_type->ti : nullptr;
        // Fast path for zero-arg reference-type / static calls (Update, FixedUpdate, LateUpdate, MoveNext, etc.):
        // keeps stack_boxed[16] and value-type boxing/write-back out of this frame.
        if (pc == 0 && (!obj || !method->desc->is_instance || !dti || !(dti->flags & DN2CPP_TF_VALUETYPE))) {
            Dn2CppObject* self = reinterpret_cast<Dn2CppObject*>(obj);
            Dn2CppObject* res = inv(self, nullptr, ret_ti);
            Dn2CppObject* volatile keep_self = self;
            (void)keep_self;
            return reinterpret_cast<Il2CppObject*>(res);
        }
        return runtime_invoke_slow(method, obj, params, inv, dti, ret_ti);
    } catch (Dn2CppException& e) {
        if (exc) store_exception(exc, e.obj);
        return nullptr;
    }
}

RADICAL_DN2CPP_EXPORT void il2cpp_runtime_class_init(Il2CppClass* klass) { ensure_class_cctor(klass); }

namespace {
Il2CppString* string_from_utf8_fast(const char* str, size_t len) {
    if (!str || len == 0) return reinterpret_cast<Il2CppString*>(dn2cpp_string_literal(u"", 0));
    constexpr size_t kStackCap = 256;
    if (len <= kStackCap) {
        char16_t buf[kStackCap];
        const auto* p = reinterpret_cast<const uint8_t*>(str);
        size_t i = 0;
        size_t out = 0;
        while (i < len) {
            uint8_t c = p[i];
            if (c < 0x80) {
                buf[out++] = static_cast<char16_t>(c);
                ++i;
                continue;
            }
            uint32_t cp = 0;
            if ((c & 0xE0) == 0xC0 && i + 1 < len) {
                cp = ((c & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
                i += 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < len) {
                cp = ((c & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
                i += 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < len) {
                cp = ((c & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) | ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
                i += 4;
            } else {
                cp = 0xFFFD;
                i += 1;
            }
            if (cp <= 0xFFFF) {
                buf[out++] = static_cast<char16_t>(cp);
            } else {
                cp -= 0x10000;
                buf[out++] = static_cast<char16_t>(0xD800 + (cp >> 10));
                buf[out++] = static_cast<char16_t>(0xDC00 + (cp & 0x3FF));
            }
        }
        return reinterpret_cast<Il2CppString*>(dn2cpp_string_from_chars(buf, static_cast<int32_t>(out)));
    }
    auto u16 = utf8_to_utf16(str, len);
    return reinterpret_cast<Il2CppString*>(dn2cpp_string_from_chars(u16.data(), static_cast<int32_t>(u16.size())));
}
}  // namespace

RADICAL_DN2CPP_EXPORT Il2CppString* il2cpp_string_new(const char* str) {
    if (!str || str[0] == '\0') return reinterpret_cast<Il2CppString*>(dn2cpp_string_literal(u"", 0));
    return string_from_utf8_fast(str, std::strlen(str));
}

RADICAL_DN2CPP_EXPORT Il2CppString* il2cpp_string_new_len(const char* str, uint32_t length) {
    if (!str || length == 0) return reinterpret_cast<Il2CppString*>(dn2cpp_string_literal(u"", 0));
    return string_from_utf8_fast(str, length);
}

RADICAL_DN2CPP_EXPORT Il2CppString* il2cpp_string_new_utf16(const Il2CppChar* text, int32_t len) {
    if (!text || len <= 0) return reinterpret_cast<Il2CppString*>(dn2cpp_string_literal(u"", 0));
    return reinterpret_cast<Il2CppString*>(
        dn2cpp_string_from_chars(reinterpret_cast<const char16_t*>(text), len));
}

RADICAL_DN2CPP_EXPORT int32_t il2cpp_string_length(Il2CppString* str) {
    return str ? reinterpret_cast<Dn2CppString*>(str)->length : 0;
}

RADICAL_DN2CPP_EXPORT Il2CppChar* il2cpp_string_chars(Il2CppString* str) {
    if (!str) return nullptr;
    return const_cast<Il2CppChar*>(reinterpret_cast<const Il2CppChar*>(reinterpret_cast<Dn2CppString*>(str)->chars));
}

RADICAL_DN2CPP_EXPORT Il2CppArray* il2cpp_array_new(Il2CppClass* element_class, uintptr_t length) {
    if (!element_class || !element_class->ti) return nullptr;
    constexpr uint8_t kSzUncached = 0;
    constexpr uint8_t kSzRef = 1;
    constexpr uint8_t kSzI4 = 2;
    constexpr uint8_t kSzStruct = 3;
    constexpr uint8_t kSzPod = 4;
    constexpr uint8_t kSzFallback = 5;

    const bool valid_len = length <= static_cast<uintptr_t>(INT32_MAX);
    const int32_t len = static_cast<int32_t>(length);
    const uint8_t kind = element_class->sz_array_kind.load(std::memory_order_acquire);
    if (valid_len && kind != kSzUncached && kind != kSzFallback) {
        const Dn2CppTypeInfo* arr_ti = element_class->sz_array_ti;
        switch (kind) {
            case kSzRef:
                return reinterpret_cast<Il2CppArray*>(dn2cpp_newarr_ref_t(len, arr_ti));
            case kSzI4:
                return reinterpret_cast<Il2CppArray*>(dn2cpp_newarr_i4_t(len, arr_ti));
            case kSzStruct:
                return reinterpret_cast<Il2CppArray*>(
                    dn2cpp_newarr_n_t(len, element_class->sz_array_elem_size, arr_ti));
            case kSzPod:
                return reinterpret_cast<Il2CppArray*>(
                    dn2cpp_newarr_n_atomic_t(len, element_class->sz_array_elem_size, arr_ti));
            default:
                break;
        }
    }

    // First call per element class (or fallback for negative/unusual types): delegate to
    // dn2cpp_array_create_instance so it runs full element/layout validation and resolves
    // the exact SZ-array Dn2CppTypeInfo once, then cache the storage allocator on Il2CppClass.
    Dn2CppType* elem_ty = dn2cpp_get_type_from_handle(element_class->ti);
    Dn2CppObject* arr = dn2cpp_array_create_instance(elem_ty, &len, 1);
    if (kind == kSzUncached && arr && valid_len) {
        std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
        if (element_class->sz_array_kind.load(std::memory_order_relaxed) == kSzUncached) {
            const Dn2CppTypeInfo* el = element_class->ti;
            const Dn2CppTypeInfo* arr_ti = arr->type;
            uint8_t next_kind = kSzFallback;
            int32_t elem_size = 0;
            if (arr_ti && !dn2cpp_is_md_array(arr_ti) && dn2cpp_signature_kind(el) == 0) {
                const bool is_ref = dn2cpp_array_element_is_reference(el);
                const bool is_enum = (el->flags & DN2CPP_TF_ENUM) != 0;
                const Dn2CppTypeInfo* eff =
                    is_enum ? (el->enum_underlying() != nullptr ? el->enum_underlying() : &dn2cpp_int32_type) : el;
                const int32_t code = is_ref ? -1 : dn2cpp_prim_code(eff);
                if (is_ref) {
                    next_kind = kSzRef;
                    elem_size = static_cast<int32_t>(sizeof(Dn2CppObject*));
                } else if (!is_enum && code < 0 && el != &dn2cpp_intptr_type && el != &dn2cpp_uintptr_type) {
                    if (el->instanceSize > 0) {
                        next_kind = kSzStruct;
                        elem_size = el->instanceSize;
                    }
                } else if (eff == &dn2cpp_int32_type || eff == &dn2cpp_uint32_type) {
                    next_kind = kSzI4;
                    elem_size = 4;
                } else {
                    next_kind = kSzPod;
                    elem_size = (code >= 0) ? dn2cpp_prim_storage_width(code)
                                            : static_cast<int32_t>(sizeof(intptr_t));
                }
            }
            element_class->sz_array_ti = arr_ti;
            element_class->sz_array_elem_size = elem_size;
            element_class->sz_array_kind.store(next_kind, std::memory_order_release);
        }
    }
    return reinterpret_cast<Il2CppArray*>(arr);
}

RADICAL_DN2CPP_EXPORT uint32_t il2cpp_array_length(Il2CppArray* array) {
    if (!array) return 0;
    return static_cast<uint32_t>(dn2cpp_array_length_dyn(reinterpret_cast<Dn2CppObject*>(array)));
}

RADICAL_DN2CPP_EXPORT void* il2cpp_array_data_ptr(Il2CppArray* array) {
    return dn2cpp_pinned_data_addr(reinterpret_cast<Dn2CppObject*>(array));
}

RADICAL_DN2CPP_EXPORT uint32_t il2cpp_array_object_header_size() {
    Dn2CppArrayRef dummy{};
    return static_cast<uint32_t>(reinterpret_cast<const uint8_t*>(&dummy.data[0]) -
                                 reinterpret_cast<const uint8_t*>(&dummy));
}

RADICAL_DN2CPP_EXPORT void il2cpp_format_exception(const Il2CppException* ex, char* message, int message_size) {
    if (!message || message_size <= 0) return;
    if (!ex) {
        message[0] = '\0';
        return;
    }
    const auto* obj = reinterpret_cast<const Dn2CppObject*>(ex);
    const char* tname = (obj->type && obj->type->name) ? obj->type->name : "System.Exception";
    const auto* ex_obj = reinterpret_cast<const Dn2CppExceptionObject*>(ex);
    std::string msg = ex_obj->message ? utf16_to_utf8(ex_obj->message->chars, ex_obj->message->length) : "";
    std::string full = msg.empty() ? std::string(tname) : (std::string(tname) + ": " + msg);
    std::snprintf(message, static_cast<size_t>(message_size), "%s", full.c_str());
}

RADICAL_DN2CPP_EXPORT void il2cpp_format_stack_trace(const Il2CppException* ex, char* output, int output_size) {
    if (!output || output_size <= 0) return;
    output[0] = '\0';
    if (!ex) return;
    // The trace dn2cpp stamped at throw (function entries from the unwinder), resolved against the reflection
    // method table only now, when it is printed: a throw costs one stack capture, a run without one costs nothing.
    // Called while reporting an exception the caller already caught: the first call builds dn2cpp's frame index, and
    // a failure there (out of memory, malformed metadata) must not escape into that report.
    try {
        Dn2CppString* trace =
            dn2cpp_exception_stacktrace(reinterpret_cast<Dn2CppObject*>(const_cast<Il2CppException*>(ex)));
        if (!trace) return;
        std::string s = utf16_to_utf8(trace->chars, trace->length);
        std::snprintf(output, static_cast<size_t>(output_size), "%s", s.c_str());
    } catch (...) {
        std::snprintf(output, static_cast<size_t>(output_size), "%s", "(no stack)");
    }
}

RADICAL_DN2CPP_EXPORT void il2cpp_raise_exception(Il2CppException* ex) {
    dn2cpp_throw(reinterpret_cast<Dn2CppObject*>(ex));
}

RADICAL_DN2CPP_EXPORT Il2CppException* il2cpp_exception_from_name_msg(const Il2CppImage* image, const char* ns,
                                                                      const char* name, const char* msg) {
    Il2CppClass* k = il2cpp_class_from_name(image, ns, name);
    const Dn2CppTypeInfo* ti = (k && k->ti) ? k->ti : &dn2cpp_exception_type;
    return reinterpret_cast<Il2CppException*>(new_exception(ti, msg));
}

RADICAL_DN2CPP_EXPORT void il2cpp_current_thread_walk_frame_stack(Il2CppFrameWalkFunc func, void* user_data) {
    (void)func;
    (void)user_data;
}

RADICAL_DN2CPP_EXPORT Il2CppGCHandle il2cpp_gchandle_new(Il2CppObject* obj, bool pinned) {
    int32_t kind = pinned ? 3 : 2;  // GCHandleType.Pinned=3, Normal=2
    auto* target = reinterpret_cast<Dn2CppObject*>(obj);
    void* data_addr = pinned ? dn2cpp_pinned_data_addr(target) : nullptr;
    Dn2CppGCHandle h = dn2cpp_gchandle_alloc(target, data_addr, kind);
    return reinterpret_cast<Il2CppGCHandle>(dn2cpp_gchandle_to_intptr(h));
}

RADICAL_DN2CPP_EXPORT Il2CppGCHandle il2cpp_gchandle_new_weakref(Il2CppObject* obj, bool track_resurrection) {
    int32_t kind = track_resurrection ? 1 : 0;  // WeakTrackResurrection=1, Weak=0
    // Uses dn2cpp's public handle wrapper (uncollectable pooled Dn2CppGCHandleCell) so holding the
    // token in native heap memory keeps the weak cell alive without strongly rooting the target.
    Dn2CppGCHandle h = dn2cpp_gchandle_alloc(reinterpret_cast<Dn2CppObject*>(obj), nullptr, kind);
    return reinterpret_cast<Il2CppGCHandle>(dn2cpp_gchandle_to_intptr(h));
}

RADICAL_DN2CPP_EXPORT Il2CppObject* il2cpp_gchandle_get_target(Il2CppGCHandle handle) {
    intptr_t raw = reinterpret_cast<intptr_t>(handle);
    if (raw == 0) return nullptr;
    return reinterpret_cast<Il2CppObject*>(dn2cpp_gchandle_target(dn2cpp_gchandle_from_intptr(raw)));
}

RADICAL_DN2CPP_EXPORT void il2cpp_gchandle_free(Il2CppGCHandle handle) {
    intptr_t raw = reinterpret_cast<intptr_t>(handle);
    if (raw == 0) return;
    dn2cpp_gchandle_free_value(dn2cpp_gchandle_from_intptr(raw));
}

RADICAL_DN2CPP_EXPORT void il2cpp_gc_wbarrier_set_field(Il2CppObject* obj, void** targetAddress, void* object) {
    (void)obj;
    // Dirtied before the store (dn2cpp_gc_write_barrier): `object` is still in its argument until then.
    dn2cpp_gc_write_barrier(targetAddress);
    *targetAddress = object;
}

RADICAL_DN2CPP_EXPORT int il2cpp_class_get_flags(const Il2CppClass* klass) {
    return (klass && klass->desc) ? static_cast<int>(klass->desc->il_flags) : 0;
}

RADICAL_DN2CPP_EXPORT bool il2cpp_class_is_generic(const Il2CppClass* klass) {
    if (!klass) return false;
    if (klass->desc) return klass->desc->is_generic;
    return klass->ti && (klass->ti->genericArgCount > 0 || (klass->ti->flags & DN2CPP_TF_GENERICDEF));
}

RADICAL_DN2CPP_EXPORT int il2cpp_class_get_rank(const Il2CppClass* klass) {
    if (!klass) return 0;
    if (klass->desc) return 0;
    return klass->ti ? klass->ti->arrayRank : (klass->dyn ? klass->dyn->rank : 0);
}

RADICAL_DN2CPP_EXPORT const char* il2cpp_class_get_assemblyname(const Il2CppClass* klass) {
    if (!klass) return "";
    if (klass->image && klass->image->desc && klass->image->desc->assembly_name) {
        return klass->image->desc->assembly_name;
    }
    if (klass->desc && g_reg && klass->desc->assembly_index < g_reg->assembly_count) {
        const char* name = g_reg->assemblies[klass->desc->assembly_index]->assembly_name;
        if (name) return name;
    }
    return "";
}

RADICAL_DN2CPP_EXPORT void il2cpp_field_set_value(Il2CppObject* obj, FieldInfo* field, void* value) {
    if (!obj || !field || !field->desc) return;
    if ((field->desc->flags & 0x10) != 0) return;  // FIELD_ATTRIBUTE_STATIC
    if (field->desc->offset == kRadicalInvalidFieldOffset || field->desc->offset < sizeof(Dn2CppObject)) return;
    uint8_t* dst = reinterpret_cast<uint8_t*>(obj) + field->desc->offset;
    Il2CppClass* fk = field->type ? field->type->klass : nullptr;
    if (fk && il2cpp_class_is_valuetype(fk)) {
        if (!value) return;  // Value types need source bytes. A reference is the value itself and may be null.
        int32_t sz = il2cpp_class_value_size(fk, nullptr);
        // The struct may hold references (the type info doesn't say): dirtied before the copy, as any store.
        if (sz > 0) dn2cpp_gc_write_barrier(dst);
        if (sz > 0) std::memcpy(dst, value, static_cast<size_t>(sz));
    } else {
        dn2cpp_gc_write_barrier(dst);
        *reinterpret_cast<void**>(dst) = value;
    }
}

namespace {
void copy_field_value(FieldInfo* field, void* dst, const void* src) {
    Il2CppClass* fk = field->type ? field->type->klass : nullptr;
    if (fk && il2cpp_class_is_valuetype(fk)) {
        int32_t sz = il2cpp_class_value_size(fk, nullptr);
        if (sz > 0) copy_to_caller(dst, src, static_cast<size_t>(sz));
    } else {
        copy_to_caller(dst, src, sizeof(void*));
    }
}
}  // namespace

RADICAL_DN2CPP_EXPORT void il2cpp_field_get_value(Il2CppObject* obj, FieldInfo* field, void* value) {
    if (!obj || !field || !field->desc || !value) return;
    if ((field->desc->flags & 0x10) != 0) return;  // FIELD_ATTRIBUTE_STATIC
    if (field->desc->offset == kRadicalInvalidFieldOffset || field->desc->offset < sizeof(Dn2CppObject)) return;
    const uint8_t* src = reinterpret_cast<const uint8_t*>(obj) + field->desc->offset;
    copy_field_value(field, value, src);
}

RADICAL_DN2CPP_EXPORT void il2cpp_field_static_get_value(FieldInfo* field, void* value) {
    if (!field || !field->desc || !field->desc->static_addr_fn || !value) return;
    ensure_current_thread_registered();
    if (field->parent) il2cpp_runtime_class_init(field->parent);
    void* addr = field->desc->static_addr_fn();
    if (!addr) return;
    copy_field_value(field, value, addr);
}

RADICAL_DN2CPP_EXPORT void* il2cpp_object_unbox(Il2CppObject* obj) {
    if (!obj) return nullptr;
    return reinterpret_cast<uint8_t*>(obj) + sizeof(Dn2CppObject);
}

RADICAL_DN2CPP_EXPORT Il2CppObject* il2cpp_value_box(Il2CppClass* klass, void* data) {
    if (!klass || !klass->ti || !data) return nullptr;
    return reinterpret_cast<Il2CppObject*>(box_value_for_ti(klass->ti, data));
}

RADICAL_DN2CPP_EXPORT Il2CppThread* il2cpp_thread_current() { return &g_tls_thread; }

RADICAL_DN2CPP_EXPORT int64_t il2cpp_gc_get_heap_size() {
#ifdef DN2CPP_USE_BOEHM_GC
    GC_word heap_size = 0;
    GC_get_heap_usage_safe(&heap_size, nullptr, nullptr, nullptr, nullptr);
    return static_cast<int64_t>(heap_size);
#else
    return dn2cpp_gc_heap_size_bytes();
#endif
}

RADICAL_DN2CPP_EXPORT int64_t il2cpp_gc_get_used_size() {
#ifdef DN2CPP_USE_BOEHM_GC
    GC_word heap_size = 0;
    GC_word free_bytes = 0;
    GC_get_heap_usage_safe(&heap_size, &free_bytes, nullptr, nullptr, nullptr);
    return (heap_size > free_bytes) ? static_cast<int64_t>(heap_size - free_bytes) : 0;
#else
    int64_t h = dn2cpp_gc_heap_size_bytes();
    int64_t f = dn2cpp_gc_free_bytes();
    return (h > f) ? (h - f) : 0;
#endif
}

RADICAL_DN2CPP_EXPORT void* il2cpp_gc_alloc_fixed(size_t size) {
    if (size == 0) size = 1;
#ifdef DN2CPP_USE_BOEHM_GC
    void* p = GC_MALLOC_UNCOLLECTABLE(size);
    if (p) std::memset(p, 0, size);
    return p;
#else
    return std::calloc(1, size);
#endif
}

RADICAL_DN2CPP_EXPORT void il2cpp_gc_collect(int max_generations) {
    (void)max_generations;
    dn2cpp_gc_collect();
}

RADICAL_DN2CPP_EXPORT void il2cpp_gc_start_incremental_collection() {
#ifdef DN2CPP_USE_BOEHM_GC
    GC_start_incremental_collection();
#endif
}

RADICAL_DN2CPP_EXPORT void il2cpp_gc_set_max_time_slice_ns(int64_t ns) {
    g_max_time_slice_ns = ns;
#ifdef DN2CPP_USE_BOEHM_GC
    if (!g_stop_limit_pinned) {
        int64_t stop_ns = ns;
        if (g_stop_limit_cap_ns > 0 && stop_ns > g_stop_limit_cap_ns) stop_ns = g_stop_limit_cap_ns;
        apply_gc_stop_limit_ns(stop_ns);
    }
#endif
}

RADICAL_DN2CPP_EXPORT Il2CppThread* il2cpp_thread_attach(Il2CppDomain* domain) {
    (void)domain;
    g_tls_thread.ensure_registered();
    g_tls_thread.attached = true;
    return &g_tls_thread;
}

RADICAL_DN2CPP_EXPORT void il2cpp_thread_detach(Il2CppThread* thread) {
    if (!thread || thread == &g_tls_thread) {
        g_tls_thread.detach();
    }
}

RADICAL_DN2CPP_EXPORT bool il2cpp_gc_is_incremental() {
#ifdef DN2CPP_USE_BOEHM_GC
    return GC_is_incremental_mode() != 0;
#else
    return false;
#endif
}

RADICAL_DN2CPP_EXPORT int32_t il2cpp_gc_collect_a_little() {
#ifdef DN2CPP_USE_BOEHM_GC
    // One call marks a little, or runs a whole stop of the world (a collection's start or end): it can take longer
    // than the frame slice that called it. A call that finished a collection hands its finalizable objects on now.
    const int in_progress = GC_collect_a_little();
    if (!in_progress) dn2cpp_gc_publish_pending_finalizers();
    return in_progress;
#else
    return 0;
#endif
}

RADICAL_DN2CPP_EXPORT int64_t il2cpp_gc_get_max_time_slice_ns() { return g_max_time_slice_ns; }

RADICAL_DN2CPP_EXPORT bool il2cpp_gc_is_disabled() {
#ifdef DN2CPP_USE_BOEHM_GC
    return GC_is_disabled() != 0;
#else
    return false;
#endif
}

RADICAL_DN2CPP_EXPORT void il2cpp_gc_disable() {
#ifdef DN2CPP_USE_BOEHM_GC
    GC_disable();
#endif
}

RADICAL_DN2CPP_EXPORT void il2cpp_gc_enable() {
#ifdef DN2CPP_USE_BOEHM_GC
    GC_enable();
#endif
}

RADICAL_DN2CPP_EXPORT int32_t radical_gc_set_rate(int32_t rate) {
#ifdef DN2CPP_USE_BOEHM_GC
    const int prev = GC_get_rate();
    if (rate > 0) GC_set_rate(rate);
    return prev;
#else
    (void)rate;
    return 0;
#endif
}

RADICAL_DN2CPP_EXPORT void radical_dn2cpp_bridge_memory_stats(RadicalDn2CppBridgeMemoryStats* out) {
    if (!out) return;
    std::memset(out, 0, sizeof(*out));

    BridgeHeap h_static_classes;
    BridgeHeap h_static_tables;
    BridgeHeap h_lazy_members;
    BridgeHeap h_dynamic;
    BridgeHeap h_icalls;

    {
        std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
        if (g_static_classes && g_static_class_count > 0) {
            h_static_classes.add(g_static_class_count * sizeof(Il2CppClass));
        }
        out->static_class_count = static_cast<uint32_t>(g_static_class_count);

        h_static_tables.add_vector(g_static_ti_to_class);
        h_static_tables.add_vector(g_static_name_to_class);
        h_static_tables.add_vector(g_static_td_to_type);
        h_static_tables.add_vector(g_images);
        h_static_tables.add_vector(g_assemblies);
        h_static_tables.add_repeated(g_images.size(), sizeof(Il2CppImage));
        h_static_tables.add_repeated(g_assemblies.size(), sizeof(Il2CppAssembly));
        for (const Il2CppImage* img : g_images) {
            if (!img) continue;
            h_static_tables.add_vector(img->classes);
            if (img->class_index_ready.load(std::memory_order_acquire)) {
                h_static_tables.add_vector(img->class_index);
            }
        }

        h_lazy_members.cost = g_loaded_field_bytes + g_loaded_method_bytes;
        h_lazy_members.blocks = static_cast<uint64_t>(g_loaded_field_classes) + g_loaded_method_classes;
        out->loaded_field_classes = g_loaded_field_classes;
        out->loaded_method_classes = g_loaded_method_classes;

        // std::deque allocates fixed chunks (~512 B or 1 element if larger) plus a small map array.
        auto add_deque = [&](size_t count, size_t elem_size) {
            if (!count) return;
            const size_t per_chunk = elem_size < 512 ? (512 / elem_size) : 1;
            const size_t chunks = (count + per_chunk - 1) / per_chunk;
            h_dynamic.add_repeated(chunks, per_chunk * elem_size);
        };
        add_deque(g_dyn_classes.size(), sizeof(Il2CppClass));
        add_deque(g_dyn_class_data.size(), sizeof(DynamicClassData));
        add_deque(g_dyn_types.size(), sizeof(Il2CppType));
        for (const DynamicClassData& d : g_dyn_class_data) {
            h_dynamic.add_string(d.ns);
            h_dynamic.add_string(d.name);
            h_dynamic.add_string(d.full_name);
        }
        h_dynamic.add_unordered(g_dyn_ti_to_class);
        h_dynamic.add_unordered(g_dyn_name_to_class);
        h_dynamic.add_unordered(g_dyn_td_to_type);
        h_dynamic.add_unordered(g_array_classes);
        out->dynamic_class_count = static_cast<uint32_t>(g_dyn_classes.size());
    }

    {
        std::lock_guard<radical::platform::Mutex> lk(g_icall_mu);
        h_icalls.add_unordered(g_icalls);
        for (const auto& kv : g_icalls) h_icalls.add_string(kv.first);
    }

    out->static_classes_bytes = h_static_classes.cost;
    out->static_tables_bytes = h_static_tables.cost;
    out->lazy_members_bytes = h_lazy_members.cost;
    out->dynamic_meta_bytes = h_dynamic.cost;
    out->icalls_bytes = h_icalls.cost;
    out->total_bytes = h_static_classes.cost + h_static_tables.cost + h_lazy_members.cost + h_dynamic.cost + h_icalls.cost;
    out->total_blocks =
        h_static_classes.blocks + h_static_tables.blocks + h_lazy_members.blocks + h_dynamic.blocks + h_icalls.blocks;
}

// The attributes `klass` itself declares (not inherited) that are `attr_class` or derive from it, over dn2cpp's
// reflection rows (Dn2CppTypeReflection::customAttrs). dn2cpp checks and constructs only the matching rows, so an
// unrelated attribute neither runs its constructor nor, when its constructor was stripped, fails the lookup. Null
// when the lookup throws; an empty array when nothing matches.
RADICAL_DN2CPP_EXPORT Il2CppArray* radical_custom_attrs_of_type(Il2CppClass* klass, Il2CppClass* attr_class) {
    if (!klass || !klass->ti || !attr_class || !attr_class->ti) return nullptr;
    ensure_current_thread_registered();
    try {
        auto* type = reinterpret_cast<Dn2CppObject*>(dn2cpp_get_type_from_handle(klass->ti));
        return reinterpret_cast<Il2CppArray*>(
            dn2cpp_get_custom_attributes(type, dn2cpp_get_type_from_handle(attr_class->ti), 0));
    } catch (Dn2CppException&) {
        return nullptr;
    }
}

RADICAL_DN2CPP_EXPORT bool il2cpp_field_has_attribute(FieldInfo* field, Il2CppClass* attr_class) {
    if (!field || !field->desc || !attr_class || !attr_class->ti) return false;
    for (uint32_t i = 0; i < field->desc->custom_attr_count; ++i) {
        if (field->desc->custom_attrs[i] == attr_class->ti) return true;
    }
    return false;
}

RADICAL_DN2CPP_EXPORT int il2cpp_class_array_element_size(const Il2CppClass* klass) {
    if (!klass) return 0;
    if (klass->dyn && klass->dyn->array_elem_size > 0) return klass->dyn->array_elem_size;
    if (il2cpp_class_is_valuetype(klass)) {
        int32_t vs = il2cpp_class_value_size(const_cast<Il2CppClass*>(klass), nullptr);
        return vs > 0 ? vs : 1;
    }
    return static_cast<int>(sizeof(void*));
}

RADICAL_DN2CPP_EXPORT const Il2CppType* il2cpp_class_enum_basetype(const Il2CppClass* klass) {
    return klass ? klass->enum_basetype : nullptr;
}

RADICAL_DN2CPP_EXPORT bool il2cpp_class_is_abstract(const Il2CppClass* klass) {
    if (!klass) return false;
    if (klass->desc) return klass->desc->is_abstract;
    return klass->ti && ((klass->ti->flags & DN2CPP_TF_ABSTRACT) != 0);
}

RADICAL_DN2CPP_EXPORT Il2CppClass* il2cpp_array_class_get(Il2CppClass* element_class, uint32_t rank) {
    if (rank == 0) rank = 1;
    std::lock_guard<radical::platform::RecursiveMutex> lk(g_meta_mu);
    ArrayKey key{element_class, rank};
    auto it = g_array_classes.find(key);
    if (it != g_array_classes.end()) return it->second;

    Il2CppClass* k = alloc_dyn_class();
    DynamicClassData* d = k->dyn;
    k->element_class = element_class;
    d->rank = static_cast<uint8_t>(rank);
    d->array_elem_size = element_class ? il2cpp_class_array_element_size(element_class) : static_cast<int>(sizeof(void*));
    std::string suffix = "[";
    for (uint32_t i = 1; i < rank; ++i) suffix.push_back(',');
    suffix.push_back(']');
    d->name = (element_class ? std::string(il2cpp_class_get_name(element_class)) : std::string("Object")) + suffix;
    if (element_class && element_class->desc && element_class->desc->full_name) {
        d->full_name = std::string(element_class->desc->full_name) + suffix;
    } else if (element_class && element_class->dyn && !element_class->dyn->full_name.empty()) {
        d->full_name = element_class->dyn->full_name + suffix;
    } else {
        d->full_name = d->name;
    }
    d->type_desc.ti = nullptr;
    d->type_desc.type_enum = (rank == 1) ? 0x1d : 0x14;
    d->type_desc.byref = false;
    d->type_desc.full_name = d->full_name.c_str();
    k->byval_storage = Il2CppType{&d->type_desc, k};
    k->byval_arg = &k->byval_storage;
    g_array_classes.emplace(key, k);
    return k;
}

}  // extern "C"

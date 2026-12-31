#include "scripting/managed.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "core/env_switch.h"
#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "scripting/icalls.h"
#include "scripting/worker_log_queue.h"
#include "core/mutex.h"

namespace radical::managed {

Classes classes;

namespace detail {
std::atomic<uint32_t> g_wrapper_rebind_gen{0};
size_t g_cached_ptr_offset = 0;
}  // namespace detail

namespace {

FieldInfo* g_cached_ptr_field = nullptr;
std::atomic<FieldInfo*> g_inner_exception_field{nullptr};
ExceptionTable g_exceptions;
// Any thread may record an exception (a managed callback on a worker, a finalizer): the table is changed under this
// lock, on the slow path only. Exactly one caller sees a record as new, so each distinct exception is logged once.
platform::Mutex g_exceptions_mutex;

bool increment_existing_exception(const void* method, const char* what, const char* text, const std::string& trace) {
    std::lock_guard<platform::Mutex> lock(g_exceptions_mutex);
    return g_exceptions.increment_if_present(method, what, text, trace);
}

// Adds the exception under the lock; true for the caller that made the record, with its first phase.
bool add_exception(const void* method, const std::string& method_name, const std::string& text, const std::string& trace,
                   const char* what, std::string* first_phase) {
    std::lock_guard<platform::Mutex> lock(g_exceptions_mutex);
    bool is_new = false;
    ExceptionRecord& rec = g_exceptions.add(method, method_name, text, trace, what ? what : "", icalls::current_phase(),
                                            &is_new);
    if (is_new) *first_phase = rec.first_phase;
    return is_new;
}

struct Image {
    const Il2CppImage* image;
    std::string name;
};
std::vector<Image> g_images;

void collect_images() {
    if (!g_images.empty()) return;
    // No managed runtime (the Vita's engine-only probes): no classes to find.
    if (!il2cpp::il2cpp_domain_get || !il2cpp::il2cpp_domain_get_assemblies) return;
    size_t count = 0;
    const Il2CppAssembly** assemblies = il2cpp::il2cpp_domain_get_assemblies(il2cpp::il2cpp_domain_get(), &count);
    for (size_t i = 0; i < count; i++) {
        const Il2CppImage* image = il2cpp::il2cpp_assembly_get_image(assemblies[i]);
        g_images.push_back({image, il2cpp::il2cpp_image_get_name(image)});
    }
}

const Il2CppImage* find_corelib_image() {
    // dn2cpp (.NET CoreLib) defines BCL types in System.Private.CoreLib.dll even when a mscorlib.dll
    // facade assembly is also loaded; Unity IL2CPP uses mscorlib.dll.
    if (const Il2CppImage* img = find_image("System.Private.CoreLib.dll")) return img;
    return find_image("mscorlib.dll");
}

FieldInfo* inner_exception_field(Il2CppException* exc) {
    if (FieldInfo* cached = g_inner_exception_field.load(std::memory_order_acquire)) return cached;
    if (!il2cpp::il2cpp_class_get_field_from_name) return nullptr;
    FieldInfo* found = nullptr;
    auto try_class = [&](Il2CppClass* ek) {
        if (!found && ek) found = il2cpp::il2cpp_class_get_field_from_name(ek, "_innerException");
    };
    // Unity IL2CPP keeps System.Exception in mscorlib.dll; dn2cpp (.NET CoreLib) keeps it in
    // System.Private.CoreLib.dll (even when a mscorlib.dll facade assembly is also loaded).
    try_class(find_class("mscorlib.dll", "System", "Exception"));
    try_class(find_class("System.Private.CoreLib.dll", "System", "Exception"));
    try_class(find_class("System", "Exception"));
    if (!found && exc && il2cpp::il2cpp_object_get_class) {
        // Fallback when no assembly table exposes System.Exception by name: walk exc's parent chain
        // to the base-most class exposing _innerException (System.Exception).
        Il2CppClass* cur = il2cpp::il2cpp_object_get_class(reinterpret_cast<Il2CppObject*>(exc));
        for (int depth = 0; cur && depth < 128; ++depth) {
            if (FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(cur, "_innerException")) found = f;
            cur = il2cpp::il2cpp_class_get_parent ? il2cpp::il2cpp_class_get_parent(cur) : nullptr;
        }
    }
    if (found) g_inner_exception_field.store(found, std::memory_order_release);
    return found;
}

}  // namespace

Il2CppClass* find_class(const char* ns, const char* name) {
    collect_images();
    for (const Image& img : g_images)
        if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(img.image, ns, name)) return k;
    return nullptr;
}

void raise(const char* ns, const char* name, const std::string& message) {
    Il2CppClass* k = find_class(ns, name);
    const Il2CppImage* image = k ? il2cpp::il2cpp_class_get_image(k) : nullptr;
    if (!image) image = find_corelib_image();
    il2cpp::il2cpp_raise_exception(il2cpp::il2cpp_exception_from_name_msg(image, ns, name, message.c_str()));
    std::abort();  // il2cpp_raise_exception unwinds into managed code and never returns
}

Il2CppClass* find_class(const char* image, const char* ns, const char* name) {
    collect_images();
    for (const Image& img : g_images)
        if (img.name == image) return il2cpp::il2cpp_class_from_name(img.image, ns, name);
    return nullptr;
}

const Il2CppImage* find_image(const char* name) {
    collect_images();
    for (const Image& img : g_images)
        if (img.name == name) return img.image;
    return nullptr;
}

bool is_subclass(Il2CppClass* klass, Il2CppClass* base) {
    if (!klass || !base) return false;
    if (klass == base) return true;
    if (il2cpp::il2cpp_class_is_subclass_of)
        return il2cpp::il2cpp_class_is_subclass_of(klass, base, true);
    if (il2cpp::il2cpp_class_get_parent) {
        for (int depth = 0; klass && depth < 128; ++depth) {
            klass = il2cpp::il2cpp_class_get_parent(klass);
            if (klass == base) return true;
        }
    }
    return false;
}

AttrLookup for_each_class_attribute(Il2CppClass* klass, Il2CppClass* attr_class,
                                    const std::function<void(Il2CppObject*)>& visit) {
    if (!il2cpp::radical_custom_attrs_of_type) return AttrLookup::unsupported;
    if (!klass || !attr_class) return AttrLookup::failed;
    Il2CppArray* attrs = il2cpp::radical_custom_attrs_of_type(klass, attr_class);
    if (!attrs) return AttrLookup::failed;
    auto** items = static_cast<Il2CppObject**>(array_data(attrs));
    for (uint32_t i = 0, n = il2cpp::il2cpp_array_length(attrs); i < n; ++i)
        if (items[i] && is_subclass(il2cpp::il2cpp_object_get_class(items[i]), attr_class)) visit(items[i]);
    // `attrs` is the instances' only root: keep it on the stack until every visit has returned.
    Il2CppArray* volatile keep = attrs;
    (void)keep;
    return AttrLookup::ok;
}

namespace {

// AttributeHelperEngine.GetDefaultExecutionOrderFor(Type), Unity's own reader: the libil2cpp path, which has no filtered
// attribute lookup (for_each_class_attribute returns `unsupported` there).
AttrLookup engine_default_execution_order(Il2CppClass* klass, int32_t& order) {
    static const MethodInfo* get_order = [] {
        Il2CppClass* helper = find_class("UnityEngine", "AttributeHelperEngine");
        return helper ? il2cpp::il2cpp_class_get_method_from_name(helper, "GetDefaultExecutionOrderFor", 1) : nullptr;
    }();
    if (!get_order) return AttrLookup::unsupported;
    Il2CppObject* type = il2cpp::il2cpp_type_get_object(il2cpp::il2cpp_class_get_type(klass));
    void* args[1] = {type};
    Il2CppObject* result = nullptr;
    if (!type || !invoke(get_order, nullptr, args, "AttributeHelperEngine.GetDefaultExecutionOrderFor", &result) ||
        !result)
        return AttrLookup::failed;
    order = *static_cast<int32_t*>(il2cpp::il2cpp_object_unbox(result));
    return AttrLookup::ok;
}

}  // namespace

int32_t default_execution_order(Il2CppClass* klass) {
    if (!klass) return 0;
    static platform::Mutex mu;
    static std::unordered_map<Il2CppClass*, int32_t> cache;
    {
        std::lock_guard<platform::Mutex> lock(mu);
        auto it = cache.find(klass);
        if (it != cache.end()) return it->second;
    }
    static Il2CppClass* attr = find_class("UnityEngine", "DefaultExecutionOrder");
    static FieldInfo* order_field = attr ? il2cpp::il2cpp_class_get_field_from_name(attr, "m_Order") : nullptr;
    int32_t order = 0;
    AttrLookup result = AttrLookup::ok;
    if (attr && order_field) {
        // The class's own attribute, else the nearest base's: the first class up the chain that has one decides
        // (the attribute is Inherited and not AllowMultiple).
        bool found = false;
        for (Il2CppClass* k = klass; k && !found && k != classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
            result = for_each_class_attribute(k, attr, [&](Il2CppObject* a) {
                if (found) return;
                il2cpp::il2cpp_field_get_value(a, order_field, &order);
                found = true;
            });
            if (result != AttrLookup::ok) break;
        }
        if (result == AttrLookup::unsupported) result = engine_default_execution_order(klass, order);
        if (result == AttrLookup::failed) {
            order = 0;
            RWARN("managed", "can't read the [DefaultExecutionOrder] of %s; it runs at order 0",
                  class_full_name(klass).c_str());
        }
    }
    std::lock_guard<platform::Mutex> lock(mu);
    cache.emplace(klass, order);
    if (order != 0) RLOG("managed", "%s has [DefaultExecutionOrder(%d)]", class_full_name(klass).c_str(), order);
    return order;
}

bool init() {
    g_images.clear();
    g_inner_exception_field.store(nullptr, std::memory_order_release);
    classes.object = find_class("UnityEngine", "Object");
    classes.game_object = find_class("UnityEngine", "GameObject");
    classes.component = find_class("UnityEngine", "Component");
    classes.transform = find_class("UnityEngine", "Transform");
    classes.rect_transform = find_class("UnityEngine", "RectTransform");
    classes.behaviour = find_class("UnityEngine", "Behaviour");
    classes.mono_behaviour = find_class("UnityEngine", "MonoBehaviour");
    classes.scriptable_object = find_class("UnityEngine", "ScriptableObject");
    classes.camera = find_class("UnityEngine", "Camera");
    classes.audio_listener = find_class("UnityEngine", "AudioListener");
    if (!classes.object || !classes.game_object || !classes.component || !classes.transform ||
        !classes.behaviour || !classes.mono_behaviour || !classes.camera) {
        RERROR("managed", "engine classes missing (Object=%p GameObject=%p MonoBehaviour=%p Camera=%p)",
               (void*)classes.object, (void*)classes.game_object, (void*)classes.mono_behaviour,
               (void*)classes.camera);
        return false;
    }
    RLOG("managed", "fields of UnityEngine.Object:");
    log_fields(classes.object);
    g_cached_ptr_field = il2cpp::il2cpp_class_get_field_from_name(classes.object, "m_CachedPtr");
    if (!g_cached_ptr_field) {
        RERROR("managed", "UnityEngine.Object.m_CachedPtr not found");
        return false;
    }
    detail::g_cached_ptr_offset = il2cpp::il2cpp_field_get_offset(g_cached_ptr_field);
    set_object_destroy_hook(release_wrapper);
    RLOG("managed", "m_CachedPtr at offset %zu; native instance id at offset %d", detail::g_cached_ptr_offset,
         instance_id_offset());
    return true;
}

void log_fields(Il2CppClass* klass) {
    if (Il2CppClass* parent = il2cpp::il2cpp_class_get_parent(klass)) {
        if (std::strcmp(il2cpp::il2cpp_class_get_name(parent), "Object") != 0 ||
            std::strcmp(il2cpp::il2cpp_class_get_namespace(parent), "System") != 0)
            log_fields(parent);
    }
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(klass, &iter)) {
        bool is_static = il2cpp::il2cpp_field_get_flags(f) & kFieldStatic;
        RLOG("managed", "  %s.%s  %s%s  @%zu", il2cpp::il2cpp_class_get_name(klass), il2cpp::il2cpp_field_get_name(f),
             is_static ? "static " : "", type_full_name(il2cpp::il2cpp_field_get_type(f)).c_str(),
             is_static ? (size_t)0 : il2cpp::il2cpp_field_get_offset(f));
    }
}

bool takes_byref(const MethodInfo* method) {
    if (!method) return false;
    const uint32_t n = il2cpp::il2cpp_method_get_param_count(method);
    for (uint32_t i = 0; i < n; i++)
        if (il2cpp::il2cpp_type_is_byref(il2cpp::il2cpp_method_get_param(method, i))) return true;
    return false;
}

std::string class_full_name(Il2CppClass* klass) {
    std::string name = il2cpp::il2cpp_class_get_name(klass);
    Il2CppClass* outer = klass;
    while (Il2CppClass* decl = il2cpp::il2cpp_class_get_declaring_type(outer)) {
        name = std::string(il2cpp::il2cpp_class_get_name(decl)) + "/" + name;
        outer = decl;
    }
    const char* ns = il2cpp::il2cpp_class_get_namespace(outer);
    if (ns && *ns) name = std::string(ns) + "." + name;
    return name;
}

std::string type_full_name(const Il2CppType* type) {
    int t = il2cpp::il2cpp_type_get_type(type);
    std::string suffix = il2cpp::il2cpp_type_is_byref(type) ? "&" : "";
    switch (t) {
        case IL2CPP_TYPE_PTR:
        case IL2CPP_TYPE_SZARRAY:
        case IL2CPP_TYPE_ARRAY: {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
            Il2CppClass* elem = il2cpp::il2cpp_class_get_element_class(k);
            std::string inner = type_full_name(il2cpp::il2cpp_class_get_type(elem));
            if (t == IL2CPP_TYPE_PTR) return inner + "*" + suffix;
            if (t == IL2CPP_TYPE_SZARRAY) return inner + "[]" + suffix;
            int rank = il2cpp::il2cpp_class_get_rank(k);
            return inner + "[" + std::string(rank > 1 ? rank - 1 : 0, ',') + "]" + suffix;
        }
        case IL2CPP_TYPE_VAR:
        case IL2CPP_TYPE_MVAR:
        case IL2CPP_TYPE_GENERICINST: {
            // Not used by any engine icall in this build; IL2CPP's own spelling is close enough to
            // show up as a mismatch in the name check if one ever appears.
            char* n = il2cpp::il2cpp_type_get_name(type);
            std::string s = n ? n : "?";
            il2cpp::il2cpp_free(n);
            return s;
        }
        default: {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
            return (k ? class_full_name(k) : std::string("?")) + suffix;
        }
    }
}

std::string method_short_name(const MethodInfo* method) {
    return class_full_name(il2cpp::il2cpp_method_get_class(method)) + "::" + il2cpp::il2cpp_method_get_name(method);
}

std::string method_full_name(const MethodInfo* method) {
    std::string s = method_short_name(method) + "(";
    uint32_t n = il2cpp::il2cpp_method_get_param_count(method);
    for (uint32_t i = 0; i < n; i++) {
        if (i) s += ",";
        s += type_full_name(il2cpp::il2cpp_method_get_param(method, i));
    }
    return s + ")";
}

std::string utf16_to_utf8(const Il2CppChar* s, int32_t len) {
    std::string out;
    if (!s || len <= 0) return out;
    int32_t ascii = 0;
    while (ascii < len && s[ascii] < 0x80) ascii++;
    out.resize(size_t(ascii));
    char* dst = out.data();
    for (int32_t i = 0; i < ascii; i++) dst[i] = char(s[i]);
    if (ascii == len) return out;
    out.reserve(size_t(len) + size_t(len - ascii));
    for (int32_t i = ascii; i < len; i++) {
        uint32_t c = s[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < len && s[i + 1] >= 0xdc00 && s[i + 1] < 0xe000) {
            c = 0x10000 + ((c - 0xd800) << 10) + (s[i + 1] - 0xdc00);
            i++;
        }
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xc0 | (c >> 6));
            out += char(0x80 | (c & 0x3f));
        } else if (c < 0x10000) {
            out += char(0xe0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3f));
            out += char(0x80 | (c & 0x3f));
        } else {
            out += char(0xf0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3f));
            out += char(0x80 | ((c >> 6) & 0x3f));
            out += char(0x80 | (c & 0x3f));
        }
    }
    return out;
}

std::u16string utf8_to_utf16(std::string_view s) {
    std::u16string out;
    if (s.empty()) return out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        uint32_t c = (unsigned char)s[i];
        int extra = c < 0x80 ? 0 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (extra) c &= (0x3f >> extra);
        i++;
        for (int k = 0; k < extra && i < s.size(); k++, i++) c = (c << 6) | ((unsigned char)s[i] & 0x3f);
        if (c >= 0x10000) {
            c -= 0x10000;
            out += char16_t(0xd800 + (c >> 10));
            out += char16_t(0xdc00 + (c & 0x3ff));
        } else {
            out += char16_t(c);
        }
    }
    return out;
}

std::string to_utf8(const ManagedSpanWrapper* span) {
    if (!span || !span->begin || span->length <= 0) return std::string();
    return utf16_to_utf8(static_cast<const Il2CppChar*>(span->begin), span->length);
}

std::string to_utf8(Il2CppString* s) {
    if (!s) return std::string();
    return utf16_to_utf8(il2cpp::il2cpp_string_chars(s), il2cpp::il2cpp_string_length(s));
}

void* bindings_malloc(size_t size) { return std::malloc(size ? size : 1); }
void bindings_free(void* p) { std::free(p); }

void set_out_string(ManagedSpanWrapper* out, std::string_view utf8) {
    if (utf8.empty()) {
        // OutStringMarshaller: length 0 with a non-null begin means "", and is not freed.
        out->begin = reinterpret_cast<void*>(uintptr_t(1));
        out->length = 0;
        return;
    }
    // Every UTF-8 byte decodes to at most one UTF-16 code unit (1->1 ASCII, 2->1, 3->1, 4->2),
    // so writing directly into a single bindings_malloc buffer skips the temporary std::u16string.
    const size_t len = utf8.size();
    const auto* src = reinterpret_cast<const unsigned char*>(utf8.data());
    auto* dst = static_cast<char16_t*>(bindings_malloc(len * sizeof(char16_t)));
    size_t n = 0;
    size_t i = 0;
    while (i < len && src[i] < 0x80) dst[n++] = char16_t(src[i++]);
    while (i < len) {
        uint32_t c = src[i];
        int extra = c < 0x80 ? 0 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (extra) c &= (0x3f >> extra);
        i++;
        for (int k = 0; k < extra && i < len; k++, i++) c = (c << 6) | (src[i] & 0x3f);
        if (c >= 0x10000) {
            c -= 0x10000;
            dst[n++] = char16_t(0xd800 + (c >> 10));
            dst[n++] = char16_t(0xdc00 + (c & 0x3ff));
        } else {
            dst[n++] = char16_t(c);
        }
    }
    out->begin = dst;
    out->length = static_cast<int32_t>(n);
}

// Wrappers. A native object keeps its managed wrapper alive for as long as it lives, as a strong GC handle would. It
// used to be one: a strong handle per wrapper. libil2cpp registers every block of strong handles as a root
// (GCHandle.cpp), and Boehm pushes every root again in each stop of the world, the stop that ends an incremental
// collection included. With T2D's 155,000 Meshes that was 16.7 ms of a 19.3 ms finishing stop on a console
// (docs/vita-game.md, "The GC"). The references are now kept in a table in libil2cpp's uncollectable memory
// (il2cpp_gc_alloc_fixed, where it keeps classes' static fields) and stored through the write barrier. Boehm marks
// such memory like any heap object: an incremental collection rescans only the pages written since it last looked,
// and a full one all of it. A wrapper is held from bind_wrapper until the native object is destroyed
// (release_wrapper), or until a new bind of the same native object replaces it.
// The GC handle an icall returns an object as (Unmarshal.UnmarshalUnityObject reads its target) is made when one is
// first asked for, strong as before, and kept with the native object; so only objects that icalls return are roots.
//
// Every change to a native object's wrapper, slot or handle is made under g_bind_mutex, and checked again there, so
// threads binding or returning the same object at once make one wrapper, one slot and at most one handle. Reads are
// lock-free in the common cases: an object's slot, handle and managed_class are atomics, published after what they
// point to, and the table's chunks never move. Neither GC allocations nor il2cpp_gchandle_* calls run while
// g_bind_mutex is held: chunks and handles are allocated outside the lock and committed with a double-check inside it,
// and handles are freed only outside the lock.
//
// GC handle lifetime guarantee:
// - In Unity 6's libil2cpp (gc/GCHandle.cpp), a strong Il2CppGCHandle is a raw pointer into HandleData::entries[] with
//   no generation counter, and managed UnmarshalUnityObject dereferences strong handles directly via GCHandle.GetRef.
//   Calling il2cpp_gchandle_free() immediately vacates the slot for reuse by the next il2cpp_gchandle_new().
// - Therefore, a handle value ever returned by return_object() is NEVER freed while its native object is alive. If a
//   live object is rebound to a different wrapper, its previous handle is detached into g_retained_handles[native] and
//   kept alive until native is destroyed; a paused reader holding the old handle still resolves to the original
//   wrapper, never null or a different object.
// - bound_wrapper() never calls il2cpp_gchandle_get_target() lock-free: slot-held objects read the keep-alive table
//   lock-free, unbound objects see slot == 0 && handle == nullptr lock-free, and table-full fallback objects read
//   g_full_wrappers under g_bind_mutex.
// - Handles (current + any retained from rebinds) are freed only in release_wrapper() when the native object is
//   destroyed (after Object::begin_destroy() removes the object from the registry and waits for active snapshots).
//   As in Unity itself, managed icalls returning handles and native object destruction run on the main thread, so
//   managed UnmarshalUnityObject finishes reading a returned handle on that thread before the object can be destroyed
//   (C++ multi-threaded callers must likewise ensure no concurrent return_object() reader outlives delete).
// - Growth bound: Unity and Radical bind each native object to a wrapper once at creation (0 rebinds in T2D), and any
//   retained handles from rare rebinds are freed when their native object is destroyed. A destroyed object's slot goes
//   on a free list for the next bind.
namespace {

// 256 usable slots plus 1 dedicated write-barrier scratch word = 257 words per chunk: 1028 bytes on 32-bit ARM
// (3 chunks per 4 KiB heap block) and 2056 bytes on 64-bit PC (1 chunk per 4 KiB heap block). Power-of-2 kKeepChunk
// compiles slot lookup to shift/mask (no __aeabi_uidivmod on Cortex-A9), while keeping every slot and the chunk's
// barrier scratch word in the exact same 4 KiB HBLK on both 32-bit and 64-bit so write_slot stores to the slot
// atomically and notifies Boehm's page write barrier via the scratch word without a non-atomic store to the slot.
constexpr uint32_t kKeepChunkShift = 8;
constexpr uint32_t kKeepChunk = uint32_t(1) << kKeepChunkShift;  // 256
constexpr uint32_t kKeepChunkMask = kKeepChunk - 1;
constexpr uint32_t kKeepChunkWords = kKeepChunk + 1;
constexpr uint32_t kKeepChunks = 32768;  // ~8.39 million wrappers; past that, a native object holds a strong handle
static_assert((kKeepChunk & (kKeepChunk - 1)) == 0, "kKeepChunk must be a power of two");
static_assert(kKeepChunkWords * sizeof(Il2CppObject*) <= 4096 - 16,
              "keep chunk + write-barrier scratch word must fit in one 4 KiB Boehm HBLK");
std::atomic<Il2CppObject**> g_keep[kKeepChunks];
platform::Mutex g_bind_mutex;
// Under g_bind_mutex:
uint32_t g_keep_made = 0;                          // slots handed out at least once (the table's high-water mark)
uint32_t g_keep_limit = kKeepChunk * kKeepChunks;  // slots in use at most (set_wrapper_table_limit, for tests)
std::vector<uint32_t> g_keep_free;                 // released slots, for the next bind
std::vector<Il2CppObject**> g_spare_chunks;        // chunks allocated outside g_bind_mutex waiting to be installed
std::unordered_map<const Object*, Il2CppObject*> g_full_wrappers;    // bound wrappers for table-full objects
std::unordered_map<const Object*, std::vector<void*>> g_retained_handles;  // rebind handles kept until ~Object
std::atomic<uint32_t> g_retained_handle_count{0};  // total entries across g_retained_handles (updated under lock)
uint32_t g_wrapper_handles = 0;                    // active current wrapper handles on live objects
uint32_t g_keep_full = 0;                          // native objects whose wrapper a handle holds: no slot could be had
uint64_t g_handles_made = 0;                       // wrapper handles committed, all time
uint64_t g_wrappers_made = 0;                      // wrappers wrapper_of made and bound, all time

// Callers either hold g_bind_mutex or already synchronized-with wrapper_slot.store(slot, release) (which happens-after
// the write-once g_keep[chunk] publication), so g_keep[] can be loaded relaxed without a redundant dmb ish.
Il2CppObject** keep_slot(uint32_t slot) {
    const uint32_t i = slot - 1;
    return g_keep[i >> kKeepChunkShift].load(std::memory_order_relaxed) + (i & kKeepChunkMask);
}

Il2CppObject* read_slot(uint32_t slot) { return __atomic_load_n(keep_slot(slot), __ATOMIC_ACQUIRE); }

// Under g_bind_mutex: publishes a slot's new value atomically (after m_CachedPtr) and notifies the GC write barrier.
void write_slot(uint32_t slot, Il2CppObject* wrapper) {
    const uint32_t i = slot - 1;
    Il2CppObject** chunk = g_keep[i >> kKeepChunkShift].load(std::memory_order_relaxed);
    Il2CppObject** cell = chunk + (i & kKeepChunkMask);
    __atomic_store_n(cell, wrapper, __ATOMIC_RELEASE);
    if (wrapper) {
        // il2cpp_gc_wbarrier_set_field writes non-atomically to its target and marks that HBLK dirty via GC_dirty.
        // Using the chunk's dedicated scratch word (same 4 KiB HBLK, never read lock-free) avoids racing with
        // read_slot's atomic loads while still dirtying the exact same heap block; clearing it avoids retaining a
        // dead wrapper.
        void** barrier = reinterpret_cast<void**>(chunk + kKeepChunk);
        il2cpp::il2cpp_gc_wbarrier_set_field(nullptr, barrier, wrapper);
        *barrier = nullptr;
    }
}

uint32_t slots_in_use() { return g_keep_made - uint32_t(g_keep_free.size()); }

// Under g_bind_mutex: whether keep_add_locked needs a new uncollectable chunk to be allocated outside the lock.
bool need_new_chunk_locked() {
    if (slots_in_use() >= g_keep_limit || !g_keep_free.empty()) return false;
    if (g_keep_made >= kKeepChunk * kKeepChunks) return false;
    return !g_keep[g_keep_made / kKeepChunk].load(std::memory_order_relaxed) && g_spare_chunks.empty();
}

// Under g_bind_mutex: assigns a slot holding wrapper using only already-allocated memory, or returns 0.
uint32_t keep_add_locked(Il2CppObject* wrapper) {
    if (slots_in_use() >= g_keep_limit) return 0;
    uint32_t slot;
    if (!g_keep_free.empty()) {
        slot = g_keep_free.back();
        g_keep_free.pop_back();
    } else {
        const uint32_t i = g_keep_made;
        if (i >= kKeepChunk * kKeepChunks) return 0;
        if (!g_keep[i / kKeepChunk].load(std::memory_order_relaxed)) {
            if (g_spare_chunks.empty()) return 0;
            Il2CppObject** chunk = g_spare_chunks.back();
            g_spare_chunks.pop_back();
            g_keep[i / kKeepChunk].store(chunk, std::memory_order_release);
        }
        g_keep_made = i + 1;
        slot = i + 1;
    }
    write_slot(slot, wrapper);
    return slot;
}

// Under g_bind_mutex: never calls il2cpp_gchandle_get_target().
Il2CppObject* bound_locked(const Object* native) {
    if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_relaxed)) return read_slot(slot);
    auto it = g_full_wrappers.find(native);
    return it != g_full_wrappers.end() ? it->second : nullptr;
}

// Under g_bind_mutex: whether a handle holds the object's wrapper because it has no slot.
bool held_by_handle(const Object* native) {
    return !native->wrapper_slot.load(std::memory_order_relaxed) &&
           native->wrapper_handle.load(std::memory_order_relaxed);
}

// Under g_bind_mutex: detaches native's current handle on rebind and retains it until ~Object so any
// paused reader still resolves it to the original wrapper, never null or an unrelated object.
void retain_handle_locked(Object* native) {
    void* h = native->wrapper_handle.exchange(nullptr, std::memory_order_acq_rel);
    if (!h) return;
    g_wrapper_handles--;
    g_retained_handles[native].push_back(h);
    g_retained_handle_count.fetch_add(1, std::memory_order_release);
}

// Allocates any needed chunk or fallback handle outside g_bind_mutex, then commits under the lock.
// If only_if_unbound is true and native already has a wrapper when committed, returns the existing wrapper
// without modifying it (and increments g_wrappers_made only when wrapper is newly committed).
Il2CppObject* bind_impl(Object* native, Il2CppObject* wrapper, Il2CppClass* klass, bool only_if_unbound) {
    void* spare_handle = nullptr;
    bool chunk_alloc_failed = false;
    bool reclassified = false;
    Il2CppObject* result = nullptr;
    for (;;) {
        bool need_chunk = false;
        bool need_handle = false;
        {
            std::lock_guard<platform::Mutex> lock(g_bind_mutex);
            Il2CppObject* old_wrapper = bound_locked(native);
            if (only_if_unbound && old_wrapper) {
                result = old_wrapper;
                break;
            }
            const uint32_t existing_slot = native->wrapper_slot.load(std::memory_order_relaxed);
            if (!existing_slot) {
                if (!chunk_alloc_failed && need_new_chunk_locked()) {
                    need_chunk = true;
                } else {
                    const bool can_take_slot =
                        slots_in_use() < g_keep_limit &&
                        (!g_keep_free.empty() ||
                         (g_keep_made < kKeepChunk * kKeepChunks &&
                          (g_keep[g_keep_made / kKeepChunk].load(std::memory_order_relaxed) || !g_spare_chunks.empty())));
                    const bool keeping_same_handle =
                        old_wrapper == wrapper && native->wrapper_handle.load(std::memory_order_relaxed) != nullptr;
                    if (!can_take_slot && !keeping_same_handle && !spare_handle) need_handle = true;
                }
            }
            if (!need_chunk && !need_handle) {
                const bool was_full = held_by_handle(native);
                if (old_wrapper && old_wrapper != wrapper &&
                    cached_ptr(old_wrapper) == reinterpret_cast<intptr_t>(native))
                    set_cached_ptr(old_wrapper, nullptr);
                set_cached_ptr(wrapper, native);
                // Publish the new slot or handle BEFORE retiring any previous handle so a lock-free
                // bound_wrapper() reader never observes wrapper_slot == 0 && wrapper_handle == nullptr.
                // A handle already returned for the replaced wrapper stays alive until native is destroyed so a paused
                // reader can never resolve it to null or a reused target; a handle for this same wrapper stays active.
                if (existing_slot) {
                    write_slot(existing_slot, wrapper);
                    if (old_wrapper != wrapper) retain_handle_locked(native);
                } else if (const uint32_t slot = keep_add_locked(wrapper)) {
                    native->wrapper_slot.store(slot, std::memory_order_release);
                    if (old_wrapper != wrapper) retain_handle_locked(native);
                    if (was_full) g_full_wrappers.erase(native);
                } else {
                    g_full_wrappers[native] = wrapper;
                    if (old_wrapper != wrapper) {
                        void* old_h = native->wrapper_handle.exchange(spare_handle, std::memory_order_acq_rel);
                        spare_handle = nullptr;
                        if (old_h) {
                            g_retained_handles[native].push_back(old_h);
                            g_retained_handle_count.fetch_add(1, std::memory_order_release);
                        } else {
                            g_wrapper_handles++;
                        }
                        g_handles_made++;
                    } else if (!native->wrapper_handle.load(std::memory_order_relaxed)) {
                        native->wrapper_handle.store(spare_handle, std::memory_order_release);
                        spare_handle = nullptr;
                        g_wrapper_handles++;
                        g_handles_made++;
                    }
                }
                if (old_wrapper && old_wrapper != wrapper) {
                    detail::g_wrapper_rebind_gen.fetch_add(1, std::memory_order_release);
                }
                Il2CppClass* prev_class = native->managed_class.exchange(klass, std::memory_order_acq_rel);
                if (prev_class && prev_class != klass) reclassified = true;
#ifdef RADICAL_PHYSICS3D
                // Physics can already have seen this component while untyped.
                if (!prev_class && klass && native->class_id == ClassID::MonoBehaviour) reclassified = true;
#endif
                const bool full = held_by_handle(native);
                if (full != was_full) full ? g_keep_full++ : g_keep_full--;
                if (only_if_unbound) g_wrappers_made++;
                result = wrapper;
                break;
            }
        }
        if (need_chunk) {
            void* mem = il2cpp::il2cpp_gc_alloc_fixed(kKeepChunkWords * sizeof(Il2CppObject*));
            if (mem) {
                auto** slots = static_cast<Il2CppObject**>(mem);
                for (size_t j = 0; j < kKeepChunkWords; ++j)
                    __atomic_store_n(&slots[j], static_cast<Il2CppObject*>(nullptr), __ATOMIC_RELAXED);
                std::lock_guard<platform::Mutex> lock(g_bind_mutex);
                g_spare_chunks.push_back(slots);
            } else {
                chunk_alloc_failed = true;
            }
        } else if (need_handle) {
            spare_handle = il2cpp::il2cpp_gchandle_new(wrapper, false);
            if (!spare_handle) {
                RWARN("managed", "il2cpp_gchandle_new failed for %s %d", class_id_name(native->class_id),
                      native->instance_id);
                return nullptr;
            }
        }
    }
    // Unused spare_handle was never published to any other thread, so it can be freed right away outside the lock.
    if (spare_handle) il2cpp::il2cpp_gchandle_free(spare_handle);
    if (reclassified) note_object_reclassified(native);
    return result;
}

}  // namespace

void bind_wrapper(Object* native, Il2CppObject* wrapper) {
    // A retired object's wrapper was released at retire_object(); binding a new one would leak its slot and leave
    // m_CachedPtr dangling once the graveyard frees the object.
    if (!native || !wrapper || native->is_destroyed()) return;
    Il2CppClass* klass = il2cpp::il2cpp_object_get_class(wrapper);
    if (classes.object && klass && !is_subclass(klass, classes.object)) {
        RERROR("managed", "refusing to bind non-UnityEngine.Object wrapper %s to %s %d",
               class_full_name(klass).c_str(), class_id_name(native->class_id), native->instance_id);
        return;
    }
    bind_impl(native, wrapper, klass, false);
}

bool has_wrapper(const Object* native) {
    return native && (native->wrapper_slot.load(std::memory_order_acquire) != 0 ||
                      native->wrapper_handle.load(std::memory_order_acquire) != nullptr);
}

namespace {

struct WeakProbe {
    Object* native = nullptr;
    void* weak_handle = nullptr;
};

// Runs in its own non-inlined stack frame so no raw Il2CppObject* pointer to any demoted wrapper lingers in registers
// or the caller's stack frame when Boehm GC conservatively scans the C++ stack during il2cpp_gc_collect(0).
[[gnu::noinline]] void demote_wrappers_to_weak(const std::vector<Object*>& candidates,
                                               std::vector<WeakProbe>& probes_out,
                                               std::vector<Object*>& kept_out) {
    std::vector<void*> strong_to_free;
    strong_to_free.reserve(candidates.size());
    probes_out.reserve(candidates.size());
    for (Object* native : candidates) {
        if (!native || native->is_destroyed()) continue;
        Il2CppObject* w = bound_wrapper(native);
        if (!w) continue;
        void* weak = il2cpp::il2cpp_gchandle_new_weakref(w, false);
        if (!weak) {
            kept_out.push_back(native);
            continue;
        }
        bool demoted = false;
        {
            std::lock_guard<platform::Mutex> lock(g_bind_mutex);
            if (bound_locked(native) == w) {
                const bool was_full = held_by_handle(native);
                if (const uint32_t slot = native->wrapper_slot.exchange(0, std::memory_order_acq_rel)) {
                    write_slot(slot, nullptr);
                    g_keep_free.push_back(slot);
                }
                if (void* h = native->wrapper_handle.exchange(nullptr, std::memory_order_acq_rel)) {
                    g_wrapper_handles--;
                    strong_to_free.push_back(h);
                }
                if (auto it = g_retained_handles.find(native); it != g_retained_handles.end()) {
                    g_retained_handle_count.fetch_sub(uint32_t(it->second.size()), std::memory_order_release);
                    strong_to_free.insert(strong_to_free.end(), it->second.begin(), it->second.end());
                    g_retained_handles.erase(it);
                }
                if (was_full) {
                    g_full_wrappers.erase(native);
                    g_keep_full--;
                }
                demoted = true;
            }
        }
        if (demoted) {
            probes_out.push_back({native, weak});
        } else {
            il2cpp::il2cpp_gchandle_free(weak);
        }
    }
    if (!probes_out.empty()) detail::g_wrapper_rebind_gen.fetch_add(1, std::memory_order_release);
    for (void* h : strong_to_free) il2cpp::il2cpp_gchandle_free(h);
}

[[gnu::noinline]] void scrub_stack_for_gc() {
    volatile uintptr_t pad[128] = {};
    (void)pad[0];
}

}  // namespace

bool probe_wrappers_for_unload(const std::vector<Object*>& candidates, std::vector<Object*>& survived_out) {
    if (!il2cpp::il2cpp_gchandle_new_weakref || !il2cpp::il2cpp_gchandle_get_target || !il2cpp::il2cpp_gchandle_free ||
        !il2cpp::il2cpp_gc_collect)
        return false;
    if (il2cpp::il2cpp_gc_is_disabled && il2cpp::il2cpp_gc_is_disabled()) return false;
    if (candidates.empty()) return true;

    // A wrapper an unfinished incremental cycle marked while it was still strong isn't kept by that mark: the probe's
    // il2cpp_gc_collect (Boehm's GC_gcollect, GC_try_to_collect_inner) first finishes the cycle in progress, then
    // clears every mark and marks the whole heap again before it clears weak links. Collecting once before the
    // demotion as well only doubled the stop (a full collection each, 300+ ms on the Vita at every scene change).
    // RADICAL_UNLOAD_SINGLE_GC=0 brings that collection back, for A/B runs (docs/engine-switches.md).
    static const bool single_gc = env_switch("RADICAL_UNLOAD_SINGLE_GC", true);
    if (!single_gc && il2cpp::il2cpp_gc_is_incremental && il2cpp::il2cpp_gc_is_incremental())
        il2cpp::il2cpp_gc_collect(0);

    std::vector<WeakProbe> probes;
    demote_wrappers_to_weak(candidates, probes, survived_out);
    if (probes.empty()) return true;

    scrub_stack_for_gc();
    il2cpp::il2cpp_gc_collect(0);

    for (const WeakProbe& p : probes) {
        Il2CppObject* survived = il2cpp::il2cpp_gchandle_get_target(p.weak_handle);
        if (survived) {
            // Keep `survived` pinned on the stack while freeing the weak handle and re-binding it to g_keep.
            bind_wrapper(p.native, survived);
            survived_out.push_back(p.native);
        }
        il2cpp::il2cpp_gchandle_free(p.weak_handle);
    }
    return true;
}

Il2CppObject* bound_wrapper(const Object* native) {
    if (!native) return nullptr;
    // Fast path: load wrapper_slot and the write-once g_keep chunk pointer relaxed, then load the
    // slot cell with acquire. Any non-null wrapper written to the cell came from write_slot()'s
    // release store (sequenced-after g_keep publication, set_cached_ptr, and wrapper creation), so
    // a single acquire load establishes full happens-before with one ARMv7 dmb ish instead of two.
    if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_relaxed)) {
        const uint32_t i = slot - 1;
        if (Il2CppObject** chunk = g_keep[i >> kKeepChunkShift].load(std::memory_order_relaxed)) {
            if (Il2CppObject* w = __atomic_load_n(chunk + (i & kKeepChunkMask), __ATOMIC_ACQUIRE)) return w;
        }
    }
    if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_acquire)) return read_slot(slot);
    if (!native->wrapper_handle.load(std::memory_order_acquire)) {
        // Re-check wrapper_slot in case a concurrent table-full -> slot rebind published a slot
        // and then retired the old handle between the two loads above.
        if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_acquire)) return read_slot(slot);
        return nullptr;
    }
    // Rare table-full fallback: read g_full_wrappers under g_bind_mutex rather than dereferencing wrapper_handle
    // lock-free with il2cpp_gchandle_get_target().
    std::lock_guard<platform::Mutex> lock(g_bind_mutex);
    return bound_locked(native);
}

Il2CppObject* wrapper_of(Object* native) {
    if (!native || native->is_destroyed()) return nullptr;
    if (Il2CppObject* bound = bound_wrapper(native)) return bound;
    Il2CppClass* klass = native->managed_class.load(std::memory_order_acquire);
    if (!klass) {
        RWARN("managed", "native %s %d has no managed class", class_id_name(native->class_id), native->instance_id);
        return nullptr;
    }
    // Made outside the lock (it may collect). Another thread may bind one first; then this one is garbage.
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) {
        RWARN("managed", "il2cpp_object_new failed for %s %d", class_id_name(native->class_id), native->instance_id);
        return nullptr;
    }
    return bind_impl(native, obj, klass, true);
}

intptr_t return_object(Object* native) {
    if (!native || native->is_destroyed()) return 0;
    if (__builtin_expect(!profile::on_main() && profile::main_thread_set(), 0)) {
        static std::atomic<bool> warned_off_main{false};
        if (!warned_off_main.exchange(true, std::memory_order_relaxed))
            RWARN("managed", "return_object() called off the main thread (%s %d)", class_id_name(native->class_id),
                  native->instance_id);
    }
    if (void* h = native->wrapper_handle.load(std::memory_order_acquire)) return reinterpret_cast<intptr_t>(h);
    Il2CppObject* wrapper = wrapper_of(native);
    if (!wrapper) return 0;
    for (;;) {
        if (void* h = native->wrapper_handle.load(std::memory_order_acquire)) return reinterpret_cast<intptr_t>(h);
        void* candidate = il2cpp::il2cpp_gchandle_new(wrapper, false);
        if (!candidate) return 0;
        void* existing = nullptr;
        Il2CppObject* current = nullptr;
        bool committed = false;
        {
            std::lock_guard<platform::Mutex> lock(g_bind_mutex);
            existing = native->wrapper_handle.load(std::memory_order_relaxed);
            if (!existing) {
                current = bound_locked(native);
                if (current == wrapper) {
                    native->wrapper_handle.store(candidate, std::memory_order_release);
                    g_wrapper_handles++;
                    g_handles_made++;
                    committed = true;
                }
            }
        }
        if (committed) return reinterpret_cast<intptr_t>(candidate);
        // Never published: safe to free immediately outside g_bind_mutex.
        il2cpp::il2cpp_gchandle_free(candidate);
        if (existing) return reinterpret_cast<intptr_t>(existing);
        if (!current) return 0;
        wrapper = current;  // rebound concurrently; make a handle for the new wrapper
    }
}

void release_wrapper(Object* native) {
    if (!native->wrapper_slot.load(std::memory_order_acquire) &&
        !native->wrapper_handle.load(std::memory_order_acquire) &&
        g_retained_handle_count.load(std::memory_order_acquire) == 0)
        return;
    std::vector<void*> to_free;
    {
        std::lock_guard<platform::Mutex> lock(g_bind_mutex);
        const bool was_full = held_by_handle(native);
        // As Unity does for a destroyed object: its wrapper no longer points at it, so `== null` holds and a later object
        // at the same address isn't reached through it.
        if (Il2CppObject* wrapper = bound_locked(native); wrapper && cached_ptr(wrapper) == reinterpret_cast<intptr_t>(native))
            set_cached_ptr(wrapper, nullptr);
        if (const uint32_t slot = native->wrapper_slot.exchange(0, std::memory_order_acq_rel)) {
            write_slot(slot, nullptr);
            g_keep_free.push_back(slot);
        }
        if (void* h = native->wrapper_handle.exchange(nullptr, std::memory_order_acq_rel)) {
            g_wrapper_handles--;
            to_free.push_back(h);
        }
        if (auto it = g_retained_handles.find(native); it != g_retained_handles.end()) {
            g_retained_handle_count.fetch_sub(uint32_t(it->second.size()), std::memory_order_release);
            to_free.insert(to_free.end(), it->second.begin(), it->second.end());
            g_retained_handles.erase(it);
        }
        if (was_full) {
            g_full_wrappers.erase(native);
            g_keep_full--;
        }
    }
    for (void* h : to_free) il2cpp::il2cpp_gchandle_free(h);
}

void set_wrapper_table_limit(uint32_t slots) {
    std::lock_guard<platform::Mutex> lock(g_bind_mutex);
    g_keep_limit = std::min<uint32_t>(slots, kKeepChunk * kKeepChunks);
}

WrapperCounts wrapper_counts() {
    std::lock_guard<platform::Mutex> lock(g_bind_mutex);
    WrapperCounts c;
    c.kept = slots_in_use();
    c.slots = g_keep_made;
    c.handles = g_wrapper_handles;
    c.retained_handles = g_retained_handle_count.load(std::memory_order_relaxed);
    c.table_full = g_keep_full;
    c.handles_made = g_handles_made;
    c.wrappers_made = g_wrappers_made;
    return c;
}

void store_ref(Il2CppObject* holder, void* slot, Il2CppObject* value) {
    il2cpp::il2cpp_gc_wbarrier_set_field(holder, static_cast<void**>(slot), value);
}

size_t object_header_size() {
    static size_t header = 0;
    if (!header) {
        Il2CppClass* sys_obj = find_class("System", "Object");
        int32_t sz = sys_obj ? il2cpp::il2cpp_class_instance_size(sys_obj) : 0;
        header = sz > 0 ? size_t(sz) : 2 * sizeof(void*);
    }
    return header;
}

void* array_data(Il2CppArray* array) {
    if (!array) return nullptr;
    if (il2cpp::il2cpp_array_data_ptr) return il2cpp::il2cpp_array_data_ptr(array);
    static const uint32_t header = il2cpp::il2cpp_array_object_header_size();
    return reinterpret_cast<char*>(array) + header;
}

std::string exception_stack_trace(Il2CppException* exc) {
    // il2cpp_format_stack_trace only returns Exception.stack_trace, which IL2CPP fills lazily
    // from the captured frames when managed code reads Exception.StackTrace. So read that.
    if (!exc) return std::string();
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(reinterpret_cast<Il2CppObject*>(exc));
    const MethodInfo* getter = il2cpp::il2cpp_class_get_method_from_name(k, "get_StackTrace", 0);
    // dn2cpp's System.Exception is built in, without a compiled getter: its frames come from il2cpp_format_stack_trace.
    if (getter && (!il2cpp::radical_method_invokable || il2cpp::radical_method_invokable(getter))) {
        Il2CppException* inner = nullptr;
        Il2CppObject* s = il2cpp::il2cpp_runtime_invoke(getter, exc, nullptr, &inner);
        if (!inner && s) return to_utf8(reinterpret_cast<Il2CppString*>(s));
    }
    char trace[8192];
    trace[0] = '\0';
    il2cpp::il2cpp_format_stack_trace(exc, trace, sizeof trace);
    trace[sizeof trace - 1] = '\0';
    return trace;
}

namespace {
int g_main_dispatch_depth = 0;
thread_local int t_dispatch_depth = 0;
}  // namespace

namespace {
std::atomic<bool> g_log_callback_defined{false};
// Application.CallLogCallback, resolved on the main thread (class lookups aren't for other threads).
const MethodInfo* g_call_log_callback = nullptr;
bool g_call_log_callback_resolved = false;
thread_local bool t_in_log_callback = false;
WorkerLogQueue g_worker_logs;

// Main thread only.
const MethodInfo* call_log_callback_method() {
    if (g_call_log_callback_resolved) return g_call_log_callback;
    g_call_log_callback_resolved = true;
    Il2CppClass* k = find_class("UnityEngine", "Application");
    const MethodInfo* m = k ? il2cpp::il2cpp_class_get_method_from_name(k, "CallLogCallback", 4) : nullptr;
    if (m && il2cpp::radical_method_invokable && !il2cpp::radical_method_invokable(m)) m = nullptr;
    g_call_log_callback = m;
    return m;
}

// Main thread: Application.CallLogCallback(condition, stackTrace, type, invokedOnMainThread).
void call_log_callback(const std::string& condition, const std::string& stack_trace, int32_t log_type,
                       bool on_main_thread) {
    const MethodInfo* method = call_log_callback_method();
    if (!method) return;
    DispatchScope dispatch;
    t_in_log_callback = true;
    Il2CppString* text = il2cpp::il2cpp_string_new(condition.c_str());
    Il2CppString* stack = il2cpp::il2cpp_string_new(stack_trace.c_str());
    void* args[4] = {text, stack, &log_type, &on_main_thread};
    Il2CppException* exc = nullptr;
    il2cpp::il2cpp_runtime_invoke(method, nullptr, args, &exc);
    t_in_log_callback = false;
    if (exc) {
        char message[1024] = {0};
        il2cpp::il2cpp_format_exception(exc, message, sizeof message);
        RWARN_ONCE("managed", "an Application.logMessageReceived handler threw: %s", message);
    }
}
}  // namespace

void set_log_callback_defined(bool defined) { g_log_callback_defined.store(defined, std::memory_order_release); }

std::string exception_log_condition(const char* formatted) {
    // il2cpp_format_exception writes "System.NullReferenceException: <message>"; Unity's log line, and the condition
    // logMessageReceived gets, names the type without its namespace.
    std::string s = formatted ? formatted : "";
    const size_t colon = s.find(": ");
    const size_t name_end = colon == std::string::npos ? s.size() : colon;
    if (s.find(' ') < name_end) return s;  // not "<type>: ..."
    const size_t dot = s.rfind('.', name_end);
    return dot == std::string::npos ? s : s.substr(dot + 1);
}

void send_log_callback(const std::string& condition, const std::string& stack_trace, int32_t log_type) {
    // Application.logMessageReceived(Threaded): Unity calls Application.CallLogCallback for every message once a
    // handler is set (SetLogCallbackDefined), saying whether it came from the main thread: logMessageReceived's
    // handlers get the main thread's messages, logMessageReceivedThreaded's every thread's. A main-thread message is
    // delivered now. Another thread's waits in g_worker_logs for the main thread (deliver_worker_logs, each frame),
    // which calls CallLogCallback with invokedOnMainThread false, so only the threaded handlers get it: the handler
    // fields are plain managed statics the main thread subscribes and unsubscribes, and a worker reading them would
    // race those writes. Unity calls the threaded handlers on the logging thread itself; here they run on the main
    // thread, at the start of the next frame.
    if (!g_log_callback_defined.load(std::memory_order_acquire) || t_in_log_callback) return;
    if (!profile::on_main()) {
        g_worker_logs.push({condition, stack_trace, log_type});
        return;
    }
    call_log_callback(condition, stack_trace, log_type, true);
}

void deliver_worker_logs() {
    static std::vector<WorkerLogQueue::Message> batch;
    const uint64_t dropped = g_worker_logs.take(batch);
    if (dropped) RWARN("managed", "%llu messages logged on other threads were dropped (more than 1024 waiting)",
                       static_cast<unsigned long long>(dropped));
    if (batch.empty() || !g_log_callback_defined.load(std::memory_order_acquire)) return;
    for (const WorkerLogQueue::Message& m : batch) call_log_callback(m.condition, m.stack_trace, m.log_type, false);
}

[[gnu::noinline, gnu::cold]] void log_invoke_exception(const MethodInfo* method, Il2CppException* exc, const char* what) {
    char message[4096];
    message[0] = '\0';
    il2cpp::il2cpp_format_exception(exc, message, sizeof message);
    message[sizeof message - 1] = '\0';
    std::string stack = exception_stack_trace(exc);
    // Unity logs an exception a script call throws through Debug.LogException: logMessageReceived sees every one.
    if (g_log_callback_defined.load(std::memory_order_acquire) && !t_in_log_callback) {
        send_log_callback(exception_log_condition(message), stack, 4);
    }
    constexpr size_t kMaxStoredTrace = 8191;
    if (stack.size() > kMaxStoredTrace) stack.resize(kMaxStoredTrace);
    if (increment_existing_exception(method, what, message, stack)) return;
    std::string method_name;
    if (method) {
        Il2CppClass* k = il2cpp::il2cpp_method_get_class(method);
        method_name = std::string(k ? il2cpp::il2cpp_class_get_name(k) : "?") + "." + il2cpp::il2cpp_method_get_name(method);
    }
    std::string first_phase;
    if (!add_exception(method, method_name, message, stack, what, &first_phase)) return;
    RERROR("managed", "exception in %s [%s]: %s", what, first_phase.c_str(), message);
    RERROR("managed", "  managed stack:\n%s", !stack.empty() ? stack.c_str() : "  (empty)");
    // The inner exceptions (a TypeInitializationException says only which type's initializer threw).
    FieldInfo* inner_field = inner_exception_field(exc);
    Il2CppObject* inner = nullptr;
    if (inner_field && exc && il2cpp::il2cpp_field_get_value)
        il2cpp::il2cpp_field_get_value(reinterpret_cast<Il2CppObject*>(exc), inner_field, &inner);
    for (int depth = 1; inner && depth <= 4; depth++) {
        char inner_message[4096];
        inner_message[0] = '\0';
        auto* ie = reinterpret_cast<Il2CppException*>(inner);
        il2cpp::il2cpp_format_exception(ie, inner_message, sizeof inner_message);
        inner_message[sizeof inner_message - 1] = '\0';
        std::string inner_stack = exception_stack_trace(ie);
        RERROR("managed", "  inner exception %d: %s", depth, inner_message);
        RERROR("managed", "    managed stack:\n%s", inner_stack.empty() ? "  (empty)" : inner_stack.c_str());
        Il2CppObject* next = nullptr;
        il2cpp::il2cpp_field_get_value(inner, inner_field, &next);
        inner = next;
    }
}

void reset_for_test() {
    g_images.clear();
    g_inner_exception_field.store(nullptr, std::memory_order_release);
    g_cached_ptr_field = nullptr;
    detail::g_cached_ptr_offset = 0;
    classes = Classes{};
    g_call_log_callback = nullptr;
    g_call_log_callback_resolved = false;
    g_log_callback_defined.store(false, std::memory_order_release);
    std::lock_guard<platform::Mutex> lock(g_exceptions_mutex);
    g_exceptions.clear();
}

int dispatch_depth() { return profile::on_main() ? g_main_dispatch_depth : t_dispatch_depth; }
DispatchScope::DispatchScope() : on_main_(profile::on_main()) {
    if (on_main_) g_main_dispatch_depth++;
    else t_dispatch_depth++;
}
DispatchScope::~DispatchScope() {
    if (on_main_) g_main_dispatch_depth--;
    else t_dispatch_depth--;
}

bool invoke(const MethodInfo* method, void* obj, void** args, const char* what, Il2CppObject** result) {
    DispatchScope scope;
    Il2CppException* exc = nullptr;
    Il2CppObject* r = il2cpp::il2cpp_runtime_invoke(method, obj, args, &exc);
    if (result) *result = r;
    if (!exc) return true;
    log_invoke_exception(method, exc, what);
    return false;
}

const std::vector<ExceptionRecord>& exceptions() { return g_exceptions.records(); }

void record_exception(const char* what, const std::string& text) {
    std::string first_phase;
    if (!add_exception(nullptr, std::string(), text, std::string(), what, &first_phase)) return;
    RERROR("managed", "exception in %s [%s]: %s", what, first_phase.c_str(), text.c_str());
}

void record_delegate_exception(const char* what) {
    record_exception(what, "exception in a dn2cpp delegate (no details)");
}

bool instance_field(Il2CppObject* obj, const char* field, void* out) {
    if (!obj) return false;
    FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(il2cpp::il2cpp_object_get_class(obj), field);
    if (!f) return false;
    il2cpp::il2cpp_field_get_value(obj, f, out);
    return true;
}

}  // namespace radical::managed

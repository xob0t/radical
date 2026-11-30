#include "scripting/managed.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "core/log.h"
#include "core/object.h"
#include "scripting/icalls.h"

namespace radical::managed {

Classes classes;

namespace {

FieldInfo* g_cached_ptr_field = nullptr;
size_t g_cached_ptr_offset = 0;
std::vector<ExceptionRecord> g_exceptions;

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

}  // namespace

Il2CppClass* find_class(const char* ns, const char* name) {
    collect_images();
    for (const Image& img : g_images)
        if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(img.image, ns, name)) return k;
    return nullptr;
}

Il2CppClass* find_class(const char* image, const char* ns, const char* name) {
    collect_images();
    for (const Image& img : g_images)
        if (img.name == image) return il2cpp::il2cpp_class_from_name(img.image, ns, name);
    return nullptr;
}

bool is_subclass(Il2CppClass* klass, Il2CppClass* base) {
    if (!klass || !base) return false;
    return klass == base || il2cpp::il2cpp_class_is_subclass_of(klass, base, true);
}

bool init() {
    classes.object = find_class("UnityEngine", "Object");
    classes.game_object = find_class("UnityEngine", "GameObject");
    classes.component = find_class("UnityEngine", "Component");
    classes.transform = find_class("UnityEngine", "Transform");
    classes.behaviour = find_class("UnityEngine", "Behaviour");
    classes.mono_behaviour = find_class("UnityEngine", "MonoBehaviour");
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
    g_cached_ptr_offset = il2cpp::il2cpp_field_get_offset(g_cached_ptr_field);
    set_object_destroy_hook(release_wrapper);
    RLOG("managed", "m_CachedPtr at offset %zu; native instance id at offset %d", g_cached_ptr_offset,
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
    if (!s) return out;
    out.reserve(len);
    for (int32_t i = 0; i < len; i++) {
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

std::u16string utf8_to_utf16(const std::string& s) {
    std::u16string out;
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

void set_out_string(ManagedSpanWrapper* out, const std::string& utf8) {
    std::u16string w = utf8_to_utf16(utf8);
    if (w.empty()) {
        // OutStringMarshaller: length 0 with a non-null begin means "", and is not freed.
        out->begin = reinterpret_cast<void*>(uintptr_t(1));
        out->length = 0;
        return;
    }
    void* p = bindings_malloc(w.size() * sizeof(char16_t));
    std::memcpy(p, w.data(), w.size() * sizeof(char16_t));
    out->begin = p;
    out->length = static_cast<int32_t>(w.size());
}

intptr_t cached_ptr(Il2CppObject* obj) {
    if (!obj) return 0;
    return *reinterpret_cast<intptr_t*>(reinterpret_cast<char*>(obj) + g_cached_ptr_offset);
}

void set_cached_ptr(Il2CppObject* obj, const Object* native) {
    *reinterpret_cast<intptr_t*>(reinterpret_cast<char*>(obj) + g_cached_ptr_offset) =
        reinterpret_cast<intptr_t>(native);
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
// lock-free: an object's slot and handle are atomics, published after what they point to, and the table's chunks
// never move. A destroyed object's slot goes on a free list for the next bind.
namespace {

// 2016 bytes a chunk on 32-bit ARM: two to a 4 KiB heap block, so writing one slot dirties one block, whether or not
// Boehm adds its byte past the end. On 64-bit (PC) a chunk is a block of its own.
constexpr uint32_t kKeepChunk = 504;
constexpr uint32_t kKeepChunks = 16384;  // 8.3 million wrappers; past that, a native object holds a strong handle
std::atomic<Il2CppObject**> g_keep[kKeepChunks];
std::mutex g_bind_mutex;
// Under g_bind_mutex:
uint32_t g_keep_made = 0;              // slots handed out at least once (the table's high-water mark)
uint32_t g_keep_limit = kKeepChunk * kKeepChunks;  // slots in use at most (set_wrapper_table_limit, for tests)
std::vector<uint32_t> g_keep_free;     // released slots, for the next bind
uint32_t g_wrapper_handles = 0;        // wrapper handles alive (Object::wrapper_handle)
uint32_t g_keep_full = 0;              // native objects whose wrapper a handle holds: no slot could be had
uint64_t g_handles_made = 0;           // wrapper handles made, all time
uint64_t g_wrappers_made = 0;          // wrappers wrapper_of made and bound, all time

Il2CppObject** keep_slot(uint32_t slot) {
    const uint32_t i = slot - 1;
    return g_keep[i / kKeepChunk].load(std::memory_order_acquire) + i % kKeepChunk;
}

Il2CppObject* read_slot(uint32_t slot) { return __atomic_load_n(keep_slot(slot), __ATOMIC_ACQUIRE); }

// Under g_bind_mutex: a slot's new value, published after the wrapper's m_CachedPtr, through the write barrier.
void write_slot(uint32_t slot, Il2CppObject* wrapper) {
    std::atomic_thread_fence(std::memory_order_release);
    store_ref(nullptr, keep_slot(slot), wrapper);
}

uint32_t slots_in_use() { return g_keep_made - uint32_t(g_keep_free.size()); }

// Under g_bind_mutex: a slot holding wrapper (a released one first), or 0 if the table is full or its memory can't be
// had.
uint32_t keep_add(Il2CppObject* wrapper) {
    if (slots_in_use() >= g_keep_limit) return 0;
    uint32_t slot;
    if (!g_keep_free.empty()) {
        slot = g_keep_free.back();
        g_keep_free.pop_back();
    } else {
        const uint32_t i = g_keep_made;
        if (i >= kKeepChunk * kKeepChunks) return 0;
        if (!g_keep[i / kKeepChunk].load(std::memory_order_relaxed)) {
            void* chunk = il2cpp::il2cpp_gc_alloc_fixed(kKeepChunk * sizeof(Il2CppObject*));
            if (!chunk) return 0;
            std::memset(chunk, 0, kKeepChunk * sizeof(Il2CppObject*));
            g_keep[i / kKeepChunk].store(static_cast<Il2CppObject**>(chunk), std::memory_order_release);
        }
        g_keep_made = i + 1;
        slot = i + 1;
    }
    write_slot(slot, wrapper);
    return slot;
}

// Under g_bind_mutex.
Il2CppObject* bound_locked(const Object* native) {
    if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_relaxed)) return read_slot(slot);
    if (void* h = native->wrapper_handle.load(std::memory_order_relaxed)) return il2cpp::il2cpp_gchandle_get_target(h);
    return nullptr;
}

// Under g_bind_mutex: whether a handle holds the object's wrapper because it has no slot.
bool held_by_handle(const Object* native) {
    return !native->wrapper_slot.load(std::memory_order_relaxed) &&
           native->wrapper_handle.load(std::memory_order_relaxed);
}

void* new_handle(Il2CppObject* wrapper) {
    void* h = il2cpp::il2cpp_gchandle_new(wrapper, false);
    g_wrapper_handles++;
    g_handles_made++;
    return h;
}

void free_handle(Object* native) {
    void* h = native->wrapper_handle.exchange(nullptr, std::memory_order_acq_rel);
    if (!h) return;
    il2cpp::il2cpp_gchandle_free(h);
    g_wrapper_handles--;
}

// Under g_bind_mutex: binds wrapper to native, replacing what was bound.
void bind_locked(Object* native, Il2CppObject* wrapper) {
    const bool was_full = held_by_handle(native);
    set_cached_ptr(wrapper, native);
    // A handle returned for the wrapper this one replaces goes, as before; one for this wrapper stays (a thread may be
    // returning it right now).
    if (void* h = native->wrapper_handle.load(std::memory_order_relaxed);
        h && il2cpp::il2cpp_gchandle_get_target(h) != wrapper)
        free_handle(native);
    if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_relaxed)) {
        write_slot(slot, wrapper);
    } else if (const uint32_t slot = keep_add(wrapper)) {
        native->wrapper_slot.store(slot, std::memory_order_release);
    } else if (!native->wrapper_handle.load(std::memory_order_relaxed)) {
        native->wrapper_handle.store(new_handle(wrapper), std::memory_order_release);
    }
    native->managed_class = il2cpp::il2cpp_object_get_class(wrapper);
    const bool full = held_by_handle(native);
    if (full != was_full) full ? g_keep_full++ : g_keep_full--;
}

}  // namespace

void bind_wrapper(Object* native, Il2CppObject* wrapper) {
    std::lock_guard<std::mutex> lock(g_bind_mutex);
    bind_locked(native, wrapper);
}

Il2CppObject* bound_wrapper(const Object* native) {
    if (!native) return nullptr;
    if (const uint32_t slot = native->wrapper_slot.load(std::memory_order_acquire)) return read_slot(slot);
    if (void* h = native->wrapper_handle.load(std::memory_order_acquire)) return il2cpp::il2cpp_gchandle_get_target(h);
    return nullptr;
}

Il2CppObject* wrapper_of(Object* native) {
    if (!native) return nullptr;
    if (Il2CppObject* bound = bound_wrapper(native)) return bound;
    Il2CppClass* klass = native->managed_class;
    if (!klass) {
        RWARN("managed", "native %s %d has no managed class", class_id_name(native->class_id), native->instance_id);
        return nullptr;
    }
    // Made outside the lock (it may collect). Another thread may bind one first; then this one is garbage.
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    std::lock_guard<std::mutex> lock(g_bind_mutex);
    if (Il2CppObject* bound = bound_locked(native)) return bound;
    bind_locked(native, obj);
    g_wrappers_made++;
    return obj;
}

intptr_t return_object(Object* native) {
    if (!native) return 0;
    if (void* h = native->wrapper_handle.load(std::memory_order_acquire)) return reinterpret_cast<intptr_t>(h);
    if (!wrapper_of(native)) return 0;
    std::lock_guard<std::mutex> lock(g_bind_mutex);
    void* h = native->wrapper_handle.load(std::memory_order_relaxed);
    if (!h) {
        Il2CppObject* wrapper = bound_locked(native);
        if (!wrapper) return 0;
        h = new_handle(wrapper);
        native->wrapper_handle.store(h, std::memory_order_release);
    }
    return reinterpret_cast<intptr_t>(h);
}

void release_wrapper(Object* native) {
    if (!native->wrapper_slot.load(std::memory_order_acquire) && !native->wrapper_handle.load(std::memory_order_acquire))
        return;
    std::lock_guard<std::mutex> lock(g_bind_mutex);
    const bool was_full = held_by_handle(native);
    // As Unity does for a destroyed object: its wrapper no longer points at it, so `== null` holds and a later object
    // at the same address isn't reached through it.
    if (Il2CppObject* wrapper = bound_locked(native); wrapper && cached_ptr(wrapper) == reinterpret_cast<intptr_t>(native))
        set_cached_ptr(wrapper, nullptr);
    if (const uint32_t slot = native->wrapper_slot.exchange(0, std::memory_order_acq_rel)) {
        write_slot(slot, nullptr);
        g_keep_free.push_back(slot);
    }
    free_handle(native);
    if (was_full) g_keep_full--;
}

void set_wrapper_table_limit(uint32_t slots) {
    std::lock_guard<std::mutex> lock(g_bind_mutex);
    g_keep_limit = std::min<uint32_t>(slots, kKeepChunk * kKeepChunks);
}

WrapperCounts wrapper_counts() {
    std::lock_guard<std::mutex> lock(g_bind_mutex);
    WrapperCounts c;
    c.kept = slots_in_use();
    c.slots = g_keep_made;
    c.handles = g_wrapper_handles;
    c.table_full = g_keep_full;
    c.handles_made = g_handles_made;
    c.wrappers_made = g_wrappers_made;
    return c;
}

void store_ref(Il2CppObject* holder, void* slot, Il2CppObject* value) {
    il2cpp::il2cpp_gc_wbarrier_set_field(holder, static_cast<void**>(slot), value);
}

void* array_data(Il2CppArray* array) {
    static const uint32_t header = il2cpp::il2cpp_array_object_header_size();
    return reinterpret_cast<char*>(array) + header;
}

std::string exception_stack_trace(Il2CppException* exc) {
    // il2cpp_format_stack_trace only returns Exception.stack_trace, which IL2CPP fills lazily
    // from the captured frames when managed code reads Exception.StackTrace. So read that.
    if (!exc) return std::string();
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(reinterpret_cast<Il2CppObject*>(exc));
    const MethodInfo* getter = il2cpp::il2cpp_class_get_method_from_name(k, "get_StackTrace", 0);
    if (getter) {
        Il2CppException* inner = nullptr;
        Il2CppObject* s = il2cpp::il2cpp_runtime_invoke(getter, exc, nullptr, &inner);
        if (!inner && s) return to_utf8(reinterpret_cast<Il2CppString*>(s));
    }
    char trace[8192] = {0};
    il2cpp::il2cpp_format_stack_trace(exc, trace, sizeof trace);
    return trace;
}

bool invoke(const MethodInfo* method, void* obj, void** args, const char* what, Il2CppObject** result) {
    Il2CppException* exc = nullptr;
    Il2CppObject* r = il2cpp::il2cpp_runtime_invoke(method, obj, args, &exc);
    if (result) *result = r;
    if (!exc) return true;
    char message[4096] = {0};
    char trace[8192] = {0};
    il2cpp::il2cpp_format_exception(exc, message, sizeof message);
    std::string stack = exception_stack_trace(exc);
    std::snprintf(trace, sizeof trace, "%s", stack.c_str());
    for (ExceptionRecord& e : g_exceptions) {
        if (e.text == message && e.trace == trace) {
            e.count++;
            return false;
        }
    }
    ExceptionRecord rec;
    rec.text = message;
    rec.trace = trace;
    rec.first_where = what;
    rec.first_phase = icalls::current_phase();
    rec.count = 1;
    g_exceptions.push_back(rec);
    RERROR("managed", "exception in %s [%s]: %s", what, rec.first_phase.c_str(), message);
    RERROR("managed", "  managed stack:\n%s", trace[0] ? trace : "  (empty)");
    // The inner exceptions (a TypeInitializationException says only which type's initializer threw).
    static FieldInfo* inner_field = nullptr;
    if (!inner_field)
        if (Il2CppClass* ek = find_class("mscorlib.dll", "System", "Exception"))
            inner_field = il2cpp::il2cpp_class_get_field_from_name(ek, "_innerException");
    Il2CppObject* inner = nullptr;
    if (inner_field) il2cpp::il2cpp_field_get_value(reinterpret_cast<Il2CppObject*>(exc), inner_field, &inner);
    for (int depth = 1; inner && depth <= 4; depth++) {
        char inner_message[4096] = {0};
        auto* ie = reinterpret_cast<Il2CppException*>(inner);
        il2cpp::il2cpp_format_exception(ie, inner_message, sizeof inner_message);
        std::string inner_stack = exception_stack_trace(ie);
        RERROR("managed", "  inner exception %d: %s", depth, inner_message);
        RERROR("managed", "    managed stack:\n%s", inner_stack.empty() ? "  (empty)" : inner_stack.c_str());
        Il2CppObject* next = nullptr;
        il2cpp::il2cpp_field_get_value(inner, inner_field, &next);
        inner = next;
    }
    return false;
}

const std::vector<ExceptionRecord>& exceptions() { return g_exceptions; }

bool static_field(Il2CppClass* klass, const char* field, void* out) {
    if (!klass) return false;
    FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(klass, field);
    if (!f) return false;
    il2cpp::il2cpp_field_static_get_value(f, out);
    return true;
}

bool instance_field(Il2CppObject* obj, const char* field, void* out) {
    if (!obj) return false;
    FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(il2cpp::il2cpp_object_get_class(obj), field);
    if (!f) return false;
    il2cpp::il2cpp_field_get_value(obj, f, out);
    return true;
}

}  // namespace radical::managed

// Helpers over the IL2CPP API: class lookup, names, strings, wrappers, invocation.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "scripting/exception_table.h"
#include "scripting/il2cpp_api.h"

namespace radical {
class Object;
}

namespace radical::managed {

// UnityEngine.Bindings.ManagedSpanWrapper: how Unity 6 bindings pass strings and spans.
// Strings are UTF-16, length in chars. Out-strings are allocated by native code and freed by
// managed code through BindingsAllocator.Free (ours, see bindings/core.cpp).
struct ManagedSpanWrapper {
    void* begin;
    int32_t length;
};

// UnityEngine.Bindings.BlittableArrayWrapper.
struct BlittableArrayWrapper {
    void* data;
    int32_t size;
    int32_t update_flags;
};

struct Classes {
    Il2CppClass* object = nullptr;         // UnityEngine.Object
    Il2CppClass* game_object = nullptr;
    Il2CppClass* component = nullptr;
    Il2CppClass* transform = nullptr;
    Il2CppClass* rect_transform = nullptr;
    Il2CppClass* behaviour = nullptr;
    Il2CppClass* mono_behaviour = nullptr;
    Il2CppClass* scriptable_object = nullptr;
    Il2CppClass* camera = nullptr;
    Il2CppClass* audio_listener = nullptr;
};
extern Classes classes;

// Call once after il2cpp_init. Finds the engine classes and UnityEngine.Object.m_CachedPtr.
bool init();
// TEST-ONLY: clears cached images, exception records, and resolved field/method pointers so a unit test
// can swap fake IL2CPP/dn2cpp runtimes cleanly within one process.
void reset_for_test();

Il2CppClass* find_class(const char* ns, const char* name);
// Throws a managed exception of class ns.name with `message` out of the icall that calls it, as Unity's native code
// throws one (Texture.GetPixels on a texture that isn't readable). It doesn't return.
[[noreturn]] void raise(const char* ns, const char* name, const std::string& message);
Il2CppClass* find_class(const char* image, const char* ns, const char* name);
// A loaded image by file name ("UnityEngine.CoreModule.dll"), or null.
const Il2CppImage* find_image(const char* name);
bool is_subclass(Il2CppClass* klass, Il2CppClass* base);  // klass == base counts
// Whether any of the method's parameters is passed by reference (ref, out, in). The engine's by-value dispatch never
// picks such an overload, as Unity doesn't (SendMessage-style messages, physics messages, animation-event receivers,
// OnRenderImage, StartCoroutine(string), RADICAL_TEST_CALLS): its argument would be the value where the method
// takes a pointer to a slot, and a write through it would corrupt the value.
bool takes_byref(const MethodInfo* method);
// Calls `visit` with a fresh instance of each attribute declared on `klass` itself (not its parents) that is
// `attr_class` or derives from it. No other attribute is constructed, so no unrelated attribute's code runs. An
// instance is kept alive only for its visit. Visits nothing unless it returns `ok`. Only dn2cpp's bridge has this
// lookup (radical_custom_attrs_of_type): libil2cpp exports no filtered one, so there it returns `unsupported`.
enum class AttrLookup { ok, unsupported, failed };
AttrLookup for_each_class_attribute(Il2CppClass* klass, Il2CppClass* attr_class,
                                    const std::function<void(Il2CppObject*)>& visit);
// A script class's [DefaultExecutionOrder] (UnityEngine.DefaultExecutionOrder.m_Order), its own or the nearest base
// class's (Unity reads it with GetCustomAttributes(inherit: true)); 0 without one. Unity's player uses it for a script
// whose MonoScript has no execution order of its own (assets::script_execution_order). Read once per class, then cached;
// thread-safe. A lookup that fails is logged once and counts as 0.
int32_t default_execution_order(Il2CppClass* klass);

// Cecil-style full names, as IL2CPP's generated code spells icall names:
// nested types joined by '/', byref '&', pointer '*', arrays '[]'.
std::string class_full_name(Il2CppClass* klass);
std::string type_full_name(const Il2CppType* type);
std::string method_full_name(const MethodInfo* method);  // Type::Name(Params)
std::string method_short_name(const MethodInfo* method);  // Type::Name

std::string utf16_to_utf8(const Il2CppChar* s, int32_t len);
std::u16string utf8_to_utf16(std::string_view s);
std::string to_utf8(const ManagedSpanWrapper* span);
std::string to_utf8(Il2CppString* s);

// Zero-allocation UTF-16 ManagedSpanWrapper -> UTF-8 std::string_view using a stack buffer for typical
// Unity identifiers (ASCII <= 128 chars or non-ASCII <= 42 UTF-16 code units), falling back to a heap
// std::string only for longer strings. Matches managed::to_utf8() byte-for-byte.
class SpanUtf8 {
public:
    explicit SpanUtf8(const ManagedSpanWrapper* span) {
        if (!span || !span->begin || span->length <= 0) return;
        const auto* s = static_cast<const Il2CppChar*>(span->begin);
        const int32_t len = span->length;
        if (size_t(len) <= sizeof(stack_)) {
            int32_t i = 0;
            for (; i < len && s[i] < 0x80; i++) stack_[i] = char(s[i]);
            if (i == len) {
                view_ = std::string_view(stack_, size_t(len));
                return;
            }
            if (size_t(len) * 3 <= sizeof(stack_)) {
                size_t out = size_t(i);
                for (; i < len; i++) {
                    uint32_t c = s[i];
                    if (c >= 0xd800u && c < 0xdc00u && i + 1 < len && s[i + 1] >= 0xdc00u && s[i + 1] < 0xe000u) {
                        c = 0x10000u + ((c - 0xd800u) << 10) + (s[i + 1] - 0xdc00u);
                        i++;
                    }
                    if (c < 0x80u) {
                        stack_[out++] = char(c);
                    } else if (c < 0x800u) {
                        stack_[out++] = char(0xc0u | (c >> 6));
                        stack_[out++] = char(0x80u | (c & 0x3fu));
                    } else if (c < 0x10000u) {
                        stack_[out++] = char(0xe0u | (c >> 12));
                        stack_[out++] = char(0x80u | ((c >> 6) & 0x3fu));
                        stack_[out++] = char(0x80u | (c & 0x3fu));
                    } else {
                        stack_[out++] = char(0xf0u | (c >> 18));
                        stack_[out++] = char(0x80u | ((c >> 12) & 0x3fu));
                        stack_[out++] = char(0x80u | ((c >> 6) & 0x3fu));
                        stack_[out++] = char(0x80u | (c & 0x3fu));
                    }
                }
                view_ = std::string_view(stack_, out);
                return;
            }
        }
        heap_ = utf16_to_utf8(s, len);
        view_ = heap_;
    }

    SpanUtf8(const SpanUtf8&) = delete;
    SpanUtf8& operator=(const SpanUtf8&) = delete;

    std::string_view view() const noexcept { return view_; }
    bool empty() const noexcept { return view_.empty(); }
    const char* data() const noexcept { return view_.data(); }
    size_t size() const noexcept { return view_.size(); }

private:
    char stack_[128];
    std::string heap_;
    std::string_view view_;
};
// Fills an out-string span with a copy allocated by bindings_malloc.
void set_out_string(ManagedSpanWrapper* out, std::string_view utf8);
void* bindings_malloc(size_t size);
void bindings_free(void* p);

// UnityEngine.Object.m_CachedPtr.
namespace detail {
extern size_t g_cached_ptr_offset;
}
inline intptr_t cached_ptr(Il2CppObject* obj) noexcept {
    if (!obj) return 0;
    intptr_t ptr = 0;
    std::memcpy(&ptr, reinterpret_cast<const char*>(obj) + detail::g_cached_ptr_offset, sizeof(ptr));
    return ptr;
}
inline void set_cached_ptr(Il2CppObject* obj, const Object* native) noexcept {
    const intptr_t ptr = reinterpret_cast<intptr_t>(native);
    std::memcpy(reinterpret_cast<char*>(obj) + detail::g_cached_ptr_offset, &ptr, sizeof(ptr));
}

// Binds an existing managed wrapper to a native object: sets m_CachedPtr, and keeps the wrapper alive while the native
// object lives (managed.cpp, "Wrappers"). Replaces a wrapper bound before; any GC handle already returned for the
// replaced wrapper stays alive until the native object is destroyed so an in-flight handle never resolves to another
// object. Thread-safe, as are the four below.
void bind_wrapper(Object* native, Il2CppObject* wrapper);
// A native object is being destroyed (Object::begin_destroy calls it, after removing the object from the registry and
// waiting for active snapshots): its wrapper's m_CachedPtr is cleared, as Unity clears it, and its slot and GC
// handles (current and any retained from rebinds) are released, so the wrappers can be collected.
void release_wrapper(Object* native);
// The wrapper bound to a native object, or null if none is.
Il2CppObject* bound_wrapper(const Object* native);
// Whether a native object has ever had a managed wrapper. A wrapper stays bound (a rebind replaces it, keeping the old
// handles) until the object is destroyed, so for a live object this is "managed code may hold it". Lock-free; never
// touches the GC.
bool has_wrapper(const Object* native);
// Probes which wrapped objects in `candidates` are still strongly reachable from the managed heap (statics, stack,
// live scripts, closures, collections) for Resources.UnloadUnusedAssets(). Temporarily demotes each candidate's strong
// wrapper retention to a weak GC handle, runs a full GC collection, restores strong retention for every survivor
// (appending it to `survived_out`), and leaves collected wrappers unbound (wrapper_slot == 0, wrapper_handle == null).
// Returns false without modifying wrappers when the managed GC weak-handle API is unavailable or GC is disabled.
bool probe_wrappers_for_unload(const std::vector<Object*>& candidates, std::vector<Object*>& survived_out);
// The managed wrapper of a native object, creating one (without running a constructor, as
// Unity does for native objects) when there is none yet. Null for null.
Il2CppObject* wrapper_of(Object* native);
namespace detail {
extern std::atomic<uint32_t> g_wrapper_rebind_gen;
}
// Bumped whenever an existing live object's bound wrapper is replaced (rebind) or demoted (unload probe).
// A live (!destroyed) native object's cached wrapper pointer stays valid and strongly rooted while this is unchanged.
inline uint32_t wrapper_rebind_generation() {
    return detail::g_wrapper_rebind_gen.load(std::memory_order_relaxed);
}
// What Unity 6 icalls return for an object: a GCHandle as IntPtr (Unmarshal.UnmarshalUnityObject). The handle is made
// at the object's first return and kept alive for the native object's lifetime (never freed on rebind).
intptr_t return_object(Object* native);
struct WrapperCounts {
    uint32_t kept = 0;              // native objects whose wrapper a slot of the table holds
    uint32_t slots = 0;             // slots the table has handed out (its high-water mark)
    uint32_t handles = 0;           // active current GC handles on live objects (icall returns, and table_full)
    uint32_t retained_handles = 0;  // handles from rebinds kept alive until their native object is destroyed
    uint32_t table_full = 0;        // native objects whose wrapper a handle holds because no slot could be had
    uint64_t handles_made = 0;      // wrapper handles committed, all time
    uint64_t wrappers_made = 0;     // wrappers wrapper_of made and bound, all time
};
WrapperCounts wrapper_counts();
// Caps the slots in use (tests: a full table). The cap is the table's size by default.
void set_wrapper_table_limit(uint32_t slots);

// Writes a reference into a managed array or object with the GC write barrier.
void store_ref(Il2CppObject* holder, void* slot, Il2CppObject* value);
void* array_data(Il2CppArray* array);
size_t object_header_size();

// Invokes a method, capturing any managed exception. Each distinct exception is logged once
// (message and managed stack); all are counted for the report. Returns false on exception.
bool invoke(const MethodInfo* method, void* obj, void** args, const char* what,
            Il2CppObject** result = nullptr);
// Application.logMessageReceived: whether a handler is set (Application.SetLogCallbackDefined), and a message to send
// it through Application.CallLogCallback (LogType: Error 0, Assert 1, Warning 2, Log 3, Exception 4). From the main
// thread it is delivered now; from another, it waits for deliver_worker_logs and reaches only
// logMessageReceivedThreaded (scripting/worker_log_queue.h). A message logged while a handler runs isn't sent again.
void set_log_callback_defined(bool defined);
void send_log_callback(const std::string& condition, const std::string& stack_trace, int32_t log_type);
// Main thread, once a frame: the messages other threads logged since, to logMessageReceivedThreaded.
void deliver_worker_logs();
// An exception's log condition as Unity writes it, "NullReferenceException: <message>", from
// il2cpp_format_exception's "System.NullReferenceException: <message>".
std::string exception_log_condition(const char* formatted);
// Logs and records a managed exception returned by a direct backend invocation (same format/dedup as invoke()).
void log_invoke_exception(const MethodInfo* method, Il2CppException* exc, const char* what);

// Tracks nesting depth of managed callbacks on the current thread so graveyard flushes only run
// at top-level safe points (never while a native call frame above a managed callback may still
// hold raw Object* pointers).
int dispatch_depth();
struct DispatchScope {
    DispatchScope();
    ~DispatchScope();
    DispatchScope(const DispatchScope&) = delete;
    DispatchScope& operator=(const DispatchScope&) = delete;

private:
    bool on_main_ = false;
};

// The run's distinct exceptions (scripting/exception_table.h).
const std::vector<ExceptionRecord>& exceptions();
// Counts an exception that left managed code somewhere other than invoke() (dn2cpp code called straight through a
// delegate's method pointer, where only a C++ catch sees it), with what is known of it.
void record_exception(const char* what, const std::string& text);
// Direct dn2cpp delegate calls expose no Il2CppException to format. Group failures by callback.
void record_delegate_exception(const char* what);

// Walks a dn2cpp multicast delegate's `prev` chain oldest-first (matching .NET invocation order), calling
// `visit(target, method)` for each node with a non-null method pointer. Uses a small stack buffer for typical
// chains (zero heap allocation); when spilling to native heap memory (>16 entries), pins the head delegate with
// a GC handle for the duration of dispatch so every pending `prev` node and `target` remains strongly reachable
// even if an earlier listener unsubscribes later ones and triggers GC. Uses Floyd's cycle detection so arbitrary-
// length acyclic chains run in full while corrupt cycles terminate cleanly, visiting each unique node once.
// A dn2cpp delegate's layout is [header][void* target][void* method][Il2CppObject* prev], where `method` always
// takes `target` as its first parameter (a static handler's generated dgadap_* adapter ignores a null target).
template <class Visitor>
void for_each_dn2cpp_delegate_entry(Il2CppObject* del, size_t header_size, Visitor&& visit) {
    if (!del) return;
    struct Entry {
        void* target;
        void* method;
    };
    struct DelegatePin {
        Il2CppGCHandle handle = nullptr;
        explicit DelegatePin(Il2CppObject* obj) {
            if (obj && il2cpp::il2cpp_gchandle_new && il2cpp::il2cpp_gchandle_free)
                handle = il2cpp::il2cpp_gchandle_new(obj, false);
        }
        ~DelegatePin() {
            if (handle) il2cpp::il2cpp_gchandle_free(handle);
        }
        DelegatePin(const DelegatePin&) = delete;
        DelegatePin& operator=(const DelegatePin&) = delete;
    };
    auto read_node = [header_size](Il2CppObject* node, void*& target, void*& method, Il2CppObject*& prev) {
        auto* base = reinterpret_cast<const uint8_t*>(node);
        std::memcpy(&target, base + header_size, sizeof(void*));
        std::memcpy(&method, base + header_size + sizeof(void*), sizeof(void*));
        std::memcpy(&prev, base + header_size + 2 * sizeof(void*), sizeof(void*));
    };
    auto prev_of = [header_size](Il2CppObject* node) -> Il2CppObject* {
        Il2CppObject* prev = nullptr;
        std::memcpy(&prev, reinterpret_cast<const uint8_t*>(node) + header_size + 2 * sizeof(void*), sizeof(void*));
        return prev;
    };

    constexpr size_t kInlineCap = 16;
    Entry inline_buf[kInlineCap];
    size_t inline_count = 0;
    std::vector<Entry> heap;
    auto push_entry = [&](void* target, void* method) {
        if (!method) return;
        if (heap.empty() && inline_count < kInlineCap) {
            inline_buf[inline_count++] = {target, method};
        } else {
            if (heap.empty()) {
                heap.reserve(kInlineCap * 2);
                heap.assign(inline_buf, inline_buf + kInlineCap);
            }
            heap.push_back({target, method});
        }
    };

    Il2CppObject* const head = del;
    Il2CppObject* cur = head;
    Il2CppObject* slow = head;
    bool advance_slow = false;
    bool cycle = false;
    while (cur) {
        void* target = nullptr;
        void* method = nullptr;
        Il2CppObject* prev = nullptr;
        read_node(cur, target, method, prev);
        push_entry(target, method);
        cur = prev;
        if (!cur) break;
        if (advance_slow) {
            slow = prev_of(slow);
            if (cur == slow) {
                cycle = true;
                break;
            }
        }
        advance_slow = !advance_slow;
    }

    if (cycle) {
        // Floyd Phase 2: locate exact cycle entry, then collect each unique node (tail + cycle) once.
        Il2CppObject* p1 = head;
        Il2CppObject* p2 = slow;
        while (p1 != p2) {
            p1 = prev_of(p1);
            p2 = prev_of(p2);
        }
        Il2CppObject* const entry = p1;
        inline_count = 0;
        heap.clear();
        for (Il2CppObject* p = head; p && p != entry;) {
            void* target = nullptr;
            void* method = nullptr;
            Il2CppObject* prev = nullptr;
            read_node(p, target, method, prev);
            push_entry(target, method);
            p = prev;
        }
        if (entry) {
            Il2CppObject* p = entry;
            do {
                void* target = nullptr;
                void* method = nullptr;
                Il2CppObject* prev = nullptr;
                read_node(p, target, method, prev);
                push_entry(target, method);
                p = prev;
            } while (p && p != entry);
        }
    }

    DelegatePin pin(!heap.empty() ? head : nullptr);
    const Entry* entries = heap.empty() ? inline_buf : heap.data();
    const size_t count = heap.empty() ? inline_count : heap.size();
    for (size_t i = count; i-- > 0;) visit(entries[i].target, entries[i].method);
}

// Invokes a dn2cpp multicast delegate's chain oldest-first inside a managed::DispatchScope, passing `args...`
// after the delegate's target pointer. An exception out of one handler skips later handlers (matching .NET),
// is caught and recorded via record_delegate_exception(what) when `what` is non-null, and returns false.
template <class... Args>
bool invoke_dn2cpp_delegate(Il2CppObject* del, const char* what, Args... args) {
    if (!del) return true;
    DispatchScope dispatch;
    try {
        for_each_dn2cpp_delegate_entry(del, object_header_size(), [&](void* target, void* method) {
            reinterpret_cast<void (*)(void*, Args...)>(method)(target, args...);
        });
        return true;
    } catch (...) {
        if (what) record_delegate_exception(what);
        return false;
    }
}
// Exception.StackTrace of a managed exception.
std::string exception_stack_trace(Il2CppException* exc);

// Logs the fields of a class (name, offset, type), parents first.
void log_fields(Il2CppClass* klass);

// Field read helper for progress probes. Returns false when missing.
bool instance_field(Il2CppObject* obj, const char* field, void* out);

}  // namespace radical::managed

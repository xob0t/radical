// The icall trace: RADICAL_ICALL_TRACE=<file>, for comparing two runs of the same game on the same input
// (the shipped GameAssembly.dll against one built from recovered IL, tools/recovered/compare.py).
//
// One line per call of an icall we implement or stub, made on the main thread, in call order, under a
// "frame N" line per frame; "frame -1" holds the start-up calls (the scene's Awake and OnEnable, before the
// first frame):
//
//   UnityEngine.Graphics::Internal_DrawMesh_Injected(...)(Mesh#-212, 0, {1,0,0,0,...}, Material#-9, 0, ...)
//
// Arguments are normalized so that identical behaviour prints identical text:
// - numbers by value (floats with 9 significant digits, doubles with 17);
// - strings by length and an FNV-1a hash of every character, with the first 40 shown;
// - engine objects by instance id (a managed wrapper through its m_CachedPtr, a Unity 6 `IntPtr _unity_self`
//   through our object table), System.Type objects by the type's name, other managed objects by class;
// - structs by their fields;
// - arrays by element type, length and a hash: of the raw storage when the elements are flat (numbers and
//   enums only, no padding), otherwise of each element as it prints (references normalized as above);
// - ManagedSpanWrapper by length and a hash of its bytes, the element size taken from the managed method the
//   icall serves (a string is UTF-16, an array T[] has T's size);
// - native pointers as 0 or "p".
// What can't be normalized prints as "<unsupported:why>" (an unknown span element size, an unreadable value,
// an array of more than 4096 non-flat elements), and compare.py reports such a frame as inconclusive.
// Calls from other threads (the GC's finalizers, InControl's or Steam's workers) are left out, since their
// interleaving isn't deterministic.
//
// RADICAL_ICALL_TRACE_FRAMES=a-b writes only frames a to b (each frame's line is still written).
// RADICAL_ICALL_TRACE_MODE=hash writes, instead of the calls, one line per frame with the number of calls
// and an FNV-1a hash of their text: a cheap first pass to find the first frame where two runs differ.
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/object.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::icalls {

namespace {

std::FILE* g_trace = nullptr;
bool g_hash_mode = false;
int g_from = -1, g_to = 0x7fffffff;  // frame -1: start-up, before the first frame (scene Awake, OnEnable)
int g_frame = -1;
DWORD g_main_thread = 0;
uint64_t g_frame_hash = 0;
uint64_t g_frame_calls = 0;
std::vector<const MethodInfo*> g_methods;
std::string g_line;

constexpr uint64_t kFnvBasis = 1469598103934665603ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

uint64_t fnv(const void* p, size_t n, uint64_t h = kFnvBasis) {
    auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * kFnvPrime;
    return h;
}

bool writing() { return g_trace && g_frame >= g_from && g_frame <= g_to && GetCurrentThreadId() == g_main_thread; }

// Reads memory that may not be mapped (a stale pointer argument) without crashing the run.
bool readable(const void* p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (!p || !VirtualQuery(p, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    auto end = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
    return static_cast<const uint8_t*>(p) + n <= end;
}

void put(std::string& out, const char* fmt, ...) {
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    out += buf;
}

std::string engine_object(Object* o) {
    if (!o) return "?";
    std::string s = class_id_name(o->class_id);
    put(s, "#%d", o->instance_id);
    return s;
}

// What can't be normalized is said so, never guessed: "<unsupported:why>". tools/recovered/compare.py treats a
// frame holding one as inconclusive.
void unsupported(std::string& out, const char* why) {
    out += "<unsupported:";
    out += why;
    out += ">";
}

constexpr uint32_t kMaxElements = 4096;  // arrays normalized element by element up to this length
int g_span_element = 0;                  // the element size of the span argument being formatted (0: unknown)

void format_object(Il2CppObject* obj, std::string& out, int depth = 0);

void format_value(const Il2CppType* type, const void* p, std::string& out, int depth);

int primitive_size(int kind) {
    switch (kind) {
        case IL2CPP_TYPE_BOOLEAN: case IL2CPP_TYPE_I1: case IL2CPP_TYPE_U1: return 1;
        case IL2CPP_TYPE_CHAR: case IL2CPP_TYPE_I2: case IL2CPP_TYPE_U2: return 2;
        case IL2CPP_TYPE_I4: case IL2CPP_TYPE_U4: case IL2CPP_TYPE_R4: return 4;
        case IL2CPP_TYPE_I8: case IL2CPP_TYPE_U8: case IL2CPP_TYPE_R8: return 8;
    }
    return 0;
}

// A value type whose storage is all data: numbers, bools, chars and enums, recursively, with no padding (its
// fields' sizes add up to its size) and no pointer or reference. Its raw bytes can be hashed as they are.
bool flat(Il2CppClass* k, int depth = 0) {
    if (!k || depth > 4) return false;
    if (il2cpp::il2cpp_class_is_enum(k)) return primitive_size(il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_enum_basetype(k))) > 0;
    int kind = il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_class_get_type(k));
    if (primitive_size(kind)) return true;
    if (!il2cpp::il2cpp_class_is_valuetype(k)) return false;
    uint32_t align = 0;
    int32_t size = il2cpp::il2cpp_class_value_size(k, &align), sum = 0;
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        const Il2CppType* t = il2cpp::il2cpp_field_get_type(f);
        int fk = il2cpp::il2cpp_type_get_type(t);
        if (int s = primitive_size(fk)) {
            sum += s;
            continue;
        }
        if (fk != IL2CPP_TYPE_VALUETYPE) return false;
        Il2CppClass* fc = il2cpp::il2cpp_class_from_type(t);
        if (!flat(fc, depth + 1)) return false;
        uint32_t a = 0;
        sum += il2cpp::il2cpp_class_value_size(fc, &a);
    }
    return sum == size;
}

void format_fields(Il2CppClass* klass, const uint8_t* data, std::string& out, int depth) {
    if (depth > 3) {
        unsupported(out, "nesting");
        return;
    }
    out += "{";
    void* iter = nullptr;
    int n = 0;
    const size_t header = managed::object_header_size();  // value-type field offsets count the object header
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(klass, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        if (n++) out += ",";
        format_value(il2cpp::il2cpp_field_get_type(f), data + il2cpp::il2cpp_field_get_offset(f) - header, out, depth + 1);
    }
    out += "}";
}

// A ManagedSpanWrapper: Unity 6's string and array arguments. Its length counts elements, so the bytes behind it
// are hashed only when the element size is known (from the managed wrapper's parameter, see span_sizes).
void format_span(const managed::ManagedSpanWrapper* s, std::string& out) {
    put(out, "span(%d)", s->length);
    if (s->length <= 0) return;
    if (g_span_element <= 0) {
        unsupported(out, "span element size");
        return;
    }
    size_t bytes = size_t(s->length) * size_t(g_span_element);
    if (!s->begin || !readable(s->begin, bytes)) {
        unsupported(out, "span unreadable");
        return;
    }
    put(out, "#%016llx", (unsigned long long)fnv(s->begin, bytes));
}

// p points to the value's storage.
void format_value(const Il2CppType* type, const void* p, std::string& out, int depth) {
    if (!readable(p, 1)) {
        unsupported(out, "unreadable");
        return;
    }
    if (il2cpp::il2cpp_type_is_byref(type)) {
        const void* target = *static_cast<void* const*>(p);
        if (!target) {
            out += "&null";
            return;
        }
        Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
        out += "&";
        format_value(il2cpp::il2cpp_class_get_type(k), target, out, depth + 1);
        return;
    }
    switch (il2cpp::il2cpp_type_get_type(type)) {
        case IL2CPP_TYPE_BOOLEAN: put(out, "%s", *static_cast<const uint8_t*>(p) ? "true" : "false"); return;
        case IL2CPP_TYPE_CHAR: put(out, "c%u", *static_cast<const uint16_t*>(p)); return;
        case IL2CPP_TYPE_I1: put(out, "%d", *static_cast<const int8_t*>(p)); return;
        case IL2CPP_TYPE_U1: put(out, "%u", *static_cast<const uint8_t*>(p)); return;
        case IL2CPP_TYPE_I2: put(out, "%d", *static_cast<const int16_t*>(p)); return;
        case IL2CPP_TYPE_U2: put(out, "%u", *static_cast<const uint16_t*>(p)); return;
        case IL2CPP_TYPE_I4: put(out, "%d", *static_cast<const int32_t*>(p)); return;
        case IL2CPP_TYPE_U4: put(out, "%u", *static_cast<const uint32_t*>(p)); return;
        case IL2CPP_TYPE_I8: put(out, "%lld", (long long)*static_cast<const int64_t*>(p)); return;
        case IL2CPP_TYPE_U8: put(out, "%llu", (unsigned long long)*static_cast<const uint64_t*>(p)); return;
        case IL2CPP_TYPE_R4: put(out, "%.9g", double(*static_cast<const float*>(p))); return;
        case IL2CPP_TYPE_R8: put(out, "%.17g", *static_cast<const double*>(p)); return;
        case IL2CPP_TYPE_I:
        case IL2CPP_TYPE_U: {
            // Unity 6 passes engine objects to icalls as their native pointer (_unity_self).
            intptr_t v = *static_cast<const intptr_t*>(p);
            if (!v) out += "0";
            else if (Object* o = object_from_ptr(v)) out += engine_object(o);
            else out += "p";  // a native pointer: not comparable between runs, only its being set
            return;
        }
        case IL2CPP_TYPE_PTR:
        case IL2CPP_TYPE_FNPTR: out += *static_cast<void* const*>(p) ? "p" : "0"; return;
        case IL2CPP_TYPE_STRING:
        case IL2CPP_TYPE_CLASS:
        case IL2CPP_TYPE_OBJECT:
        case IL2CPP_TYPE_SZARRAY:
        case IL2CPP_TYPE_ARRAY:
            format_object(*static_cast<Il2CppObject* const*>(p), out, depth);
            return;
        case IL2CPP_TYPE_VALUETYPE:
        case IL2CPP_TYPE_GENERICINST: {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
            if (!k) {
                unsupported(out, "type");
                return;
            }
            if (!il2cpp::il2cpp_class_is_valuetype(k)) {
                format_object(*static_cast<Il2CppObject* const*>(p), out, depth);
                return;
            }
            if (il2cpp::il2cpp_class_is_enum(k)) {
                format_value(il2cpp::il2cpp_class_enum_basetype(k), p, out, depth);
                return;
            }
            if (std::strcmp(il2cpp::il2cpp_class_get_name(k), "ManagedSpanWrapper") == 0) {
                format_span(static_cast<const managed::ManagedSpanWrapper*>(p), out);
                return;
            }
            format_fields(k, static_cast<const uint8_t*>(p), out, depth);
            return;
        }
        default: unsupported(out, "type"); return;
    }
}

// Arrays: element type, length, and a hash of the elements normalized one by one (a reference array by what
// each element prints as, a value array by its fields), or of the raw storage when the elements are flat.
void format_array(Il2CppArray* arr, Il2CppClass* k, std::string& out, int depth) {
    uint32_t n = il2cpp::il2cpp_array_length(arr);
    Il2CppClass* e = il2cpp::il2cpp_class_get_element_class(k);
    out += e ? il2cpp::il2cpp_class_get_name(e) : "?";
    put(out, "[%u]", n);
    if (!n || !e) return;
    const uint8_t* data = static_cast<const uint8_t*>(managed::array_data(arr));
    size_t stride = size_t(il2cpp::il2cpp_class_array_element_size(k));
    if (!readable(data, size_t(n) * stride)) {
        unsupported(out, "array unreadable");
        return;
    }
    if (il2cpp::il2cpp_class_is_valuetype(e) && flat(e)) {
        put(out, "#%016llx", (unsigned long long)fnv(data, size_t(n) * stride));
        return;
    }
    if (n > kMaxElements || depth > 2) {
        unsupported(out, "array too large or nested");
        return;
    }
    uint64_t h = kFnvBasis;
    std::string item;
    const Il2CppType* et = il2cpp::il2cpp_class_get_type(e);
    for (uint32_t i = 0; i < n; i++) {
        item.clear();
        if (il2cpp::il2cpp_class_is_valuetype(e))
            format_value(et, data + i * stride, item, depth + 1);
        else
            format_object(*reinterpret_cast<Il2CppObject* const*>(data + i * stride), item, depth + 1);
        item += '\n';
        h = fnv(item.data(), item.size(), h);
        if (item.find("<unsupported:") != std::string::npos) {
            unsupported(out, "array element");
            return;
        }
    }
    put(out, "#%016llx", (unsigned long long)h);
}

void format_object(Il2CppObject* obj, std::string& out, int depth) {
    if (!obj) {
        out += "null";
        return;
    }
    if (!readable(obj, sizeof(void*) * 2)) {
        unsupported(out, "bad object");
        return;
    }
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(obj);
    if (il2cpp::il2cpp_class_get_rank(k) > 0) {
        format_array(reinterpret_cast<Il2CppArray*>(obj), k, out, depth);
        return;
    }
    const char* name = il2cpp::il2cpp_class_get_name(k);
    const char* ns = il2cpp::il2cpp_class_get_namespace(k);
    if (std::strcmp(name, "String") == 0 && std::strcmp(ns, "System") == 0) {
        // The length and a hash of every character; the first 40 shown, for reading.
        auto* str = reinterpret_cast<Il2CppString*>(obj);
        int32_t len = il2cpp::il2cpp_string_length(str);
        const Il2CppChar* chars = il2cpp::il2cpp_string_chars(str);
        std::string s = managed::utf16_to_utf8(chars, len < 40 ? len : 40);
        put(out, "str(%d)#%016llx\"", len, (unsigned long long)fnv(chars, size_t(len) * sizeof(Il2CppChar)));
        for (char c : s) {
            if (c == '\n') out += "\\n";
            else if (c == '"' || c == '\\') (out += '\\') += c;
            else out += c;
        }
        out += len > 40 ? "\".." : "\"";
        return;
    }
    if (std::strcmp(name, "RuntimeType") == 0 && std::strcmp(ns, "System") == 0) {
        Il2CppClass* t = il2cpp::il2cpp_class_from_system_type(reinterpret_cast<Il2CppReflectionType*>(obj));
        out += "typeof(" + (t ? managed::class_full_name(t) : std::string("?")) + ")";
        return;
    }
    if (managed::is_subclass(k, managed::classes.object)) {
        Object* o = object_from_ptr(managed::cached_ptr(obj));
        out += name;
        if (o) put(out, "#%d", o->instance_id);
        else out += "#dead";
        return;
    }
    // Other managed objects (delegates, the game's own classes) by class: their identity isn't comparable.
    out += name;
}

// Per icall, the element size of each ManagedSpanWrapper parameter (0 when unknown, -1 for other parameters),
// from the managed method the icall serves: the same class's method named without "_Injected", whose string,
// array or span parameters stand, in order, for the icall's span parameters. A string is UTF-16 (2 bytes), an
// array T[] has T's size; anything else, or no single matching method, is unknown.
std::vector<std::vector<int>> g_span_sizes;
std::vector<bool> g_span_known;

bool is_span_wrapper(const Il2CppType* t) {
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(t);
    return k && std::strcmp(il2cpp::il2cpp_class_get_name(k), "ManagedSpanWrapper") == 0;
}

const std::vector<int>& span_sizes(size_t index) {
    if (g_span_sizes.size() <= index) {
        g_span_sizes.resize(index + 1);
        g_span_known.resize(index + 1, false);
    }
    if (g_span_known[index]) return g_span_sizes[index];
    g_span_known[index] = true;
    std::vector<int>& out = g_span_sizes[index];
    const MethodInfo* m = g_methods[index];
    uint32_t n = il2cpp::il2cpp_method_get_param_count(m);
    out.assign(n, -1);
    std::vector<uint32_t> spans;
    for (uint32_t i = 0; i < n; i++)
        if (is_span_wrapper(il2cpp::il2cpp_method_get_param(m, i))) spans.push_back(i);
    if (spans.empty()) return out;
    for (uint32_t i : spans) out[i] = 0;
    std::string name = il2cpp::il2cpp_method_get_name(m);
    const std::string suffix = "_Injected";
    if (name.size() <= suffix.size() || name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return out;
    name.resize(name.size() - suffix.size());
    std::vector<std::vector<int>> candidates;
    void* iter = nullptr;
    while (const MethodInfo* w = il2cpp::il2cpp_class_get_methods(il2cpp::il2cpp_method_get_class(m), &iter)) {
        if (name != il2cpp::il2cpp_method_get_name(w)) continue;
        std::vector<int> sizes;
        for (uint32_t i = 0, wn = il2cpp::il2cpp_method_get_param_count(w); i < wn; i++) {
            const Il2CppType* t = il2cpp::il2cpp_method_get_param(w, i);
            int kind = il2cpp::il2cpp_type_get_type(t);
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(t);
            if (kind == IL2CPP_TYPE_STRING) sizes.push_back(2);
            else if (kind == IL2CPP_TYPE_SZARRAY && k) sizes.push_back(il2cpp::il2cpp_class_array_element_size(k));
            else if (kind == IL2CPP_TYPE_GENERICINST && k && std::strstr(il2cpp::il2cpp_class_get_name(k), "Span`")) sizes.push_back(0);
        }
        if (sizes.size() == spans.size()) candidates.push_back(sizes);
    }
    if (candidates.empty()) return out;
    for (size_t c = 1; c < candidates.size(); c++)
        if (candidates[c] != candidates[0]) return out;  // overloads disagree: unknown
    for (size_t j = 0; j < spans.size(); j++) out[spans[j]] = candidates[0][j];
    return out;
}

// Win64: argument slot i is RCX, RDX, R8, R9 (or XMM0 to XMM3 for floats and doubles), then the stack.
// regs is radical_counting_entry's save area: xmm0..3 at 0..63, r9 72, r8 80, rdx 88, rcx 96, the
// return address 104, the caller's shadow space 112..143, the fifth argument at 144.
const void* gpr_slot(const uint8_t* regs, int i) {
    static const int offsets[4] = {96, 88, 80, 72};
    return regs + (i < 4 ? offsets[i] : 144 + 8 * (i - 4));
}
const void* xmm_slot(const uint8_t* regs, int i) { return i < 4 ? regs + 16 * i : gpr_slot(regs, i); }

bool fits_register(Il2CppClass* k) {
    uint32_t align = 0;
    int32_t size = il2cpp::il2cpp_class_value_size(k, &align);
    return size == 1 || size == 2 || size == 4 || size == 8;
}

void format_args(size_t index, const uint8_t* regs, std::string& out) {
    const MethodInfo* m = index < g_methods.size() ? g_methods[index] : nullptr;
    if (!m || !regs) return;
    int slot = all()[index].hidden_return_size > 0 ? 1 : 0;
    out += "(";
    if (il2cpp::il2cpp_method_is_instance(m)) {
        const void* self = gpr_slot(regs, slot++);
        Il2CppClass* owner = il2cpp::il2cpp_method_get_class(m);
        if (owner && il2cpp::il2cpp_class_is_valuetype(owner)) {
            // A struct's own method (PlayableGraph.IsValid, say): `this` points at the value, it isn't an object.
            out += "&";
            format_value(il2cpp::il2cpp_class_get_type(owner), *static_cast<void* const*>(self), out, 0);
        } else {
            format_object(*static_cast<Il2CppObject* const*>(self), out);
        }
        out += ", ";
    }
    uint32_t n = il2cpp::il2cpp_method_get_param_count(m);
    for (uint32_t i = 0; i < n; i++, slot++) {
        if (i) out += ", ";
        const Il2CppType* t = il2cpp::il2cpp_method_get_param(m, i);
        int kind = il2cpp::il2cpp_type_get_type(t);
        g_span_element = span_sizes(index)[i];
        if (il2cpp::il2cpp_type_is_byref(t)) {
            format_value(t, gpr_slot(regs, slot), out, 0);
        } else if (kind == IL2CPP_TYPE_R4 || kind == IL2CPP_TYPE_R8) {
            format_value(t, xmm_slot(regs, slot), out, 0);
        } else if (kind == IL2CPP_TYPE_VALUETYPE || kind == IL2CPP_TYPE_GENERICINST) {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(t);
            if (k && il2cpp::il2cpp_class_is_valuetype(k) && !il2cpp::il2cpp_class_is_enum(k) && !fits_register(k))
                format_value(t, *static_cast<void* const*>(gpr_slot(regs, slot)), out, 0);  // passed by reference
            else
                format_value(t, gpr_slot(regs, slot), out, 0);
        } else {
            format_value(t, gpr_slot(regs, slot), out, 0);
        }
    }
    g_span_element = 0;
    out += ")";
}

void emit(const std::string& line) {
    if (g_hash_mode) {
        g_frame_hash = fnv(line.data(), line.size(), g_frame_hash);
        g_frame_hash = fnv("\n", 1, g_frame_hash);
        g_frame_calls++;
        return;
    }
    std::fwrite(line.data(), 1, line.size(), g_trace);
    std::fputc('\n', g_trace);
}

void end_frame_line() {
    if (g_trace && g_hash_mode && g_frame >= g_from && g_frame <= g_to)
        std::fprintf(g_trace, "frame %d calls %llu hash %016llx\n", g_frame, (unsigned long long)g_frame_calls,
                     (unsigned long long)g_frame_hash);
}

}  // namespace

void trace_init() {
    const char* path = std::getenv("RADICAL_ICALL_TRACE");
    if (!path || !*path) return;
    g_trace = std::fopen(path, "wb");
    if (!g_trace) {
        RERROR("trace", "cannot write the icall trace %s", path);
        return;
    }
    std::setvbuf(g_trace, nullptr, _IOFBF, 1 << 20);
    g_main_thread = GetCurrentThreadId();
    if (const char* f = std::getenv("RADICAL_ICALL_TRACE_FRAMES")) {
        int a = 0, b = 0;
        if (std::sscanf(f, "%d-%d", &a, &b) == 2) {
            g_from = a;
            g_to = b;
        }
    }
    const char* mode = std::getenv("RADICAL_ICALL_TRACE_MODE");
    g_hash_mode = mode && std::strcmp(mode, "hash") == 0;
    g_methods = methods();
    RLOG("trace", "icall trace to %s (%s, frames %d-%d)", path, g_hash_mode ? "per-frame hashes" : "calls", g_from, g_to);
    g_frame_hash = kFnvBasis;
    if (!g_hash_mode && g_from <= -1) std::fprintf(g_trace, "frame -1\n");
}

void trace_frame(int frame) {
    if (!g_trace) return;
    end_frame_line();
    g_frame = frame;
    g_frame_hash = kFnvBasis;
    g_frame_calls = 0;
    if (!g_hash_mode && frame >= g_from && frame <= g_to) std::fprintf(g_trace, "frame %d\n", frame);
    std::fflush(g_trace);
}

void trace_close() {
    if (!g_trace) return;
    end_frame_line();
    std::fclose(g_trace);
    g_trace = nullptr;
}

void trace_call(size_t index, const void* regs) {
    if (!writing()) return;
    g_line = all()[index].name;
    format_args(index, static_cast<const uint8_t*>(regs), g_line);
    emit(g_line);
}

void trace_stub(size_t index) {
    if (!writing()) return;
    emit("STUB " + all()[index].name);
}

}  // namespace radical::icalls

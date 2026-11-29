// The icall trace: RADICAL_ICALL_TRACE=<file>, for comparing two runs of the same game on the same input
// (the shipped GameAssembly.dll against one built from recovered IL, tools/recovered/compare.py).
//
// One line per call of an icall we implement or stub, made on the main thread, in call order, under a
// "frame N" line per frame; "frame -1" holds the start-up calls (the scene's Awake and OnEnable, before the
// first frame):
//
//   UnityEngine.Graphics::Internal_DrawMesh_Injected(...)(Mesh#-212, 0, {1,0,0,0,...}, Material#-9, 0, ...)
//
// Arguments are normalized so that identical behaviour prints identical text: numbers by value (floats
// with 9 significant digits, doubles with 17), strings by content, engine objects by instance id (a
// managed wrapper through its m_CachedPtr, a Unity 6 `IntPtr _unity_self` through our object table),
// other managed objects by class, structs by their fields, arrays by element type, length and (for
// arrays of values) an FNV-1a hash of their bytes, ManagedSpanWrapper by length and a hash of that many
// bytes, other pointers as 0 or "p". Calls from other threads (the GC's finalizers, InControl's or
// Steam's workers) are left out, since their interleaving isn't deterministic.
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

void format_object(Il2CppObject* obj, std::string& out);

void format_value(const Il2CppType* type, const void* p, std::string& out, int depth);

void format_fields(Il2CppClass* klass, const uint8_t* data, std::string& out, int depth) {
    if (depth > 3) {
        out += "{..}";
        return;
    }
    out += "{";
    void* iter = nullptr;
    int n = 0;
    const size_t header = 2 * sizeof(void*);  // value-type field offsets count the object header
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(klass, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        if (n++) out += ",";
        if (n > 24) {
            out += "..";
            break;
        }
        format_value(il2cpp::il2cpp_field_get_type(f), data + il2cpp::il2cpp_field_get_offset(f) - header, out, depth + 1);
    }
    out += "}";
}

void format_span(const managed::ManagedSpanWrapper* s, std::string& out) {
    put(out, "span(%d)", s->length);
    if (s->length > 0 && s->begin && readable(s->begin, size_t(s->length)))
        put(out, "#%016llx", (unsigned long long)fnv(s->begin, size_t(s->length)));
}

// p points to the value's storage.
void format_value(const Il2CppType* type, const void* p, std::string& out, int depth) {
    if (!readable(p, 1)) {
        out += "<unreadable>";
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
            else out += "p";
            return;
        }
        case IL2CPP_TYPE_PTR:
        case IL2CPP_TYPE_FNPTR: out += *static_cast<void* const*>(p) ? "p" : "0"; return;
        case IL2CPP_TYPE_STRING:
        case IL2CPP_TYPE_CLASS:
        case IL2CPP_TYPE_OBJECT:
        case IL2CPP_TYPE_SZARRAY:
        case IL2CPP_TYPE_ARRAY:
            format_object(*static_cast<Il2CppObject* const*>(p), out);
            return;
        case IL2CPP_TYPE_VALUETYPE:
        case IL2CPP_TYPE_GENERICINST: {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(type);
            if (!k) {
                out += "?";
                return;
            }
            if (!il2cpp::il2cpp_class_is_valuetype(k)) {
                format_object(*static_cast<Il2CppObject* const*>(p), out);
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
        default: out += "?"; return;
    }
}

void format_object(Il2CppObject* obj, std::string& out) {
    if (!obj) {
        out += "null";
        return;
    }
    if (!readable(obj, sizeof(void*) * 2)) {
        out += "<bad object>";
        return;
    }
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(obj);
    if (k == il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_class_get_type(k)) && il2cpp::il2cpp_class_get_rank(k) > 0) {
        auto* arr = reinterpret_cast<Il2CppArray*>(obj);
        uint32_t n = il2cpp::il2cpp_array_length(arr);
        Il2CppClass* e = il2cpp::il2cpp_class_get_element_class(k);
        out += il2cpp::il2cpp_class_get_name(e);
        put(out, "[%u]", n);
        if (e && il2cpp::il2cpp_class_is_valuetype(e) && n) {
            size_t bytes = size_t(n) * size_t(il2cpp::il2cpp_class_array_element_size(k));
            const void* data = managed::array_data(arr);
            if (readable(data, bytes)) put(out, "#%016llx", (unsigned long long)fnv(data, bytes));
        }
        return;
    }
    const char* name = il2cpp::il2cpp_class_get_name(k);
    if (std::strcmp(name, "String") == 0 && std::strcmp(il2cpp::il2cpp_class_get_namespace(k), "System") == 0) {
        std::string s = managed::to_utf8(reinterpret_cast<Il2CppString*>(obj));
        if (s.size() > 80) s = s.substr(0, 80) + "..";
        out += '"';
        for (char c : s) {
            if (c == '\n') out += "\\n";
            else if (c == '"' || c == '\\') (out += '\\') += c;
            else out += c;
        }
        out += '"';
        return;
    }
    if (managed::is_subclass(k, managed::classes.object)) {
        Object* o = object_from_ptr(managed::cached_ptr(obj));
        out += name;
        if (o) put(out, "#%d", o->instance_id);
        else out += "#dead";
        return;
    }
    out += name;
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
        format_object(*static_cast<Il2CppObject* const*>(gpr_slot(regs, slot++)), out);
        out += ", ";
    }
    uint32_t n = il2cpp::il2cpp_method_get_param_count(m);
    for (uint32_t i = 0; i < n; i++, slot++) {
        if (i) out += ", ";
        const Il2CppType* t = il2cpp::il2cpp_method_get_param(m, i);
        int kind = il2cpp::il2cpp_type_get_type(t);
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

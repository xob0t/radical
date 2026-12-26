#include "scripting/icalls.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "core/log.h"
#include "core/object.h"
#include "scripting/abi.h"
#include "scripting/icalls_internal.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "core/mutex.h"

namespace radical::icalls {

namespace detail {
// Fixed once bind_all returns: the icalls, their implementations and MethodInfos, by index.
std::vector<Icall> g_icalls;
std::vector<void*> g_targets;  // per icall: the implementation, or null for stubs
std::vector<const MethodInfo*> g_method_infos;  // per icall
// Per icall, bumped by any thread that calls it: its call count. Atomic, so it neither tears (a 64-bit counter on
// 32-bit ARM) nor loses counts. Made in bind_all before any thunk is registered.
std::unique_ptr<std::atomic<uint64_t>[]> g_calls;
// The first-call records (Icall's first_* fields) and order counter are shared by the managed threads,
// under g_first. Only the thread whose count went from 0 writes a record, once. The stack walk and the
// log line are outside the lock.
platform::Mutex g_first;
int g_next_order = 0;
std::atomic<uint32_t> g_phase_gen{0};
}  // namespace detail
using namespace detail;

namespace {

Registration* g_registrations = nullptr;
uintptr_t g_game_base = 0, g_game_size = 0;

// The current phase lives in a ring of fixed buffers published by an atomic index, with a per-slot
// seqlock and atomic byte storage so crash and stopped-world paths can read it without locks,
// allocations, data races, or torn reads if the ring wraps while a reader is paused.
constexpr size_t kPhaseSlots = 8;
constexpr size_t kPhaseBytes = 256;
struct PhaseSlot {
    std::atomic<uint32_t> seq{0};  // even = stable, odd = write in progress
    std::atomic<char> text[kPhaseBytes];
    PhaseSlot() : PhaseSlot("") {}
    explicit PhaseSlot(const char* init) {
        size_t i = 0;
        for (; i + 1 < kPhaseBytes && init[i]; i++) text[i].store(init[i], std::memory_order_relaxed);
        for (; i < kPhaseBytes; i++) text[i].store('\0', std::memory_order_relaxed);
    }
};
PhaseSlot g_phase_slots[kPhaseSlots] = {PhaseSlot("startup")};
std::atomic<uint32_t> g_phase_active{0};
platform::Mutex g_phase_write;
std::atomic<PhaseReadHookForTest> g_phase_read_hook{nullptr};
bool g_counting_implemented = true;

bool want_counting_implemented() {
    if (const char* tr = std::getenv("RADICAL_ICALL_TRACE"); tr && *tr) return true;
    if (const char* e = std::getenv("RADICAL_ICALL_COUNT"); e && *e) {
        return std::strcmp(e, "0") != 0 && std::strcmp(e, "false") != 0 && std::strcmp(e, "off") != 0;
    }
#ifdef __vita__
    // On PS Vita, the ARM counting thunk spills all integer/VFP argument registers and runs a
    // 64-bit atomic increment on every call; bind implemented icalls directly unless requested.
    return false;
#else
    return true;
#endif
}

struct FrameCollector {
    std::string text;
    int count = 0;
};

void collect_frame(const Il2CppStackFrameInfo* info, void* user) {
    auto* fc = static_cast<FrameCollector*>(user);
    if (fc->count++ >= 12 || !info->method) return;
    fc->text += "    at " + managed::method_short_name(info->method) + "\n";
}

std::string managed_stack() {
    if (!il2cpp::il2cpp_current_thread_walk_frame_stack) return "";
    FrameCollector fc;
    il2cpp::il2cpp_current_thread_walk_frame_stack(collect_frame, &fc);
    // The walk reports outermost first; show innermost first like a .NET trace.
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos < fc.text.size()) {
        size_t end = fc.text.find('\n', pos);
        lines.push_back(fc.text.substr(pos, end - pos + 1));
        pos = end + 1;
    }
    std::string out;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) out += *it;
    return out;
}

void note_first_call(size_t index, uint64_t return_address) {
    Icall& ic = g_icalls[index];
#if defined(__arm__)
    const uintptr_t ra = static_cast<uintptr_t>(return_address) & ~uintptr_t(1);
#else
    const uintptr_t ra = static_cast<uintptr_t>(return_address);
#endif
    const bool in_game = g_game_size != 0 && ra >= g_game_base && ra < g_game_base + g_game_size;
    const uintptr_t rva = in_game ? ra - g_game_base : ra;
    std::string stack = managed_stack();
    std::string phase = current_phase();
    int order;
    {
        std::lock_guard<platform::Mutex> lock(g_first);
        order = g_next_order++;
        ic.first_order = order;
        ic.first_phase = phase;
        ic.first_caller_rva = rva;
        ic.first_caller_in_game = in_game;
        ic.first_stack = stack;
    }
    const char* tag = ic.kind == Kind::Stubbed ? "stub" : "icall";
    RLOG(tag, "#%d %s %s [%s] caller %s+0x%llx", order, ic.kind == Kind::Stubbed ? "STUB" : "impl", ic.name.c_str(),
         phase.c_str(), in_game ? "GameAssembly" : "abs", (unsigned long long)rva);
    if (!stack.empty()) RLOG(tag, "  managed stack:\n%s", stack.c_str());
}

// Counts a call of icall `index`; the first one is recorded.
void count_call(size_t index, uint64_t return_address) {
    if (g_calls[index].fetch_add(1, std::memory_order_relaxed) == 0) note_first_call(index, return_address);
}

bool is_engine_image(const char* name) { return std::strncmp(name, "UnityEngine", 11) == 0; }
// Icalls Radical offers a game port's code (docs/game-pack.md, "Engine hooks"): registrations whose names start with
// this namespace are bound in whichever image declares their class.
constexpr const char* kRadicalNamespace = "Radical";

#if defined(__arm__) || defined(__aarch64__)
#if defined(__arm__) && !defined(__ARM_PCS_VFP)
#error "Radical's ARM icall stubs follow AAPCS-VFP (-mfloat-abi=hard, the PS Vita's); softfp builds are not supported"
#endif
// A struct's scalar leaves, nested structs flattened, at their offsets in the runtime's native layout (the layout the
// generated C++ structs have). False if a field can't be placed.
bool layout_leaves(Il2CppClass* k, uint32_t base, std::vector<abi::Leaf>& out, int depth) {
    if (depth > 8) return false;
    const uint32_t object_header = uint32_t(managed::object_header_size());
    void* iter = nullptr;
    while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(k, &iter)) {
        if (il2cpp::il2cpp_field_get_flags(f) & kFieldStatic) continue;
        const Il2CppType* t = il2cpp::il2cpp_field_get_type(f);
        size_t raw = il2cpp::il2cpp_field_get_offset(f);
        if (raw < object_header) return false;
        uint32_t at = base + uint32_t(raw - object_header);
        int e = il2cpp::il2cpp_type_get_type(t);
        if (il2cpp::il2cpp_type_is_byref(t)) {
            out.push_back({at, abi::LeafKind::Other});
        } else if (e == IL2CPP_TYPE_R4) {
            out.push_back({at, abi::LeafKind::Float32});
        } else if (e == IL2CPP_TYPE_R8) {
            out.push_back({at, abi::LeafKind::Float64});
        } else if (e == IL2CPP_TYPE_VALUETYPE || e == IL2CPP_TYPE_GENERICINST) {
            Il2CppClass* fk = il2cpp::il2cpp_class_from_type(t);
            if (!fk) return false;
            if (!il2cpp::il2cpp_class_is_valuetype(fk) || il2cpp::il2cpp_class_is_enum(fk)) {
                out.push_back({at, abi::LeafKind::Other});
            } else if (!layout_leaves(fk, at, out, depth + 1)) {
                return false;
            }
        } else {
            out.push_back({at, abi::LeafKind::Other});
        }
    }
    return true;
}
#endif

// Where a stub's struct result goes (abi.h): the bytes the stub zeroes at the hidden return pointer, or 0 when the
// result comes back in registers.
int32_t hidden_return_size(const Il2CppType* ret, const std::string& name) {
    if (il2cpp::il2cpp_type_is_byref(ret)) return 0;
    int t = il2cpp::il2cpp_type_get_type(ret);
    if (t != IL2CPP_TYPE_VALUETYPE && t != IL2CPP_TYPE_GENERICINST && t != IL2CPP_TYPE_TYPEDBYREF) return 0;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(ret);
    if (!k || !il2cpp::il2cpp_class_is_valuetype(k) || il2cpp::il2cpp_class_is_enum(k)) return 0;
    uint32_t align = 0;
    int32_t size = il2cpp::il2cpp_class_value_size(k, &align);
#if defined(__arm__) || defined(__aarch64__)
    if (size <= (sizeof(void*) == 8 ? 16 : 4)) return 0;
    std::vector<abi::Leaf> leaves;
    if (!layout_leaves(k, 0, leaves, 0)) {
        // Registers is the safe guess: a stub that zeroed memory the caller didn't pass would corrupt it.
        RWARN("icalls", "%s: can't lay out its %d-byte result; its stub returns it in registers", name.c_str(), size);
        return 0;
    }
#if defined(__aarch64__)
    return abi::aapcs64_returns_in_memory(size, leaves) ? size : 0;
#else
    return abi::aapcs_vfp_returns_in_memory(size, leaves) ? size : 0;
#endif
#elif defined(_WIN32)
    return abi::win64_returns_in_memory(size) ? size : 0;
#elif defined(__x86_64__)
    return abi::sysv_x64_returns_in_memory(size) ? size : 0;
#else
    return abi::win64_returns_in_memory(size) ? size : 0;
#endif
}

bool constructs_engine_object(const MethodInfo* m, int32_t hidden_ret) {
    // With a hidden struct return pointer, the first argument register holds the return buffer, not self.
    if (hidden_ret != 0) return false;
    if (il2cpp::il2cpp_method_is_instance(m) || il2cpp::il2cpp_method_get_param_count(m) == 0) return false;
    if (!std::strstr(il2cpp::il2cpp_method_get_name(m), "Create")) return false;
    const Il2CppType* p0 = il2cpp::il2cpp_method_get_param(m, 0);
    if (il2cpp::il2cpp_type_is_byref(p0) || il2cpp::il2cpp_type_get_type(p0) != IL2CPP_TYPE_CLASS) return false;
    Il2CppClass* k = il2cpp::il2cpp_class_from_type(p0);
    return managed::is_subclass(k, managed::classes.object);
}

}  // namespace

Registration::Registration(const char* n, void* f, void* t, profile::Counter** c)
    : name(n), fn(f), timed(t), counter(c), next(g_registrations) {
    g_registrations = this;
}

void* registered_for_test(const char* name) {
    for (Registration* r = g_registrations; r; r = r->next)
        if (std::strcmp(r->name, name) == 0) return r->fn;
    return nullptr;
}

void set_game_module(uintptr_t base, uintptr_t size) {
    g_game_base = base;
    g_game_size = size;
}

uint64_t set_phase(const std::string& phase) { return set_phase(phase.data(), phase.size()); }

uint64_t set_phase(const char* phase, size_t size) {
    std::lock_guard<platform::Mutex> lock(g_phase_write);
    const uint32_t next = (g_phase_active.load(std::memory_order_relaxed) + 1) % kPhaseSlots;
    PhaseSlot& slot = g_phase_slots[next];
    const uint32_t s = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(s + 1, std::memory_order_relaxed);  // odd: write in progress
    std::atomic_thread_fence(std::memory_order_release);
    const size_t n = std::min(size, kPhaseBytes - 1);
    for (size_t i = 0; i < n; i++) slot.text[i].store(phase[i], std::memory_order_relaxed);
    slot.text[n].store('\0', std::memory_order_relaxed);
    slot.seq.store(s + 2, std::memory_order_release);  // even: stable
    g_phase_active.store(next, std::memory_order_release);
    return uint64_t(detail::g_phase_gen.fetch_add(1, std::memory_order_release) + 1u);
}

void set_phase_read_hook_for_test(PhaseReadHookForTest hook) {
    g_phase_read_hook.store(hook, std::memory_order_release);
}

void current_phase_copy(char* out, size_t size) {
    if (!out || size == 0) return;
    constexpr int kMaxAttempts = 16;
    for (int attempt = 0; attempt < kMaxAttempts; attempt++) {
        const uint32_t idx = g_phase_active.load(std::memory_order_acquire);
        const PhaseSlot& slot = g_phase_slots[idx];
        const uint32_t seq1 = slot.seq.load(std::memory_order_acquire);
        if (seq1 & 1u) continue;
        size_t i = 0;
        for (; i + 1 < size && i < kPhaseBytes; i++) {
            const char c = slot.text[i].load(std::memory_order_relaxed);
            out[i] = c;
            if (c == '\0') break;
            if (i == 7) {
                if (PhaseReadHookForTest hook = g_phase_read_hook.load(std::memory_order_acquire)) hook();
            }
        }
        out[i] = '\0';
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t seq2 = slot.seq.load(std::memory_order_relaxed);
        if (seq1 == seq2) return;
    }
    // Writer wrapped or was suspended mid-write on every attempt: never print a torn string.
    const char* fallback = "<changing>";
    size_t i = 0;
    for (; i + 1 < size && fallback[i]; i++) out[i] = fallback[i];
    out[i] = '\0';
}

std::string current_phase() {
    char buf[kPhaseBytes];
    current_phase_copy(buf, sizeof buf);
    return buf;
}

bool bind_all() {
    std::map<std::string, Registration*> by_name;
    for (Registration* r = g_registrations; r; r = r->next) {
        if (by_name.count(r->name)) RWARN("icalls", "implementation registered twice: %s", r->name);
        by_name[r->name] = r;
    }

    // Every icall of the engine images first, then the counters, then the thunks: no thunk can be called before its
    // counter exists, and nothing is registered when the thunks don't fit.
    size_t count = 0;
    const Il2CppAssembly** assemblies = il2cpp::il2cpp_domain_get_assemblies(il2cpp::il2cpp_domain_get(), &count);
    int images = 0;
    // Radical's own icalls (kRadicalNamespace): the classes the registrations name, looked up by name in the other
    // images, where a game port's code declares them (docs/game-pack.md, "Engine hooks").
    std::vector<std::pair<std::string, std::string>> radical_classes;
    for (Registration* r = g_registrations; r; r = r->next) {
        const std::string name = r->name;
        const size_t colons = name.find("::"), dot = name.rfind('.', colons);
        if (name.compare(0, std::strlen(kRadicalNamespace) + 1, std::string(kRadicalNamespace) + ".") != 0 ||
            colons == std::string::npos || dot == std::string::npos)
            continue;
        std::pair<std::string, std::string> k(name.substr(0, dot), name.substr(dot + 1, colons - dot - 1));
        if (std::find(radical_classes.begin(), radical_classes.end(), k) == radical_classes.end()) radical_classes.push_back(k);
    }
    for (size_t a = 0; a < count; a++) {
        const Il2CppImage* image = il2cpp::il2cpp_assembly_get_image(assemblies[a]);
        const char* image_name = il2cpp::il2cpp_image_get_name(image);
        std::vector<Il2CppClass*> klasses;
        if (is_engine_image(image_name)) {
            images++;
            const size_t classes = il2cpp::il2cpp_image_get_class_count(image);
            for (size_t c = 0; c < classes; c++)
                if (Il2CppClass* k = const_cast<Il2CppClass*>(il2cpp::il2cpp_image_get_class(image, c))) klasses.push_back(k);
        } else {
            for (const auto& rc : radical_classes)
                if (Il2CppClass* k = il2cpp::il2cpp_class_from_name(image, rc.first.c_str(), rc.second.c_str())) {
                    klasses.push_back(k);
                    RLOG("icalls", "%s declares %s.%s: Radical's icalls bound there", image_name, rc.first.c_str(), rc.second.c_str());
                }
        }
        for (Il2CppClass* klass : klasses) {
            void* iter = nullptr;
            while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(klass, &iter)) {
                uint32_t iflags = 0;
                il2cpp::il2cpp_method_get_flags(m, &iflags);
                if (!(iflags & kMethodImplInternalCall)) continue;
                Icall ic;
                ic.name = managed::method_full_name(m);
                ic.image = image_name;
                const Il2CppType* ret = il2cpp::il2cpp_method_get_return_type(m);
                ic.return_type = managed::type_full_name(ret);
                ic.hidden_return_size = hidden_return_size(ret, ic.name);
                ic.creates_placeholder = constructs_engine_object(m, ic.hidden_return_size);
                void* target = nullptr;
                if (il2cpp::il2cpp_resolve_icall(ic.name.c_str())) {
                    ic.kind = Kind::Libil2cpp;
                } else {
                    auto it = by_name.find(ic.name);
                    if (it == by_name.end()) it = by_name.find(managed::method_short_name(m));
                    if (it != by_name.end()) {
                        ic.kind = Kind::Implemented;
                        Registration* r = it->second;
                        target = r->fn;
                        if (profile::enabled() && profile::icalls_timed() && r->timed && r->counter) {
                            if (!*r->counter) *r->counter = profile::counter(r->name);
                            target = r->timed;
                        }
                        r->used = true;
                    } else {
                        ic.kind = Kind::Stubbed;
                    }
                }
                g_icalls.push_back(ic);
                g_targets.push_back(target);
                g_method_infos.push_back(m);
            }
        }
    }

    int impl = 0, stub = 0, lib = 0, hidden = 0, creators = 0;
    for (const Icall& ic : g_icalls) {
        if (ic.kind == Kind::Stubbed && ic.hidden_return_size) hidden++;
        if (ic.kind == Kind::Stubbed && ic.creates_placeholder) creators++;
        if (ic.kind == Kind::Implemented) impl++;
        else if (ic.kind == Kind::Stubbed) stub++;
        else lib++;
    }
    RLOG("icalls", "%d engine icalls in %d UnityEngine* images: %d implemented, %d stubbed, %d already in libil2cpp",
         int(g_icalls.size()), images, impl, stub, lib);
    RLOG("icalls", "stubs returning a struct through a hidden pointer: %d; object-constructor stubs: %d", hidden, creators);

    // A thunk carries its icall's index, which must be inside its table (stubs_arm.S has one fixed table per kind).
    if (!abi::thunks_fit(g_icalls.size(), thunk_capacity())) {
        RERROR("icalls", "%d engine icalls, but the thunk tables hold %d: none bound (raise RADICAL_ARM_THUNKS in "
               "stubs_arm.S and kThunks in stubs_arm.cpp)", int(g_icalls.size()), int(thunk_capacity()));
        return false;
    }
    g_calls.reset(new std::atomic<uint64_t>[g_icalls.size()]);
    for (size_t i = 0; i < g_icalls.size(); i++) g_calls[i].store(0, std::memory_order_relaxed);
    g_counting_implemented = want_counting_implemented();
    RLOG("icalls", "implemented icalls: %s",
         g_counting_implemented ? "counting thunks" : "direct (set RADICAL_ICALL_COUNT=1 to count)");
    for (size_t index = 0; index < g_icalls.size(); index++) {
        const Icall& ic = g_icalls[index];
        if (ic.kind == Kind::Libil2cpp) continue;
        void* thunk = nullptr;
        if (ic.kind == Kind::Implemented) {
            thunk = g_counting_implemented ? make_counting_thunk(index, g_targets[index]) : g_targets[index];
        } else {
            thunk = make_stub_thunk(index);
        }
        if (!thunk) {
            RERROR("icalls", "no thunk for icall %d (%s): binding failed", int(index), ic.name.c_str());
            return false;
        }
        il2cpp::il2cpp_add_internal_call(ic.name.c_str(), reinterpret_cast<Il2CppMethodPointer>(thunk));
    }
    for (Registration* r = g_registrations; r; r = r->next) {
        if (r->used) continue;
        if (std::strncmp(r->name, kRadicalNamespace, std::strlen(kRadicalNamespace)) == 0 &&
            r->name[std::strlen(kRadicalNamespace)] == '.')
            RLOG("icalls", "not declared by the game's code: %s", r->name);  // a hook the port doesn't use
        else
            RWARN("icalls", "implementation matches no metadata method: %s", r->name);
    }
    return !g_icalls.empty();
}

bool dump_names(const char* path) {
    std::vector<std::string> names;
    for (const Icall& ic : g_icalls) names.push_back(ic.name);
    std::sort(names.begin(), names.end());
    std::FILE* f = std::fopen(path, "wb");
    if (!f) {
        RERROR("icalls", "cannot write %s", path);
        return false;
    }
    for (const std::string& n : names) std::fprintf(f, "%s\n", n.c_str());
    std::fclose(f);
    RLOG("icalls", "wrote %d icall names to %s", int(names.size()), path);
    return true;
}

const std::vector<Icall>& all() { return g_icalls; }
bool counting_implemented() { return g_counting_implemented; }
void* implementation(size_t index) {
    // Pair with dn2cpp_radical_resolve_icall_slot's release store after a relaxed slot load
    // (C++17 [atomics.fences]/2) so early workers see g_targets published by bind_all().
    std::atomic_thread_fence(std::memory_order_acquire);
    return index < g_targets.size() ? g_targets[index] : nullptr;
}
std::vector<const MethodInfo*> methods() { return g_method_infos; }

std::vector<Icall> called_in_order() {
    std::vector<Icall> out;
    {
        std::lock_guard<platform::Mutex> lock(g_first);
        for (size_t i = 0; i < g_icalls.size(); i++) {
            if (g_icalls[i].first_order < 0) continue;
            out.push_back(g_icalls[i]);
            out.back().calls = g_calls[i].load(std::memory_order_relaxed);
        }
    }
    std::sort(out.begin(), out.end(), [](const Icall& a, const Icall& b) { return a.first_order < b.first_order; });
    return out;
}

}  // namespace radical::icalls


extern "C" uint64_t radical_stub_called(uint64_t index, uint64_t rcx, uint64_t return_address) {
    // Pair with dn2cpp_radical_resolve_icall_slot's release store after a relaxed slot load
    // (C++17 [atomics.fences]/2) so early workers see g_icalls/g_calls published by bind_all().
    std::atomic_thread_fence(std::memory_order_acquire);
    const radical::icalls::Icall& ic = radical::icalls::g_icalls[index];
    radical::icalls::count_call(index, return_address);
    radical::icalls::trace_stub(index);
    if (ic.creates_placeholder && ic.hidden_return_size == 0 && rcx) {
        auto* self = reinterpret_cast<Il2CppObject*>(rcx);
        if (!radical::managed::cached_ptr(self)) {
            auto* native = new radical::Placeholder();
            radical::managed::bind_wrapper(native, self);
            native->name = "";
        }
        return ic.return_type == "System.Boolean" ? 1 : 0;
    }
    if (ic.hidden_return_size > 0 && rcx) {
        std::memset(reinterpret_cast<void*>(rcx), 0, ic.hidden_return_size);
        return rcx;
    }
    return 0;
}

extern "C" void radical_icall_entered(uint64_t index, uint64_t return_address, const void* regs) {
    // Pair with dn2cpp_radical_resolve_icall_slot's release store after a relaxed slot load
    // (C++17 [atomics.fences]/2) so early workers see g_icalls/g_calls published by bind_all().
    std::atomic_thread_fence(std::memory_order_acquire);
    radical::icalls::count_call(index, return_address);
    radical::icalls::trace_call(index, regs);
}

// Engine icalls: our implementations, and a logging stub for every other one.
//
// An implementation is registered statically with RADICAL_ICALL, by its full IL2CPP name
// (Cecil style, as GameAssembly spells it):
//
//   RADICAL_ICALL("UnityEngine.Screen::get_width()", int32_t, screen_get_width, ()) {
//       return 960;
//   }
//
// bind_all() walks every method of every class in the UnityEngine* images, and for each
// internal call registers our implementation or a stub with il2cpp_add_internal_call. Both
// go through a small thunk that counts calls, so the report sees implemented icalls too.
//
// With RADICAL_PROFILE=1 (core/profile.h), an implementation is bound through Timed<&fn>::call
// instead: the same signature, so the same calling convention, timing the call under the icall's
// name. Without it, the implementation is bound directly and nothing is timed.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "core/profile.h"

struct MethodInfo;

namespace radical::icalls {

struct Registration {
    Registration(const char* name, void* fn, void* timed = nullptr, profile::Counter** counter = nullptr);
    const char* name;
    void* fn;
    void* timed;                 // fn timed under `*counter` (bound with the profile on)
    profile::Counter** counter;  // set by bind_all when it binds `timed`
    Registration* next;
    bool used = false;
};

// TEST-ONLY: the implementation registered under an icall's full name, or null; for unit tests that call an icall
// without a managed runtime.
void* registered_for_test(const char* name);

// An implementation timed: the same parameters and result, so the same calling convention.
template <auto F> struct Timed;
template <class R, class... A, R (*F)(A...)> struct Timed<F> {
    static inline profile::Counter* counter = nullptr;
    static R call(A... a) {
        // Pair with dn2cpp_radical_resolve_icall_slot's release store after a relaxed slot load
        // (C++17 [atomics.fences]/2) so an early worker sees `counter` published by bind_all().
        std::atomic_thread_fence(std::memory_order_acquire);
        profile::Scope s(counter);
        return F(a...);
    }
};

#define RADICAL_ICALL(icall_name, ret, fn, params)                                                                 \
    static ret fn params;                                                                                          \
    static ::radical::icalls::Registration fn##_registration(icall_name, reinterpret_cast<void*>(&fn),             \
                                                             reinterpret_cast<void*>(&::radical::icalls::Timed<&fn>::call), \
                                                             &::radical::icalls::Timed<&fn>::counter);              \
    static ret fn params

enum class Kind { Implemented, Stubbed, Libil2cpp };

struct Icall {
    std::string name;    // full name with parameters
    std::string image;
    Kind kind = Kind::Stubbed;
    // Stubs: bytes of the struct the stub must zero and return through the hidden return pointer
    // (Win64: in RCX; SysV x86-64: in RDI; 32-bit ARM: in r0), 0 when the result comes back in registers.
    int32_t hidden_return_size = 0;
    std::string return_type;
    // Stubs of engine-object constructors (static, "Create" in the name, first parameter the
    // managed UnityEngine.Object being constructed): the stub also gives that object a
    // Placeholder native object, so it is not null to managed code afterwards, and returns
    // true if the icall returns bool.
    bool creates_placeholder = false;
    // Filled at run time, under the binder's lock; read them through called_in_order(), which copies them. calls is
    // set only in those copies (the live counts are atomics of the binder's own).
    uint64_t calls = 0;
    int first_order = -1;  // position in first-call order, -1 if never called
    std::string first_phase;
    uintptr_t first_caller_rva = 0;
    bool first_caller_in_game = false;  // true: offset from game module base; false: absolute address
    std::string first_stack;  // managed frames at the first call, innermost first
};

// Where GameAssembly.dll is mapped, for caller RVAs.
void set_game_module(uintptr_t base, uintptr_t size);

// Registers everything. Call after il2cpp_init. Returns false if no engine icalls were found.
bool bind_all();
// True if implemented icalls are wrapped in counting thunks (for icall-report.txt / RADICAL_ICALL_TRACE);
// false when bound directly to their C++ implementation (default on PS Vita unless RADICAL_ICALL_COUNT=1).
bool counting_implemented();
// Writes every generated icall name, one per line, sorted.
bool dump_names(const char* path);

const std::vector<Icall>& all();
// Per icall (same index as all()): the implementation its counting thunk forwards to, null for stubs.
void* implementation(size_t index);
// Per icall (same index as all()): its MethodInfo.
std::vector<const MethodInfo*> methods();
// The icalls called so far, in the order of their first call: copies, taken under the binder's lock, with their
// call counts.
std::vector<Icall> called_in_order();

// What the player is doing right now ("UnityMain.Awake", "frame 3 Update", ...); recorded with
// first calls and exceptions.
// Any thread may set and read it; current_phase_copy is lock-free and allocation-free (safe in crash
// and stopped-world paths).
uint64_t set_phase(const std::string& phase);
// The same without a std::string (hot paths: phase text formatted into a stack buffer).
uint64_t set_phase(const char* phase, size_t size);
// Monotonically incremented on every set_phase(), so loops can skip restoring the phase when unchanged.
// Uses a 32-bit relaxed atomic so 32-bit ARM hot loops compile to a single ldr without barriers or 64-bit ldrexd.
namespace detail {
extern std::atomic<uint32_t> g_phase_gen;
}
inline uint64_t phase_generation() { return detail::g_phase_gen.load(std::memory_order_relaxed); }
std::string current_phase();
void current_phase_copy(char* out, size_t size);
// Allocation-free RAII guard that captures the current phase on the stack and restores it on scope exit.
class PhaseScope {
public:
    PhaseScope() {
        current_phase_copy(saved_, sizeof saved_);
        saved_len_ = std::strlen(saved_);
    }
    explicit PhaseScope(const std::string& next) : PhaseScope() { set_phase(next.data(), next.size()); }
    PhaseScope(const char* next, size_t len) : PhaseScope() { set_phase(next, len); }
    ~PhaseScope() { set_phase(saved_, saved_len_); }
    PhaseScope(const PhaseScope&) = delete;
    PhaseScope& operator=(const PhaseScope&) = delete;

private:
    char saved_[256];
    size_t saved_len_ = 0;
};
// TEST-ONLY: called mid-copy inside current_phase_copy() to test ring wraparound under a paused reader.
using PhaseReadHookForTest = void (*)();
void set_phase_read_hook_for_test(PhaseReadHookForTest hook);

// The icall trace (trace.cpp, RADICAL_ICALL_TRACE): opened after bind_all, a line per frame start, closed
// before the process ends.
void trace_init();
void trace_frame(int frame);
void trace_close();
void trace_call(size_t index, const void* regs);
void trace_stub(size_t index);

}  // namespace radical::icalls

// Entry points of the icall thunks (stubs_win64.cpp, stubs_sysv_x64.cpp, stubs_arm.S).
extern "C" uint64_t radical_stub_called(uint64_t index, uint64_t rcx, uint64_t return_address);
// regs: the counting thunk's save area (argument registers and the caller's stack), for the trace.
extern "C" void radical_icall_entered(uint64_t index, uint64_t return_address, const void* regs);

namespace radical::icalls {
// Builds the executable thunks (stubs_win64.cpp, stubs_sysv_x64.cpp, stubs_arm.cpp).
// Null when no thunk can be made (bind_all then fails).
void* make_stub_thunk(size_t index);
void* make_counting_thunk(size_t index, void* target);
// How many icalls the thunks can carry: the ARM tables' fixed size; x86-64 hosts make them as needed.
size_t thunk_capacity();
}  // namespace radical::icalls

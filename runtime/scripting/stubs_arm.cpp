// Icall thunks for 32-bit ARM (the PS Vita), the counterpart of stubs_win64.cpp.
//
// The Vita gives homebrew no writable executable memory by default, so the thunks are not generated at run time:
// stubs_arm.S holds two fixed tables of 8192 thunks each, and thunk i carries index i in r12 into a common entry.
// So stubs count their calls and say which icall was reached, and implemented icalls are counted, as on Win64. An
// icall index beyond the tables falls back to one shared stub that can't say which icall it is, or to the
// implementation itself (uncounted); bind_all's count makes that visible in the log.
//
// The icall trace (trace.cpp) reads Win64 argument registers, so there is no trace here: its entry points are no-ops.
#include <atomic>
#include <cstdint>

#include "core/log.h"
#include "scripting/icalls.h"

extern "C" {
// stubs_arm.S
extern const uint8_t radical_arm_stub_thunks[];
extern const uint8_t radical_arm_counting_thunks[];

uint32_t radical_arm_stub_called(uint32_t index, uint32_t r0, uint32_t return_address) {
    return static_cast<uint32_t>(radical_stub_called(index, r0, return_address));
}

void* radical_arm_icall_entered(uint32_t index, uint32_t return_address, const void* regs) {
    radical_icall_entered(index, return_address, regs);
    return radical::icalls::implementation(index);
}
}

namespace radical::icalls {

namespace {

constexpr size_t kThunks = 8192;  // RADICAL_ARM_THUNKS in stubs_arm.S
constexpr size_t kThunkBytes = 8;
std::atomic<bool> g_overflow_logged{false};

uintptr_t overflow_stub() {
    if (!g_overflow_logged.exchange(true))
        RWARN("icall", "an unimplemented icall beyond the %u ARM thunks was called (this one can't say which)",
              unsigned(kThunks));
    return 0;
}

void note_overflow(size_t index) {
    static bool logged = false;
    if (!logged) RWARN("icalls", "icall %u and later have no ARM thunk (%u per table): stubs share one, "
                       "implementations aren't counted", unsigned(index), unsigned(kThunks));
    logged = true;
}

}  // namespace

void* make_stub_thunk(size_t index) {
    if (index >= kThunks) {
        note_overflow(index);
        return reinterpret_cast<void*>(&overflow_stub);
    }
    return const_cast<uint8_t*>(radical_arm_stub_thunks + index * kThunkBytes);
}

void* make_counting_thunk(size_t index, void* target) {
    if (index >= kThunks) {
        note_overflow(index);
        return target;
    }
    return const_cast<uint8_t*>(radical_arm_counting_thunks + index * kThunkBytes);
}

void trace_init() {}
void trace_frame(int) {}
void trace_close() {}
void trace_call(size_t, const void*) {}
void trace_stub(size_t) {}

}  // namespace radical::icalls

// Icall thunks for 32-bit ARM (the PS Vita), the counterpart of stubs_win64.cpp.
//
// The Vita gives homebrew no writable executable memory by default, so the thunks are not generated at run time:
// stubs_arm.S holds two fixed tables of 16384 thunks each, and thunk i carries index i in r12 into a common entry.
// So stubs count their calls and say which icall was reached, and implemented icalls are counted, as on Win64. An
// icall index beyond the tables gets no thunk: bind_all checks thunk_capacity() first and binds nothing when the icalls
// don't fit, rather than letting stubs share one that can't say which icall it is.
//
// The thunks and the stub's result zeroing follow AAPCS with VFP arguments (-mfloat-abi=hard), the Vita's; a softfp
// build is refused below.
//
// The icall trace (trace.cpp) reads Win64 argument registers, so there is no trace here: its entry points are no-ops.
#include <cstdint>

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

#if !defined(__ARM_PCS_VFP)
#error "stubs_arm: AAPCS-VFP (-mfloat-abi=hard) only; the stub entry zeroes d0-d3 for float results"
#endif

namespace radical::icalls {

namespace {

constexpr size_t kThunks = 16384;  // RADICAL_ARM_THUNKS in stubs_arm.S
constexpr size_t kThunkBytes = 8;

}  // namespace

size_t thunk_capacity() { return kThunks; }

void* make_stub_thunk(size_t index) {
    if (index >= kThunks) return nullptr;
    return const_cast<uint8_t*>(radical_arm_stub_thunks + index * kThunkBytes);
}

void* make_counting_thunk(size_t index, void* target) {
    if (index >= kThunks) return nullptr;
    return const_cast<uint8_t*>(radical_arm_counting_thunks + index * kThunkBytes);
}

void trace_init() {}
void trace_frame(int) {}
void trace_close() {}
void trace_call(size_t, const void*) {}
void trace_stub(size_t) {}

}  // namespace radical::icalls

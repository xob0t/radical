// The table entries in thunks_aarch64.S are executable from the start. No JIT mappings required.
#include "scripting/icalls.h"
#include <atomic>

extern "C" {
extern const uint8_t radical_a64_stubs[], radical_a64_counters[];

uint64_t radical_a64_stub(size_t index, uint64_t self, uint64_t caller, uint64_t indirect) {
    std::atomic_thread_fence(std::memory_order_acquire);
    return radical_stub_called(index, radical::icalls::all()[index].hidden_return_size ? indirect : self, caller);
}

void* radical_a64_count(size_t index, uint64_t caller) {
    radical_icall_entered(index, caller, nullptr);
    return radical::icalls::implementation(index);
}
}

namespace radical::icalls {
size_t thunk_capacity() { return 16384; }
void* make_stub_thunk(size_t index) {
    return index < thunk_capacity() ? const_cast<uint8_t*>(radical_a64_stubs + index * 8) : nullptr;
}
void* make_counting_thunk(size_t index, void*) {
    return index < thunk_capacity() ? const_cast<uint8_t*>(radical_a64_counters + index * 8) : nullptr;
}
void trace_init() {}
void trace_frame(int) {}
void trace_close() {}
void trace_call(size_t, const void*) {}
void trace_stub(size_t) {}
}  // namespace radical::icalls

// Icall thunks where there are no generated ones yet (every target but Win64, which has
// stubs_win64.cpp). Implemented icalls are registered as they are, so their calls aren't
// counted; stubs share one function that returns zero and logs the first call. ARM thunks that
// carry the icall's index, as the Win64 ones do, come with the Vita's managed code.
#include <atomic>

#include "core/log.h"
#include "scripting/icalls.h"

namespace radical::icalls {

namespace {

std::atomic<bool> g_logged{false};

extern "C" uintptr_t radical_generic_stub() {
    if (!g_logged.exchange(true)) RWARN("icall", "an unimplemented icall was called (this target's stubs don't say which)");
    return 0;
}

}  // namespace

void* make_stub_thunk(size_t) { return reinterpret_cast<void*>(&radical_generic_stub); }

void* make_counting_thunk(size_t, void* target) { return target; }

// The icall trace (trace.cpp) reads Win64 argument registers from the thunks; these thunks have
// none, so there is no trace here.
void trace_init() {}
void trace_frame(int) {}
void trace_close() {}
void trace_call(size_t, const void*) {}
void trace_stub(size_t) {}

}  // namespace radical::icalls

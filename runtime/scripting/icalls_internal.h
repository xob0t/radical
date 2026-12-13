// The icall table's storage (scripting/icalls.cpp), for the test-only seams in tests/common/test_seams.cpp. Nothing
// else in the engine includes it.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "scripting/icalls.h"
#include "core/mutex.h"

namespace radical::icalls::detail {

extern std::vector<Icall> g_icalls;
extern std::vector<void*> g_targets;
extern std::vector<const MethodInfo*> g_method_infos;
extern std::unique_ptr<std::atomic<uint64_t>[]> g_calls;
extern platform::Mutex g_first;
extern int g_next_order;

}  // namespace radical::icalls::detail

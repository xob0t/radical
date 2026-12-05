// Hooks only the test-only seams in tests/common/test_seams.cpp set (they are linked into test executables, never
// into radical). Unset, a hook costs one null check per call, not per script.
#pragma once

#include <cstdint>

namespace radical::player::detail {

// Called with each script's instance id and the message as send_hierarchy_message delivers it to that script (before
// the managed method lookup, so also for scripts without a managed class).
using HierarchyMessageObserver = void (*)(int32_t behaviour_id, const char* message);
extern HierarchyMessageObserver g_hierarchy_observer;

}  // namespace radical::player::detail

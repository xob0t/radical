// TEST-ONLY seams into the engine (tests/common/test_seams.cpp). They are linked into test executables only, never
// into radical; the hooks they set live in the engine's detail namespaces (player/player_test_hooks.h,
// scripting/icalls_internal.h).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace radical::test_seams {

// Called with each script's instance id and the message as player::send_hierarchy_message delivers it to that script
// (before the managed method lookup, so also for scripts without a managed class); null turns it off.
void set_hierarchy_message_observer(void (*observer)(int32_t behaviour_id, const char* message));

// Replaces the bound icall table with logging stubs of these names (Kind::Stubbed, no MethodInfo), as bind_all binds
// icalls Radical doesn't implement; radical_stub_called(i, ...) then runs the stub path for names[i].
void set_stub_icalls(const std::vector<std::string>& names);

}  // namespace radical::test_seams

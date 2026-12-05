// TEST-ONLY seams (test_seams.h), linked into test executables only (CMakeLists.txt).
#include "test_seams.h"

#include "player/player_test_hooks.h"
#include "scripting/icalls_internal.h"

namespace radical::test_seams {

void set_hierarchy_message_observer(void (*observer)(int32_t behaviour_id, const char* message)) {
    player::detail::g_hierarchy_observer = observer;
}

void set_stub_icalls(const std::vector<std::string>& names) {
    using namespace icalls::detail;
    std::lock_guard<std::mutex> lock(g_first);
    g_icalls.clear();
    for (const std::string& n : names) {
        icalls::Icall ic;
        ic.name = n;
        ic.image = "UnityEngine.CoreModule.dll";
        ic.kind = icalls::Kind::Stubbed;
        g_icalls.push_back(ic);
    }
    g_targets.assign(g_icalls.size(), nullptr);
    g_method_infos.assign(g_icalls.size(), nullptr);
    g_calls.reset(new std::atomic<uint64_t>[g_icalls.size()]);
    for (size_t i = 0; i < g_icalls.size(); i++) g_calls[i].store(0, std::memory_order_relaxed);
    g_next_order = 0;
}

}  // namespace radical::test_seams

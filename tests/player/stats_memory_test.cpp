// Regression test for runtime/player/stats.cpp C-heap memory reporting & formatting:
// - end of run classes line formats block counts cleanly as numeric `<N> blks)` (never literal `zu blks`
//   on platforms whose std::snprintf lacks C99 `%zu`, such as PS Vita newlib);
// - end of run tables line reports `dn2cpp_bridge` C-heap accounting both when the optional
//   il2cpp::radical_dn2cpp_bridge_memory_stats hook is absent (shipped IL2CPP -> 0.00 MiB) and
//   when present (exact MiB + counts + accounted_mib inclusion);
// - scene_load_log_line formats numeric GameObject and script counts cleanly (never `zu`).
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "core/log.h"
#include "core/object.h"
#include "player/player.h"
#include "player/stats.h"
#include "scripting/il2cpp_api.h"
#include "test_runner.h"

namespace {

using namespace radical;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

std::string read_file_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void mock_bridge_stats(RadicalDn2CppBridgeMemoryStats* out) {
    if (!out) return;
    out->static_classes_bytes = 2 * 1024 * 1024;
    out->static_tables_bytes = 1 * 1024 * 1024;
    out->lazy_members_bytes = 512 * 1024;
    out->dynamic_meta_bytes = 256 * 1024;
    out->icalls_bytes = 256 * 1024;
    out->total_bytes = 4 * 1024 * 1024;
    out->total_blocks = 1234;
    out->static_class_count = 60000;
    out->dynamic_class_count = 150;
    out->loaded_field_classes = 320;
    out->loaded_method_classes = 410;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. scene_load_log_line formatting (no %zu).
    const std::string load_line = player::scene_load_log_line(2, "MainScene", 0, 7, 42, 19, 100);
    expect(load_line.find("(42 GameObjects, 19 scripts)") != std::string::npos,
           "scene_load_log_line formats numeric GameObject and script counts");
    expect(load_line.find("zu") == std::string::npos, "scene_load_log_line has no literal 'zu'");

    // Create a couple of live objects so `end of run classes:` is non-empty and exercises block formatting.
    auto* go1 = player::create_game_object("StatsProbeA");
    auto* go2 = player::create_game_object("StatsProbeB");
    (void)go1;
    (void)go2;

    const auto prev_hook = il2cpp::radical_dn2cpp_bridge_memory_stats;
    const std::filesystem::path log1 = std::filesystem::current_path() / "stats_memory_no_hook.log";
    const std::filesystem::path log2 = std::filesystem::current_path() / "stats_memory_with_hook.log";
    std::error_code ec;
    std::filesystem::remove(log1, ec);
    std::filesystem::remove(log2, ec);

    // 2. Without dn2cpp bridge hook (shipped Unity IL2CPP GameAssembly.dll): reports 0.00 MiB cleanly.
    il2cpp::radical_dn2cpp_bridge_memory_stats = nullptr;
    log_open(log1.string().c_str());
    player::stats::run_end();
    log_close();
    const std::string text1 = read_file_text(log1);
    expect(text1.find("end of run classes:") != std::string::npos, "log1 has end of run classes line");
    expect(text1.find("zu blks") == std::string::npos, "log1 has no literal 'zu blks'");
    expect(text1.find(" blks)") != std::string::npos, "log1 has numeric block count");
    expect(text1.find("dn2cpp_bridge 0.00 MiB") != std::string::npos,
           "log1 gracefully reports dn2cpp_bridge 0.00 MiB when hook is absent");

    // 3. With dn2cpp bridge hook installed: reports exact breakdown and counts.
    il2cpp::radical_dn2cpp_bridge_memory_stats = &mock_bridge_stats;
    log_open(log2.string().c_str());
    player::stats::run_end();
    log_close();
    il2cpp::radical_dn2cpp_bridge_memory_stats = prev_hook;

    const std::string text2 = read_file_text(log2);
    expect(text2.find("dn2cpp_bridge 4.00 MiB (classes 2.00/60000+150, tables 1.00, members 0.50/320+410, dyn 0.25, "
                      "icalls 0.25, 1234 blks)") != std::string::npos,
           "log2 reports full dn2cpp_bridge breakdown with exact MiB, class counts, and block count");
    expect(text2.find("zu blks") == std::string::npos, "log2 has no literal 'zu blks'");

    std::filesystem::remove(log1, ec);
    std::filesystem::remove(log2, ec);
    return g_failures ? 1 : 0;
}

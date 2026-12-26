// libnx homebrew host. The executable and generated managed code are linked together.
// Game data and schema files live on the SD card alongside the NRO.
#include <switch.h>
#include <unistd.h>
#include <climits>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "assets/assets.h"
#include "core/log.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

void* radical_il2cpp_static_resolve(const char* name, void*);

namespace {
using namespace radical;
constexpr char root[] = "/switch/" RADICAL_SWITCH_ID;

struct Run {
    int frames = 0;
    int result = 1;
};

int play(int frames) {
    const std::string base = root;
    const auto data = base + "/Data";
    const auto out = base + "/run";
    const auto save = frames ? out + "/sandbox" : base + "/save";
    const auto exe = base + "/radical.nro";
    if (!platform::make_dir(save) || !platform::make_dir(save + "/temp")) {
        RERROR("switch", "Cannot create save directory %s", save.c_str());
        return 1;
    }
    RLOG("switch", "data %s, frames %d", data.c_str(), frames);
    if (!assets::open(data, base + "/schemas")) return 1;
    if (!il2cpp::load(radical_il2cpp_static_resolve, nullptr)) return 1;

    il2cpp::il2cpp_set_data_dir(data.c_str());
    il2cpp::il2cpp_set_config_dir((data + "/etc").c_str());
    const char* args[] = {exe.c_str()};
    il2cpp::il2cpp_set_commandline_arguments(1, args, nullptr);
    icalls::set_phase("il2cpp_init");
    if (!il2cpp::il2cpp_init("IL2CPP Root Domain")) {
        RERROR("switch", "dn2cpp initialization failed");
        return 1;
    }
    il2cpp::il2cpp_set_config(exe.c_str());
    if (!managed::init() || !icalls::bind_all()) return 1;

    auto& state = player::state;
    state.data_path = data;
    state.persistent_data_path = save;
    state.prefs_path = save + "/PlayerPrefs.txt";
    state.temporary_cache_path = save + "/temp";
    state.streaming_assets_path = data + "/StreamingAssets";
    state.screen_width = 1280;
    state.screen_height = 720;
    gfx::set_window_size(state.screen_width, state.screen_height);

    player::engine_managed_init();
    player::Options opt;
    opt.frames = frames;
    opt.game_dir = base;
    opt.data_dir = data;
    opt.work_dir = out;
    opt.sandbox_dir = save;
    opt.report_path = out + "/icall-report.txt";
    opt.record_frames = frames > 0;
    return player::run(opt);
}

void run_game(void* arg) {
    auto& run = *static_cast<Run*>(arg);
    run.result = play(run.frames);
}

// Homebrew loaders can pass arguments. Emulators can supply the same flag in run.txt.
bool parse_run(int argc, char** argv, Run& run) {
    char flag[32] = {}, value[32] = {}, option[32] = {}, list[256] = {}, extra;
    const char* count;
    const char* shots = nullptr;
    if (argc > 1) {
        if ((argc != 3 && argc != 5) || std::strcmp(argv[1], "--frames")) return false;
        count = argv[2];
        if (argc == 5) {
            if (std::strcmp(argv[3], "--shot")) return false;
            shots = argv[4];
        }
    } else {
        FILE* f = std::fopen("run.txt", "r");
        if (!f) return errno == ENOENT;
        int n = std::fscanf(f, "%31s %31s %31s %255s %c", flag, value, option, list, &extra);
        std::fclose(f);
        if ((n != 2 && n != 4) || std::strcmp(flag, "--frames")) return false;
        count = value;
        if (n == 4) {
            if (std::strcmp(option, "--shot")) return false;
            shots = list;
        }
    }
    if (shots) {
        if (!*shots || *shots == ',' || shots[std::strlen(shots) - 1] == ',' ||
            std::strstr(shots, ",,") || shots[std::strspn(shots, "0123456789,")]) return false;
        setenv("RADICAL_RENDER_SHOT", shots, 1);
        setenv("RADICAL_RENDER_PROBE_DIR", "run/render", 1);
    }
    if (access("input.txt", R_OK) == 0) setenv("RADICAL_INPUT_SCRIPT", "input.txt", 1);
    char* end;
    long frames = std::strtol(count, &end, 10);
    if (*end || frames < 1 || frames > INT_MAX) return false;
    run.frames = int(frames);
    setenv("RADICAL_WINDOW", "hidden", 1);
    setenv("RADICAL_AUDIO", "null", 1);
    setenv("RADICAL_FIXED_DT", "60", 1);
    setenv("RADICAL_LOG_SYNC", "1", 1);
    return true;
}
}  // namespace

int main(int argc, char** argv) {
    using namespace radical;
    if (chdir("sdmc:/switch/" RADICAL_SWITCH_ID) != 0 || !platform::make_dir("run")) return 1;
    setenv("DXVK_LOG_PATH", "run", 1);
    Run run;
    const bool valid = parse_run(argc, argv, run);
    log_open("run/radical.log");
    if (!valid) {
        RERROR("switch", "Expected --frames N [--shot F,...]");
    } else {
        // The loader's stack is small. Keep managed initialization and the player on one thread.
        Thread thread;
        Result rc = threadCreate(&thread, run_game, &run, nullptr, 8 << 20, 0x2c, -2);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&thread);
            if (R_SUCCEEDED(rc)) rc = threadWaitForExit(&thread);
            threadClose(&thread);
        }
        if (R_FAILED(rc)) RERROR("switch", "Game thread failed (0x%x)", unsigned(rc));
    }
    RLOG("switch", "RESULT exit %d", run.result);
    // Skip static destructors while process-lifetime DXVK and managed workers
    // may still use their globals. Keep libnx's normal return to the loader.
    std::_Exit(log_close() ? run.result : 1);
}

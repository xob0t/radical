// radical_vita_game: a Unity IL2CPP game's own code, built from its IL for 32-bit ARM, under Radical's engine on the
// PS Vita. The counterpart of hosts/pc/main.cpp: libil2cpp is linked in (il2cpp-vita), the IL2CPP API is bound
// statically (il2cpp_static.cpp), icalls go through the ARM thunks (runtime/scripting/stubs_arm.*), and the player
// loop is the PC one. Built by hosts/vita/game.cmake from a game package (tools/recovered/build.py --arch armv7).
//
// Configuration, as "key value" lines ('#' starts a comment):
//   app0:radical-game.txt     written into the VPK from the game's pack (docs/vita-game.md):
//     title_id <ID>           the VPK's title ID; also names the output folder
//     title <text>            the VPK's name
//     data <dir>              the game's Unity data folder (<name>_Data, without il2cpp_data and Plugins), staged by
//                             the game's port from the user's own install, e.g. ux0:radical-data/<game>/Data
//     platform <name>         what Application.platform answers, from the pack's vita.platform: WindowsPlayer,
//                             LinuxPlayer, OSXPlayer or Android (the game's code branches on the player it shipped
//                             for; the pack says which one its Vita build behaves as)
//     schemas <dir>           the type-tree schemas (default ux0:radical-data/typetrees)
//     frames <N>              stop after N frames; 0 (the default) runs until the game quits
//   ux0:data/radical-game/<ID>/run.txt   optional, read after it, for test runs (tools/recovered/vita_emu.sh writes
//                             it): the same keys, plus
//     env NAME=VALUE          set before the engine starts: RADICAL_RENDER_SHOT, RADICAL_FIXED_DT, RADICAL_VSYNC,
//                             RADICAL_INPUT_SCRIPT, RADICAL_AUDIO and the other engine variables
//
// Output, in ux0:data/radical-game/<ID>/: radical.log, icall-report.txt, and the screenshots RADICAL_RENDER_SHOT asks
// for. Saves (persistentDataPath, PlayerPrefs) go to ux0:data/radical/<product>, as docs/plan.md says.
//
// Managed code runs on its own pthread with a 4 MiB stack, as in Vita gate 1 (il2cpp-vita/host/main.cpp): the
// kernel's main thread stack is small and fixed, and every thread must come from the sceKernelCreateThread wrap
// (il2cpp-vita/gc/vita_platform.inc), the program's only one, so the collector can stop it.
#include <malloc.h>
#include <pthread.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/platform.h"
#include "gfx/gxm/gxm.h"
#include "player/player.h"
#include "player/report.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;

// il2cpp_static.cpp: the IL2CPP API, linked.
void* radical_il2cpp_static_resolve(const char* name, void*);

extern "C" {
// The C heap: libil2cpp's own allocations, and the engine's (decoded images, meshes, audio). The GC heap and GXM's
// heaps are kernel memory blocks of their own. Set by hosts/vita/game.cmake (RADICAL_VITA_HEAP_MB).
unsigned int _newlib_heap_size_user = RADICAL_VITA_HEAP_MB * 1024u * 1024u;
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

extern char* GC_stackbottom;  // bdwgc: the cold end of the thread that initializes the GC
extern void* __stack_base__;  // bdwgc NOSYS's STACKBOTTOM

typedef int _Unwind_Reason_Code;
struct _Unwind_Context;
_Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Reason_Code (*)(struct _Unwind_Context*, void*), void*);
int _Unwind_VRS_Get(struct _Unwind_Context*, int, uint32_t, int, void*);
void __real_abort(void) __attribute__((noreturn));
void __wrap_abort(void) __attribute__((noreturn));
typedef void (*GC_abort_func)(const char*);
void GC_set_abort_func(GC_abort_func);
}

void* __stack_base__ = nullptr;

namespace {

struct Config {
    std::string title_id = "RDCL00020";
    std::string title;
    std::string data;
    std::string schemas = "ux0:radical-data/typetrees";
    std::string platform;
    int frames = 0;
    std::vector<std::string> env;
};

Config g_config;
std::string g_out;  // ux0:data/radical-game/<ID>
std::string g_report_path;
int g_rc = 0;

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// "key value" lines into the config; returns false if the file isn't there. Errors go to the emulator's log, since
// the log file can't be opened before the config names its folder.
bool read_config(const char* path, Config& c) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char line[1024];
    while (std::fgets(line, sizeof line, f)) {
        std::string l = trim(line);
        if (l.empty() || l[0] == '#') continue;
        size_t sp = l.find_first_of(" \t");
        std::string key = l.substr(0, sp), value = sp == std::string::npos ? std::string() : trim(l.substr(sp));
        if (key == "title_id") c.title_id = value;
        else if (key == "title") c.title = value;
        else if (key == "data") c.data = value;
        else if (key == "schemas") c.schemas = value;
        else if (key == "platform") c.platform = value;
        else if (key == "frames") c.frames = std::atoi(value.c_str());
        else if (key == "env") c.env.push_back(value);
        else sceClibPrintf("radical_vita_game: %s: unknown key '%s'\n", path, key.c_str());
    }
    std::fclose(f);
    return true;
}

// A file-name component: what Unity's player replaces in a product name, and the device separator.
std::string safe_component(const std::string& s) {
    std::string out = s;
    for (char& c : out)
        if (static_cast<unsigned char>(c) < 32 || std::strchr("<>:\"/\\|?*", c)) c = '_';
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out.empty() ? "_" : out;
}

// UnityEngine.RuntimePlatform's values of the players a pack may choose (Unity 6's enum).
int runtime_platform(const std::string& name) {
    if (name == "OSXPlayer") return 1;
    if (name == "WindowsPlayer") return 2;
    if (name == "Android") return 11;
    if (name == "LinuxPlayer") return 13;
    return -1;
}

bool dir_exists(const std::string& path) {
    SceIoStat st;
    return sceIoGetstat(path.c_str(), &st) >= 0 && SCE_S_ISDIR(st.st_mode);
}

double mib(double b) { return b / 1048576.0; }

// The Vita's own memory figures, beside the engine's per-frame stats (player/stats.cpp).
void log_memory(const char* when) {
    SceKernelFreeMemorySizeInfo fm;
    fm.size = sizeof fm;
    sceKernelGetFreeMemorySize(&fm);
    struct mallinfo mi = mallinfo();
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    RLOG("mem",
         "%s: C heap %.1f MiB used of %.1f MiB taken (of %u MiB); GC heap %.1f MiB; GXM CDRAM %.1f MiB used (peak "
         "%.1f), LPDDR %.1f MiB used (peak %.1f); kernel free: user %.1f MiB, CDRAM %.1f MiB, phycont %.1f MiB",
         when, mib(mi.uordblks), mib(mi.arena), _newlib_heap_size_user >> 20, gc_heap >= 0 ? mib(double(gc_heap)) : -1.0,
         mib(g.cdram.used), mib(g.cdram.peak), mib(g.lpddr.used), mib(g.lpddr.peak), mib(fm.size_user),
         mib(fm.size_cdram), mib(fm.size_phycont));
}

_Unwind_Reason_Code print_frame(struct _Unwind_Context* context, void* arg) {
    int* n = static_cast<int*>(arg);
    uint32_t pc = 0;
    _Unwind_VRS_Get(context, 0, 15, 0, &pc);
    RERROR("native", "  #%02d 0x%08X", *n, unsigned(pc & ~1u));
    return ++*n < 40 ? 0 : 5;
}

void fatal(const char* why) {
    RERROR("native", "%s on thread 0x%08X [%s], backtrace:", why, unsigned(sceKernelGetThreadId()),
           icalls::current_phase().c_str());
    int n = 0;
    _Unwind_Backtrace(print_frame, &n);
    report::note_crash(why);
    if (!g_report_path.empty()) report::write(g_report_path);
    log_close();
}

void on_terminate() {
    fatal("std::terminate");
    __real_abort();
}

void gc_abort(const char* msg) { RERROR("gc", "GC abort: %s", msg ? msg : "(null)"); }

void* stack_top_of_current_thread() {
    SceKernelThreadInfo info;
    std::memset(&info, 0, sizeof info);
    info.size = sizeof info;
    sceKernelGetThreadInfo(sceKernelGetThreadId(), &info);
    return static_cast<char*>(info.stack) + info.stackSize;
}

int run_game() {
    const double t_start = platform::now();
    RLOG("host", "radical_vita_game %s (%s), built " __DATE__ " " __TIME__ "; process age %.0f ms",
         g_config.title_id.c_str(), g_config.title.c_str(), platform::process_age_ms());
    RLOG("host", "data %s; schemas %s; frames %d", g_config.data.c_str(), g_config.schemas.c_str(), g_config.frames);
    for (const std::string& e : g_config.env) RLOG("host", "env %s", e.c_str());
    log_memory("start");
    if (g_config.data.empty()) {
        RERROR("host", "app0:radical-game.txt names no data folder");
        return 1;
    }
    player::state.platform = runtime_platform(g_config.platform);
    if (player::state.platform < 0) {
        RERROR("host", "app0:radical-game.txt: platform '%s' is not WindowsPlayer, LinuxPlayer, OSXPlayer or Android",
               g_config.platform.c_str());
        return 1;
    }
    RLOG("host", "Application.platform %s (%d), the game pack's choice", g_config.platform.c_str(),
         player::state.platform);
    gfx::gxm::set_cache_dir(g_out + "/shader-cache");

    // The game data: settings now, scenes and assets once managed code is up.
    double t0 = platform::now();
    if (!assets::open(g_config.data, g_config.schemas)) {
        RERROR("host", "game data not readable at %s (stage it with the game port's tool)", g_config.data.c_str());
        return 1;
    }
    RLOG("host", "asset database open in %.0f ms", (platform::now() - t0) * 1000);
    const assets::Settings& settings = assets::settings();

    if (!il2cpp::load(radical_il2cpp_static_resolve, nullptr)) return 1;
    il2cpp::il2cpp_set_data_dir("app0:/il2cpp_data");
    il2cpp::il2cpp_set_config_dir("app0:/il2cpp_data/etc");
    const char* game_argv[] = {"app0:/eboot.bin"};
    il2cpp::il2cpp_set_commandline_arguments(1, game_argv, nullptr);

    icalls::set_phase("il2cpp_init");
    t0 = platform::now();
    if (!il2cpp::il2cpp_init("IL2CPP Root Domain")) {
        RERROR("host", "il2cpp_init failed");
        return 1;
    }
    RLOG("host", "il2cpp_init done in %.0f ms", (platform::now() - t0) * 1000);
    il2cpp::il2cpp_set_config("app0:/eboot.bin");
    log_memory("il2cpp_init");
    if (!managed::init()) return 1;
    if (!icalls::bind_all()) {
        RERROR("host", "no engine icalls found");
        return 1;
    }

    // Unity's rule on the Vita, as docs/plan.md has it: ux0:data/radical/<product>.
    const std::string base = "ux0:data/radical";
    const std::string product = safe_component(settings.product_name.empty() ? g_config.title_id : settings.product_name);
    const std::string persistent = base + "/" + product;
    platform::make_dir(base);
    platform::make_dir(persistent);
    platform::make_dir(persistent + "/temp");
    // Device paths ("ux0:..."), as Unity's Vita player gives them. The class libraries treat them as relative, and the
    // platform layer's file calls give them back their device (il2cpp-vita/os/Vita/FilePaths.cpp).
    player::state.data_path = g_config.data;
    player::state.persistent_data_path = persistent;
    player::state.prefs_path = persistent + "/PlayerPrefs.txt";
    player::state.temporary_cache_path = persistent + "/temp";
    player::state.streaming_assets_path = g_config.data + "/StreamingAssets";
    RLOG("host", "persistentDataPath %s (%s); temporaryCachePath %s (%s); dataPath %s (%s); streamingAssetsPath %s (%s); "
         "PlayerPrefs %s", persistent.c_str(), dir_exists(persistent) ? "there" : "MISSING",
         player::state.temporary_cache_path.c_str(), dir_exists(player::state.temporary_cache_path) ? "there" : "MISSING",
         g_config.data.c_str(), dir_exists(g_config.data) ? "there" : "MISSING",
         player::state.streaming_assets_path.c_str(),
         dir_exists(player::state.streaming_assets_path) ? "there" : "none (the game has none)",
         player::state.prefs_path.c_str());
    // The Vita's screen.
    player::state.screen_width = 960;
    player::state.screen_height = 544;

    // Texture substitution hook (radical#22, docs/texture-pack.md there): once the texture pack is on main, open it
    // here from the config (`texture_pack <ux0:...manifest.bin>`) or RADICAL_TEXTURE_PACK, as hosts/pc/main.cpp does,
    // before the first scene loads. Not wired yet.

    player::engine_managed_init();
    log_memory("engine init");

    player::Options options;
    options.frames = g_config.frames;
    options.game_dir = "app0:";
    options.data_dir = g_config.data;
    options.work_dir = g_out;
    options.sandbox_dir = persistent;
    options.report_path = g_report_path;
    int rc = player::run(options);
    log_memory("end");
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    RLOG("gxm", "peak CDRAM %.1f MiB, peak LPDDR %.1f MiB; %zu vertex and %zu fragment program variants, %zu scenes, "
         "%zu draws", mib(g.cdram.peak), mib(g.lpddr.peak), g.vertex_programs, g.fragment_programs, g.scenes, g.draws);
    struct mallinfo mi = mallinfo();
    RLOG("host", "done in %.1f s, exit code %d; C heap peak taken %.1f MiB", platform::now() - t_start, rc,
         mib(mi.arena));
    return rc;
}

void* managed_main(void*) {
    void* top = stack_top_of_current_thread();
    GC_stackbottom = static_cast<char*>(top);
    __stack_base__ = top;
    GC_set_abort_func(gc_abort);
    std::set_terminate(on_terminate);
    g_rc = run_game();
    return nullptr;
}

}  // namespace

void __wrap_abort(void) {
    fatal("abort()");
    __real_abort();
}

int main() {
    if (!read_config("app0:radical-game.txt", g_config))
        sceClibPrintf("radical_vita_game: no app0:radical-game.txt\n");
    platform::make_dir("ux0:data");
    platform::make_dir("ux0:data/radical-game");
    g_out = "ux0:data/radical-game/" + safe_component(g_config.title_id);
    platform::make_dir(g_out);
    read_config((g_out + "/run.txt").c_str(), g_config);
    // The engine's variables (render shots, fixed time step, input scripts) come from run.txt; there is no shell.
    setenv("RADICAL_RENDER_PROBE_DIR", g_out.c_str(), 1);
    for (const std::string& e : g_config.env) {
        size_t eq = e.find('=');
        if (eq != std::string::npos && eq > 0) setenv(e.substr(0, eq).c_str(), e.substr(eq + 1).c_str(), 1);
    }
    log_open((g_out + "/radical.log").c_str());
    g_report_path = g_out + "/icall-report.txt";

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
    pthread_t thread;
    if (pthread_create(&thread, &attr, managed_main, nullptr) != 0) {
        RERROR("host", "pthread_create failed");
        log_close();
        sceKernelExitProcess(1);
        return 1;
    }
    pthread_join(thread, nullptr);
    RLOG("host", "RESULT exit %d", g_rc);
    log_close();
    // Audio, the GC and the game own threads that aren't shut down; leave without unwinding them.
    sceKernelExitProcess(g_rc);
    return g_rc;
}

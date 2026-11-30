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
//     texture_pack <file>     the game port's texture pack manifest (docs/texture-pack.md), from the pack's
//                             vita.texture_pack, staged by the port next to the data; "none" for no pack
//     texture_pack_sha256 <hex>  the SHA-256 the manifest must have: the pack is that version or isn't opened. A port
//                             that publishes versions gives the version's own folder in texture_pack and this.
//     texture_budget <MiB>    the device memory the pack's pages may hold, 0 to 4095 (0: none may stay once nothing
//                             pending needs it); "auto" (the default): the CDRAM free once GXM is up, less
//                             texture_reserve, with the pages in CDRAM only (see open_texture_pack)
//     texture_reserve <MiB>   what the auto budget leaves for the game's other textures and render targets, 0 to 4095
//                             (default 16, and then a budget of at least 4 MiB; one given is kept whole)
//     texture_preload <MiB>   the C heap the pack's worker may hold for pages it reads ahead, 0 to 4095 (default 32;
//                             0: no loading ahead; render/texture_pack.h). A manifest without page groups reads none.
//     frames <N>              stop after N frames; 0 (the default) runs until the game quits
//   ux0:data/radical-game/<ID>/run.txt   optional, read after it, for test runs (tools/recovered/vita_emu.sh writes
//                             it): the same keys, plus
//     clear_saves 1           empty the game's save folder (ux0:data/radical/<product>, as resolved below) before the
//                             game starts; only that folder, never another game's (tools/vita-console/run.py
//                             --clear-saves). It logs "saves cleared: <folder> ..." or fails the run.
//     env NAME=VALUE          set before the engine starts: RADICAL_RENDER_SHOT, RADICAL_FIXED_DT, RADICAL_VSYNC,
//                             RADICAL_INPUT_SCRIPT, RADICAL_AUDIO and the other engine variables. RADICAL_TEXTURE_PACK,
//                             RADICAL_TEXTURE_PACK_SHA256, RADICAL_TEXTURE_BUDGET, RADICAL_TEXTURE_RESERVE and
//                             RADICAL_TEXTURE_PRELOAD, when set, win over the five keys.
//
// Output, in ux0:data/radical-game/<ID>/: radical.log, icall-report.txt, frames.tsv (one row a frame: work time,
// draws, the texture pack's residency, loads and evictions, and the Vita's heaps; player/stats.h), and the
// screenshots RADICAL_RENDER_SHOT asks for. Saves (persistentDataPath, PlayerPrefs) go to ux0:data/radical/<product>,
// as docs/plan.md says.
//
// Managed code runs on its own pthread with a 4 MiB stack, as in Vita gate 1 (il2cpp-vita/host/main.cpp): the
// kernel's main thread stack is small and fixed, and every thread must come from the sceKernelCreateThread wrap
// (il2cpp-vita/gc/vita_platform.inc), the program's only one, so the collector can stop it.
#include <malloc.h>
#include <pthread.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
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
#include "player/stats.h"
#include "render/texture_budget.h"
#include "render/texture_pack.h"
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
    std::string texture_pack;
    std::string texture_pack_sha256;
    std::string texture_budget = "auto";
    std::string texture_reserve;  // "": the default (texture_budget::kDefaultReserveMiB)
    std::string texture_preload;  // "": the default (texture_pack::kDefaultPreloadBytes)
    int frames = 0;
    bool clear_saves = false;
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
        else if (key == "texture_pack") c.texture_pack = value;
        else if (key == "texture_pack_sha256") c.texture_pack_sha256 = value;
        else if (key == "texture_budget") c.texture_budget = value;
        else if (key == "texture_reserve") c.texture_reserve = value;
        else if (key == "texture_preload") c.texture_preload = value;
        else if (key == "frames") c.frames = std::atoi(value.c_str());
        else if (key == "clear_saves") c.clear_saves = value == "1";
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

// Removes everything inside dir (not dir itself), counting files and folders. Returns the first error (< 0), or 0.
int remove_contents(const std::string& dir, unsigned& files, unsigned& dirs) {
    SceUID d = sceIoDopen(dir.c_str());
    if (d < 0) return d;
    std::vector<std::pair<std::string, bool>> entries;
    SceIoDirent e;
    for (;;) {
        std::memset(&e, 0, sizeof e);
        int r = sceIoDread(d, &e);
        if (r < 0) {
            sceIoDclose(d);
            return r;
        }
        if (r == 0) break;
        if (!std::strcmp(e.d_name, ".") || !std::strcmp(e.d_name, "..")) continue;
        entries.emplace_back(e.d_name, SCE_S_ISDIR(e.d_stat.st_mode));
    }
    sceIoDclose(d);
    for (const auto& [name, is_dir] : entries) {
        const std::string p = dir + "/" + name;
        int r = 0;
        if (is_dir) {
            r = remove_contents(p, files, dirs);
            if (r >= 0) r = sceIoRmdir(p.c_str());
            if (r >= 0) dirs++;
        } else {
            r = sceIoRemove(p.c_str());
            if (r >= 0) files++;
        }
        if (r < 0) return r;
    }
    return 0;
}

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

// The Vita's heaps, in every row of frames.tsv (player/stats.h).
void add_heap_columns() {
    player::stats::set_host_columns(
        {"c_heap_used_mib", "c_heap_taken_mib", "gc_heap_mib", "cdram_used_mib", "lpddr_used_mib", "kernel_user_free_mib",
         "kernel_cdram_free_mib"},
        [](std::vector<float>& out) {
            struct mallinfo mi = mallinfo();
            gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
            gfx::gxm::FreeMemory f = gfx::gxm::free_memory();
            int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
            out.push_back(float(mib(mi.uordblks)));
            out.push_back(float(mib(mi.arena)));
            out.push_back(gc_heap >= 0 ? float(mib(double(gc_heap))) : -1.0f);
            out.push_back(float(mib(double(g.cdram.used))));
            out.push_back(float(mib(double(g.lpddr.used))));
            out.push_back(float(mib(double(f.kernel_user))));
            out.push_back(float(mib(double(f.kernel_cdram))));
        });
}

// The game port's texture pack (docs/texture-pack.md), opened before the first scene loads so that the game's
// LoadImage calls on its sources make stand-ins. Its pages' budget, unless texture_budget names one:
//   the CDRAM textures can still get once GXM is up (gfx::gxm::FreeMemory::cdram_for_textures: free in GXM's CDRAM
//   heap, plus the kernel's free CDRAM in whole heap blocks), less texture_reserve for what the game makes later (its
//   render targets and its other textures); render/texture_budget.h says what happens when little is left.
// With the auto budget the pages go in CDRAM only. Other textures go to LPDDR when CDRAM is full, but LPDDR is the
// kernel's user memory, which the C heap's arena and the GC heap grow into, so pages there would take it from the game:
// a page that finds no CDRAM isn't loaded, and its draws use the one-frame fallback (texture_pack.h). And the game
// comes first: while the pack is open, a texture or render target that finds no CDRAM evicts pages no pending draw
// needs, then tries again (gfx::reclaim_memory). A texture_budget in MiB places pages as other textures are placed.
// False if a pack is named and can't be opened, or the settings are bad: the run stops rather than draw untextured.
bool open_texture_pack() {
    namespace tb = render::texture_budget;
    std::string manifest = g_config.texture_pack, budget = g_config.texture_budget, reserve = g_config.texture_reserve;
    std::string digest = g_config.texture_pack_sha256;
    const char* where = "radical-game.txt/run.txt";
    if (const char* e = std::getenv("RADICAL_TEXTURE_PACK")) {
        manifest = e;
        where = "RADICAL_TEXTURE_PACK";
    }
    if (const char* e = std::getenv("RADICAL_TEXTURE_PACK_SHA256")) digest = e;
    if (const char* e = std::getenv("RADICAL_TEXTURE_BUDGET")) budget = e;
    if (const char* e = std::getenv("RADICAL_TEXTURE_RESERVE")) reserve = e;
    std::string preload = g_config.texture_preload;
    if (const char* e = std::getenv("RADICAL_TEXTURE_PRELOAD")) preload = e;
    if (manifest.empty() || manifest == "none") {
        RLOG("host", "no texture pack (%s): sources the game decodes are decoded whole", manifest.empty() ? "none named" : where);
        return true;
    }
    if (!digest.empty() && (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)) {
        RERROR("host", "texture_pack_sha256 '%s': expected 64 lower-case hex digits", digest.c_str());
        return false;
    }
    // Sizes are checked before they become bytes: 4096 MiB is 2^32, 0 in this 32-bit size_t.
    const uint64_t max = tb::max_mib();
    uint64_t budget_mib = 0, reserve_mib = tb::kDefaultReserveMiB;
    std::string why;
    const bool automatic = budget == "auto";
    const bool reserve_given = !reserve.empty();
    if (!automatic && !tb::parse_mib(budget, max, budget_mib, why)) {
        RERROR("host", "texture_budget: %s; expected \"auto\" or a whole number of MiB, 0 to %llu", why.c_str(),
               (unsigned long long)max);
        return false;
    }
    if (reserve_given && !tb::parse_mib(reserve, max, reserve_mib, why)) {
        RERROR("host", "texture_reserve: %s; expected a whole number of MiB, 0 to %llu", why.c_str(), (unsigned long long)max);
        return false;
    }
    uint64_t preload_mib = uint64_t(render::texture_pack::kDefaultPreloadBytes >> 20);
    if (!preload.empty() && !tb::parse_mib(preload, max, preload_mib, why)) {
        RERROR("host", "texture_preload: %s; expected a whole number of MiB, 0 to %llu", why.c_str(), (unsigned long long)max);
        return false;
    }
    if (!automatic && reserve_given) RWARN("host", "texture_reserve is for the auto budget: texture_budget %s ignores it", budget.c_str());
    if (!gfx::device()) {
        RERROR("host", "no GXM device for the texture pack");
        return false;
    }
    const gfx::gxm::FreeMemory f = gfx::gxm::free_memory();
    uint64_t bytes = budget_mib << 20;
    std::string how;
    if (automatic) {
        const tb::Automatic a = tb::automatic(f.cdram_for_textures, reserve_mib, reserve_given);
        bytes = a.bytes;
        how = "auto: CDRAM for textures less the " + std::to_string(reserve_mib) + " MiB " +
              (reserve_given ? "reserve asked for" : "default reserve") + ", pages in CDRAM only";
        if (a.floored)
            RWARN("host", "texture budget: only %.1f MiB of CDRAM is free past the default %llu MiB reserve; using %.0f MiB "
                  "(the reserve is that much smaller; pages go back when the game needs the memory)",
                  mib(double(f.cdram_for_textures > (reserve_mib << 20) ? f.cdram_for_textures - (reserve_mib << 20) : 0)),
                  (unsigned long long)reserve_mib, mib(double(tb::kFloor)));
        if (a.zero)
            RWARN("host", "texture budget: the %llu MiB reserve asked for leaves none of the %.1f MiB of CDRAM: a cache of "
                  "no capacity (each page is loaded for the draws that need it and goes when they are done; one that finds "
                  "no CDRAM is drawn from its source, decoded for that frame)",
                  (unsigned long long)reserve_mib, mib(double(f.cdram_for_textures)));
    } else {
        how = bytes ? "texture_budget" : "texture_budget 0: a cache of no capacity";
    }
    RLOG("host",
         "texture pack %s (%s%s); budget %.1f MiB (%s); CDRAM for textures %.1f MiB (GXM heap %.1f MiB free, kernel %.1f "
         "MiB free), kernel user memory %.1f MiB free",
         manifest.c_str(), where, digest.empty() ? "" : (", manifest SHA-256 " + digest.substr(0, 16) + "...").c_str(),
         mib(double(bytes)), how.c_str(), mib(double(f.cdram_for_textures)), mib(double(f.heap_cdram)),
         mib(double(f.kernel_cdram)), mib(double(f.kernel_user)));
    render::texture_pack::OpenOptions options;
    options.pages_fast_memory_only = automatic;
    options.manifest_sha256 = digest;
    options.preload_bytes = size_t(preload_mib << 20);
    double t0 = platform::now();
    if (!render::texture_pack::open(manifest, size_t(bytes), options)) {
        RERROR("host", "texture pack %s can't be opened (stage it with the game port's tool, or set texture_pack none)",
               manifest.c_str());
        return false;
    }
    RLOG("host", "texture pack open in %.0f ms", (platform::now() - t0) * 1000);
    return true;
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
    if (g_config.clear_saves) {
        // run.txt's clear_saves: this game's folder only. safe_component makes product one name, never "." or "..".
        unsigned files = 0, dirs = 0;
        const int r = dir_exists(persistent) ? remove_contents(persistent, files, dirs) : 0;
        if (r < 0) {
            RERROR("host", "clear_saves: removing what is in %s failed (0x%08X)", persistent.c_str(), unsigned(r));
            return 1;
        }
        RLOG("host", "saves cleared: %s (%u files, %u folders removed)", persistent.c_str(), files, dirs);
    }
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

    // The texture pack, before the first scene loads.
    if (!open_texture_pack()) return 1;
    log_memory("texture pack");
    add_heap_columns();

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

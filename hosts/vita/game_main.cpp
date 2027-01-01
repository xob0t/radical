// radical_vita_game: a Unity game's own code, built from its IL for 32-bit ARM, under Radical's engine on the
// PS Vita. The counterpart of hosts/pc/main.cpp: the dn2cpp runtime is linked in (runtime/dn2cpp), the IL2CPP API it
// implements is bound statically (il2cpp_static.cpp), icalls go through the ARM thunks (runtime/scripting/stubs_arm.*), and the player
// loop is the PC one. Built by hosts/vita/game.cmake from a game package (tools/recovered/build.py --arch armv7).
//
// Configuration, as "key value" lines ('#' starts a comment):
//   app0:radical-game.txt     written into the VPK from the game's pack (docs/vita-game.md):
//     title_id <ID>           the VPK's title ID; also names the output folder
//     title <text>            the VPK's name
//     short_title <text>      optional param.sfo STITLE (home-screen bubble label; used at VPK pack time)
//     trophy_comm_id <ID>     optional NP communication ID for SceNpTrophy (default: <title_id>_00 when title_id is 9 chars)
//     data <dir>              the game's Unity data folder (<name>_Data, without il2cpp_data and Plugins), staged by
//                             the game's port from the user's own install, e.g. ux0:radical-data/<game>/Data
//     platform <name>         what Application.platform answers, from the pack's vita.platform: WindowsPlayer,
//                             LinuxPlayer, OSXPlayer or Android (the game's code branches on the player it shipped
//                             for; the pack says which one its Vita build behaves as)
//     schemas <dir>           the type-tree schemas. Default: a typetrees folder beside the data folder when there is
//                             one (ux0:radical-data/<game>/typetrees for data ux0:radical-data/<game>/Data: a port
//                             stages the schemas its game needs there, apart from other ports'), else
//                             ux0:radical-data/typetrees. Several folders separated by ';' are searched in order.
//                             RADICAL_DATA and RADICAL_SCHEMAS, when set, win over data and schemas (a run that
//                             holds a published version names that version's folders)
//     texture_pack <file>     the game port's texture pack manifest (docs/texture-pack.md), from the pack's
//                             vita.texture_pack, staged by the port next to the data; "none" for no pack
//     cg_programs <file>      the game port's Cg programs (docs/vita-shaders.md): the manifest the package stage put in
//                             the VPK from the pack's vita.cg_programs (app0:cg/cg-programs.txt), loaded before the
//                             asset database opens; a manifest that doesn't load stops the run. Without it only
//                             Radical's built-in programs draw.
//     texture_subst <file>    the game port's texture substitution pack (docs/texture-subst.md): device-ready texels
//                             for the game's serialized textures, read instead of their own data. Default: the data
//                             folder's own, <data>/radical-textures/manifest.bin, when the port staged one there (then
//                             it is part of the data's verified version); "none" for none. A pack that doesn't open
//                             stops the run, as does data whose radical-textures.required names another pack (or
//                             "none"): a data folder staged without its textures' bytes can't draw without its pack.
//                             RADICAL_TEXTURE_SUBST wins over it.
//     texture_pack_sha256 <hex>  the SHA-256 the manifest must have: the pack is that version or isn't opened. A port
//                             that publishes versions gives the version's own folder in texture_pack and this.
//     texture_budget <MiB>    the device memory the pack's pages may hold, 0 to 4095 (0: none may stay once nothing
//                             pending needs it); "auto" (the default): the CDRAM free once GXM is up, less
//                             texture_reserve, with the pages in CDRAM only (see open_texture_pack)
//     texture_reserve <MiB>   what the auto budget leaves for the game's other textures and render targets, 0 to 4095
//                             (default 16, and then a budget of at least 4 MiB; one given is kept whole)
//     texture_preload <MiB>   the C heap the pack's worker may hold for pages it reads ahead, 0 to 4095 (default 32;
//                             0: no loading ahead; render/texture_pack.h). A manifest without page groups reads none.
//     texture_slow <MiB>      with the auto budget, the main memory (LPDDR) pages that find no CDRAM may take, where
//                             they stay while they are drawn, 0 to 4095 (default 64; 0: none, such a page is drawn from
//                             its source; render/texture_budget.h)
//     frames <N>              stop after N frames; 0 (the default) runs until the game quits
//     env NAME=VALUE          default environment variables from the pack's vita.env (applied in order via
//                             setenv(..., 1), so later lines in radical-game.txt and any env line in run.txt win)
//   ux0:data/radical-game/<ID>/run.txt   optional, read after it, for test runs (tools/recovered/vita_emu.sh and
//                             tools/vita-console/run.py write it): the same keys, plus
//     save_root <dir>         redirect saves (persistentDataPath, PlayerPrefs, temporaryCachePath) to a sandbox root
//                             inside ux0:data/radical-test (or <out>/sandbox) so test runs never touch real saves
//                             under ux0:data/radical/. RADICAL_SAVE_ROOT in run.txt wins over save_root.
//     clear_saves 1           empty the game's resolved save folder (<save_root>/<product>, or ux0:data/radical/<product>
//                             when unsandboxed) before the game starts; only that folder, never another game's. It logs
//                             "saves cleared: <folder> ..." or fails the run.
//     arg <value>             append one command-line argument to Environment.GetCommandLineArgs (test runs only,
//                             read from run.txt, never from app0:radical-game.txt).
//     env NAME=VALUE          set before the engine starts (overrides any pack default of the same name from
//                             app0:radical-game.txt): RADICAL_RENDER_SHOT, RADICAL_FIXED_DT, RADICAL_VSYNC,
//                             RADICAL_INPUT_SCRIPT, RADICAL_AUDIO and the other engine variables. RADICAL_TEXTURE_PACK,
//                             RADICAL_TEXTURE_PACK_SHA256, RADICAL_TEXTURE_BUDGET, RADICAL_TEXTURE_RESERVE and
//                             RADICAL_TEXTURE_PRELOAD, when set, win over the five keys, and RADICAL_CG_PROGRAMS over cg_programs. A build without write
//                             barriers (vita.gc_time_slice_ms 0) refuses GC_ENABLE_INCREMENTAL, which turns Boehm's
//                             incremental mode on whatever its value: the run fails before the engine starts.
//
// Output, in ux0:data/radical-game/<ID>/: radical.log (writes coalesced over 5 s by default on Vita; override with
// RADICAL_LOG_COALESCE_MS), icall-report.txt, frames.tsv (one row a frame: work time, draws, the texture pack's
// residency, loads and evictions, and the Vita's heaps; player/stats.h — disabled by default on interactive LiveArea
// launches to avoid periodic ux0: SD write stalls, enabled on run.txt / --frames / test runs or with RADICAL_FRAMES=1),
// and the screenshots RADICAL_RENDER_SHOT asks for. Saves (persistentDataPath, PlayerPrefs) go to ux0:data/radical/<product>,
// as docs/plan.md says; a run with save_root / RADICAL_SAVE_ROOT saves to <save_root>/<product>, and a run with
// RADICAL_TEST_CALLS saves to <out>/sandbox/<product>, the harness's sandbox.
//
// Managed code runs on its own pthread with a 4 MiB stack: the kernel's main thread stack is small and fixed, and
// every thread must come from the sceKernelCreateThread wrap (runtime/dn2cpp/gc/vita_platform.inc), the program's
// only one, so the collector can stop it.
#include <pthread.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/appmgr.h>
#include <psp2/message_dialog.h>
#include <psp2/power.h>

#include "../../runtime/dn2cpp/gc/vita_gc_profile.h"
#include "../../runtime/dn2cpp/gc/vita_mem_arena.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <malloc.h>
#include <cstring>
#include <algorithm>
#include <exception>
#include <memory>
#include <new>
#include <typeinfo>
#include <cxxabi.h>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "assets/settings.h"
#include "audio/clip.h"
#include "core/data_pack_check.h"
#include "core/kernel_objects.h"
#include "core/log.h"
#include "core/native_thread.h"
#include "core/oom_handler.h"
#include "core/platform.h"
#include "core/profile.h"
#include "core/trophy.h"
#include "gfx/gxm/gxm.h"
#include "gfx/gxm/gxm_memory.h"
#include "player/bench.h"
#include "player/player.h"
#include "player/report.h"
#include "player/stats.h"
#include "render/image.h"
#include "render/texture_budget.h"
#include "render/program_source.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "power_tick_logic.h"
#include "shader_screen.h"
#include "scripting/gc.h"
#include "scripting/gc_rules.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/block_cache.h"
#include "serialize/bundle.h"
#include "serialize/prefetch.h"
#include "text/font.h"

using namespace radical;

extern "C" size_t radical_win32_recover_replace_tree(const char* root) __attribute__((weak));
extern "C" {
void* radical_vita_alloc_soft(size_t bytes);
size_t radical_vita_heap_soft_headroom();
void radical_vita_heap_set_reserves(size_t soft_bytes, size_t hard_bytes);
size_t radical_vita_heap_soft_reserve();
size_t radical_vita_heap_hard_reserve();
}

// il2cpp_static.cpp: the IL2CPP API, linked.
void* radical_il2cpp_static_resolve(const char* name, void*);

extern "C" {
unsigned int sceUserMainThreadStackSize = 1024 * 1024;

extern char* GC_stackbottom;  // bdwgc: the cold end of the thread that initializes the GC
extern void* __stack_base__;  // bdwgc NOSYS's STACKBOTTOM

typedef int _Unwind_Reason_Code;
struct _Unwind_Context;
_Unwind_Reason_Code _Unwind_Backtrace(_Unwind_Reason_Code (*)(struct _Unwind_Context*, void*), void*);
int _Unwind_VRS_Get(struct _Unwind_Context*, int, uint32_t, int, void*);
void __real_abort(void) __attribute__((noreturn));
void __wrap_abort(void) __attribute__((noreturn));
// std::__throw_system_error(int), libstdc++'s throw of a std::system_error (a std::mutex, std::thread or
// std::condition_variable call that failed): wrapped (game.cmake) to log where, before the throw unwinds the stack.
void __real__ZSt20__throw_system_errori(int) __attribute__((noreturn));
void __wrap__ZSt20__throw_system_errori(int) __attribute__((noreturn));
typedef void (*GC_abort_func)(const char*);
void GC_set_abort_func(GC_abort_func);
}

void* __stack_base__ = nullptr;

// The runtime's loaded data segment (dn2cpp_gc.cpp).
void dn2cpp_vita_data_segment(uintptr_t* lo, uintptr_t* hi);
extern "C" {
// runtime/dn2cpp/gc/roots_verify.inc
void radical_gc_verify_roots_start(void* lo, void* hi, void* roots_lo, void* roots_hi, void (*report)(const char* line));
// The dn2cpp_roots section's bounds, from the linker (DN2CPP_GC_STATIC_ROOT).
extern char __start_dn2cpp_roots;
extern char __stop_dn2cpp_roots;
}

namespace {

struct Config {
    std::string title_id = "RDCL00020";
    std::string title;
    std::string short_title;
    std::string trophy_comm_id;
    std::string data;
    std::string data_stage_sha256;
    std::string schemas = "ux0:radical-data/typetrees";
    bool schemas_given = false;  // a configuration file named them
    std::string platform;
    std::string cg_programs;
    std::string shader_cache;
    std::string texture_pack;
    std::string texture_pack_sha256;
    std::string texture_subst;
    std::string texture_subst_sha256;
    std::string texture_budget = "auto";
    std::string texture_reserve;  // "": the default (texture_budget::kDefaultReserveMiB)
    std::string texture_preload;  // "": the default (texture_pack::kDefaultPreloadBytes)
    std::string texture_slow;     // "": the default (texture_budget::kDefaultSlowMiB)
    int frames = 0;
    bool clear_saves = false;
    std::string save_root;
    std::vector<std::string> env;
    std::vector<std::string> args;
};

Config g_config;
bool g_has_run_txt = false;
std::string g_out;  // ux0:data/radical-game/<ID>
std::string g_report_path;
int g_rc = 0;

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool read_full_line(std::FILE* f, std::string& out) {
    out.clear();
    char buf[1024];
    bool any = false;
    while (std::fgets(buf, sizeof buf, f)) {
        any = true;
        out.append(buf);
        if (!out.empty() && out.back() == '\n') break;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return any;
}

// "key value" lines into the config; returns false if the file isn't there. Errors go to the emulator's log, since
// the log file can't be opened before the config names its folder.
bool read_config(const char* path, Config& c, bool is_run_txt = false) {
    std::FILE* f = std::fopen(path, "r");
    if (!f) return false;
    std::string raw_line;
    while (read_full_line(f, raw_line)) {
        size_t start = raw_line.find_first_not_of(" \t");
        if (start == std::string::npos || raw_line[start] == '#') continue;
        size_t sp = raw_line.find_first_of(" \t", start);
        std::string key = raw_line.substr(start, sp == std::string::npos ? std::string::npos : sp - start);
        if (is_run_txt && key == "arg") {
            // Preserve leading, interior, and trailing spaces inside the argument value: run.txt writes
            // literally "arg <value>\n", so strip only the single separator after "arg".
            c.args.push_back(sp == std::string::npos ? std::string() : raw_line.substr(sp + 1));
            continue;
        }
        std::string value = sp == std::string::npos ? std::string() : trim(raw_line.substr(sp));
        if (key == "title_id") c.title_id = value;
        else if (key == "title") c.title = value;
        else if (key == "short_title") c.short_title = value;
        else if (key == "trophy_comm_id") c.trophy_comm_id = value;
        else if (key == "data") c.data = value;
        else if (key == "data_stage_sha256") c.data_stage_sha256 = value;
        else if (key == "schemas") c.schemas = value, c.schemas_given = true;
        else if (key == "platform") c.platform = value;
        else if (key == "cg_programs") c.cg_programs = value;
        else if (key == "shader_cache") c.shader_cache = value;
        else if (key == "texture_pack") c.texture_pack = value;
        else if (key == "texture_pack_sha256") c.texture_pack_sha256 = value;
        else if (key == "texture_subst") c.texture_subst = value;
        else if (key == "texture_subst_sha256") c.texture_subst_sha256 = value;
        else if (key == "texture_budget") c.texture_budget = value;
        else if (key == "texture_reserve") c.texture_reserve = value;
        else if (key == "texture_preload") c.texture_preload = value;
        else if (key == "texture_slow") c.texture_slow = value;
        else if (key == "frames") c.frames = std::atoi(value.c_str());
        else if (is_run_txt && key == "clear_saves") c.clear_saves = value == "1";
        else if (is_run_txt && key == "save_root") c.save_root = value;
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

bool file_exists(const std::string& path) {
    SceIoStat st;
    return sceIoGetstat(path.c_str(), &st) >= 0 && !SCE_S_ISDIR(st.st_mode);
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

size_t vita_soft_heap_headroom() { return radical_vita_heap_soft_headroom(); }

// Boehm GC expands by allocating Vita kernel user memblocks rather than from the native TLSF C-heap
// pool, so SceneLoadPauseScope probes actual kernel user free bytes (not native soft_headroom()).
size_t vita_gc_free_kernel_bytes() {
    SceKernelFreeMemorySizeInfo fm;
    std::memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    if (sceKernelGetFreeMemorySize(&fm) < 0) return 0;
    return gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_user));
}

void* vita_soft_alloc(size_t bytes) { return radical_vita_alloc_soft(bytes); }

// The Vita's own memory figures, beside the engine's per-frame stats (player/stats.cpp).
void log_memory(const char* when) {
    SceKernelFreeMemorySizeInfo fm;
    std::memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    size_t free_user = 0, free_cdram = 0, free_phycont = 0;
    if (sceKernelGetFreeMemorySize(&fm) >= 0) {
        free_user = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_user));
        free_cdram = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_cdram));
        free_phycont = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_phycont));
    }
    struct mallinfo mi = mallinfo();
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    int64_t gc_heap = il2cpp::il2cpp_gc_get_heap_size ? il2cpp::il2cpp_gc_get_heap_size() : -1;
    RLOG("mem",
         "%s: C heap %.1f MiB used of %.1f MiB taken (peak %.1f MiB); GC heap %.1f MiB; GXM CDRAM %.1f MiB used (peak "
         "%.1f), LPDDR %.1f MiB used (peak %.1f); kernel free: user %.1f MiB, CDRAM %.1f MiB, phycont %.1f MiB",
         when, mib(mi.uordblks), mib(mi.arena), mib(mi.usmblks), gc_heap >= 0 ? mib(double(gc_heap)) : -1.0,
         mib(g.cdram.used), mib(g.cdram.peak), mib(g.lpddr.used), mib(g.lpddr.peak), mib(double(free_user)),
         mib(double(free_cdram)), mib(double(free_phycont)));
}

// GC collections, timed from Boehm's collection events. The runtime registers its own callback (dn2cpp_gc.cpp), so
// ours chains to it. What the events show depends on the GC's mode:
// - A GC that stops the world (no write barriers) runs each collection whole, from GC_EVENT_START to GC_EVENT_END: the
//   mark with the world stopped (GC_EVENT_PRE_STOP_WORLD to GC_EVENT_POST_START_WORLD, bdwgc's GC_stopped_mark), then
//   the sweep's start with the other threads going, though one that allocates waits for the collector's lock.
// - The incremental GC sends START and END only for a collection run whole (GC.Collect). Its other collections start
//   with a stop of about the time slice at most, mark in small steps while the game runs (in allocations and in the
//   player's frame slice, scripting/gc.h), and finish with a stop that marks what the game changed meanwhile, then the
//   reclaim (GC_EVENT_RECLAIM_START to _END). The steps send no event.
// So a collection is counted at GC_EVENT_MARK_END in either mode, and the collector's time (gc_ms) is the time inside
// any of START..END, a stop or a reclaim: in the first mode exactly the collections' time, in the second the stops and
// reclaims, without the steps between them. The world stopped (gc_pause_ms) is each stop's time, and the longest stop
// is kept per row of frames.tsv.
// The callback runs under the collector's lock, on whichever thread collects. What it writes is read under that lock
// too (GC_call_with_alloc_lock): a snapshot is one moment's, and the end-of-run copy can't race a collection. Nothing
// here allocates in the callback: the per-collection lists are reserved before it is set and never grow.
extern "C" {
typedef void (*GcEventProc)(int);
typedef void* (*GcFn)(void*);
GcEventProc GC_get_on_collection_event(void);
void GC_set_on_collection_event(GcEventProc);
void* GC_call_with_alloc_lock(GcFn, void*);
size_t GC_get_total_bytes(void);
void GC_set_free_space_divisor(unsigned long value);
unsigned long GC_get_free_space_divisor(void);
int GC_is_incremental_mode(void);
unsigned long GC_get_time_limit(void);
// runtime/dn2cpp/gc/vita_platform.inc: the stops that failed and were retried, and the time from each stop's start to its
// last attempt (the failed attempts, which resume every thread, and the 1 ms waits between them).
void radical_gc_retry_stats(unsigned long* retries, unsigned long long* us_total);
void radical_gc_set_reclaim_callback(size_t (*fn)(void*), void* ctx);
}
// bdwgc's GCEventType (gc.h)
enum {
    kGcStart = 0,
    kGcMarkEnd = 2,
    kGcReclaimStart = 3,
    kGcReclaimEnd = 4,
    kGcEnd = 5,
    kGcPreStopWorld = 6,
    kGcPostStartWorld = 9
};
struct GcTotals {
    uint32_t collections = 0;  // marks finished (GC_EVENT_MARK_END)
    uint32_t whole = 0;        // collections run whole, START to END
    uint64_t whole_us = 0;
    uint64_t busy_us = 0;           // inside START..END, a stop or a reclaim
    uint32_t pauses = 0;            // stops of the world
    uint64_t pause_us = 0;          // the world stopped: each stop from its last attempt, without failed ones
    uint32_t row_pause_max_us = 0;  // the longest stop since the last row of frames.tsv took it
    uint32_t stop_retries = 0;      // failed stop attempts, retried (vita_platform.inc)
    uint64_t stop_retry_us = 0;     // and the time they and their waits took, the world running
    size_t allocated = 0;           // GC_get_total_bytes, read with the totals under the collector's lock
};
constexpr size_t kGcKept = 8192;  // the collections and stops whose times are kept for the end's quantiles
bool g_gc_timed = false;
GcEventProc g_gc_chained = nullptr;
// Under the collector's lock:
bool g_gc_in_whole = false, g_gc_in_stop = false, g_gc_in_reclaim = false;
SceInt64 g_gc_busy_us = 0, g_gc_whole_us = 0, g_gc_stop_us = 0;  // when each span began
unsigned long g_gc_stop_retries0 = 0;  // radical_gc_retry_stats at the open stop's start
unsigned long long g_gc_stop_retry_us0 = 0;
GcTotals g_gc;
std::atomic<uint32_t> g_gc_mark_end_count{0};  // incremented under GC_allocate_lock on kGcMarkEnd
std::vector<float> g_gc_ms, g_gc_pause_ms;  // each whole collection's time, and each stop's
// The main thread's, for frames.tsv and the end's line:
GcTotals g_gc_row;          // the totals at the first frame's start, then each row's
size_t g_gc_alloc_row = 0;  // GC_get_total_bytes at the last row whose sample was an advance (gc::counter_advance)
double g_gc_slice_ms = 0;   // the player's frame slices, in all
int g_gc_busy_slices = 0;   // and how many found a collection in progress
int g_gc_disabled_slices = 0;  // and how many found the GC disabled

// Opens or closes one of the spans the collector's time is made of, and counts the time while any of them is open.
void gc_span(bool& span, bool open, SceInt64 now) {
    const bool was = g_gc_in_whole || g_gc_in_stop || g_gc_in_reclaim;
    span = open;
    const bool is = g_gc_in_whole || g_gc_in_stop || g_gc_in_reclaim;
    if (!was && is) g_gc_busy_us = now;
    if (was && !is) g_gc.busy_us += uint64_t(now - g_gc_busy_us);
}

void on_gc_event(int event) {
    const SceInt64 now = sceKernelGetProcessTimeWide();
    switch (event) {
        case kGcStart:
            // bdwgc sends nothing for a collection it abandons (its "TODO: Notify GC_EVENT_ABANDON"), so a START while
            // one is open ends that one here.
            if (g_gc_in_whole) gc_span(g_gc_in_whole, false, now);
            g_gc_whole_us = now;
            gc_span(g_gc_in_whole, true, now);
            break;
        case kGcEnd:
            if (g_gc_in_whole) {
                const SceInt64 us = now - g_gc_whole_us;
                g_gc.whole++;
                g_gc.whole_us += uint64_t(us);
                if (g_gc_ms.size() < kGcKept) g_gc_ms.push_back(float(us) / 1000.0f);
                gc_span(g_gc_in_whole, false, now);
            }
            break;
        case kGcMarkEnd:
            g_gc.collections++;
            g_gc_mark_end_count.fetch_add(1, std::memory_order_release);
            break;
        case kGcReclaimStart:
            gc_span(g_gc_in_reclaim, true, now);
            break;
        case kGcReclaimEnd:
            gc_span(g_gc_in_reclaim, false, now);
            break;
        case kGcPreStopWorld:
            g_gc_stop_us = now;
            radical_gc_retry_stats(&g_gc_stop_retries0, &g_gc_stop_retry_us0);
            gc_span(g_gc_in_stop, true, now);
            break;
        case kGcPostStartWorld:
            if (g_gc_in_stop) {
                // A stop whose thread-context read failed resumed every thread, waited 1 ms and tried again
                // (vita_platform.inc): that time is counted apart, as retries, not as the world stopped.
                unsigned long retries = 0;
                unsigned long long retry_us = 0;
                radical_gc_retry_stats(&retries, &retry_us);
                const SceInt64 wasted = SceInt64(retry_us - g_gc_stop_retry_us0);
                g_gc.stop_retries += uint32_t(retries - g_gc_stop_retries0);
                g_gc.stop_retry_us += uint64_t(wasted);
                const SceInt64 us = std::max<SceInt64>(0, now - g_gc_stop_us - wasted);
                g_gc.pauses++;
                g_gc.pause_us += uint64_t(us);
                g_gc.row_pause_max_us = std::max(g_gc.row_pause_max_us, uint32_t(us));
                if (g_gc_pause_ms.size() < kGcKept) g_gc_pause_ms.push_back(float(us) / 1000.0f);
                gc_span(g_gc_in_stop, false, now);
            }
            break;
        default:
            break;
    }
    if (g_gc_chained) g_gc_chained(event);
}

// The totals, as one moment's; the longest stop since the last call starts again.
// The allocation counter is read here too: GC_get_total_bytes sums two counters a collection moves bytes between, so
// only under the lock is it one moment's.
void* take_gc_totals_locked(void* out) {
    *static_cast<GcTotals*>(out) = g_gc;
    static_cast<GcTotals*>(out)->allocated = GC_get_total_bytes();
    g_gc.row_pause_max_us = 0;
    return nullptr;
}

GcTotals take_gc_totals() {
    GcTotals t;
    if (g_gc_timed) GC_call_with_alloc_lock(take_gc_totals_locked, &t);
    return t;
}

// TEST-ONLY controls (the call harness, CDRAM ballast and cap) work only in a VPK built with them
// (tools/recovered/build.py --vita-test-controls, hosts/vita/game.cmake RADICAL_VITA_TEST_CONTROLS). A release VPK
// drops them from run.txt and says so: a run.txt a test left behind can't redirect a player's saves or take GPU memory.
#ifndef RADICAL_VITA_TEST_CONTROLS
#define RADICAL_VITA_TEST_CONTROLS 0
#endif
constexpr bool kTestControls = RADICAL_VITA_TEST_CONTROLS != 0;
bool is_test_control(const std::string& env_line) {
    static const char* const names[] = {"RADICAL_TEST_CALLS=", "RADICAL_TEST_CALLS_ALLOW=",
                                        "RADICAL_VITA_CDRAM_BALLAST_MIB=", "RADICAL_VITA_GXM_CDRAM_CAP_MIB="};
    for (const char* n : names)
        if (env_line.compare(0, std::strlen(n), n) == 0) return true;
    return false;
}

// RADICAL_GC_VERIFY_ROOTS=1: at every finished mark, the data segment outside the registered roots (dn2cpp_roots) is
// scanned for references to objects the mark left unmarked (runtime/dn2cpp/gc/roots_verify.inc).
void verify_roots() {
    const char* e = std::getenv("RADICAL_GC_VERIFY_ROOTS");
    if (!e || !*e || std::strcmp(e, "0") == 0) return;
    uintptr_t lo = 0, hi = 0;
    dn2cpp_vita_data_segment(&lo, &hi);
    radical_gc_verify_roots_start(reinterpret_cast<void*>(lo), reinterpret_cast<void*>(hi), &__start_dn2cpp_roots,
                                  &__stop_dn2cpp_roots, [](const char* line) { RLOG_NOWAIT("gc", "verify roots: %s", line); });
    RLOG("gc", "verify roots: on: the data segment [%p, %p) less dn2cpp_roots [%p, %p), at every finished mark",
         reinterpret_cast<void*>(lo), reinterpret_cast<void*>(hi), static_cast<void*>(&__start_dn2cpp_roots),
         static_cast<void*>(&__stop_dn2cpp_roots));
}

// After il2cpp_init: the GC's mode, as the runtime chose it (hosts/vita/game.cmake; DN2CPP_GC_INCREMENTAL overrides).
void log_gc_mode() {
    if (GC_is_incremental_mode())
        RLOG("gc", "GC: incremental (a collection marks in steps), time slice %ld ms", (long)GC_get_time_limit());
    else
        RLOG("gc", "GC: a collection stops the world for its whole mark");
}

// Adaptive Boehm GC free_space_divisor (RADICAL_VITA_GC_FREE_SPACE_DIVISOR):
//   unset / "auto": adjusts based on kernel USER_RW free RAM via radical_vita_gc_free_space_divisor(),
//                   checked safely on the main thread (outside GC_allocate_lock) at startup,
//                   post-engine-init, whenever on_gc_event(kGcMarkEnd) advances g_gc_mark_end_count,
//                   or every 30 frames.
//   1..64         : pins GC_free_space_divisor at startup and skips adaptive updates.
// Reads and writes of GC_free_space_divisor run under GC_call_with_alloc_lock().
bool g_gc_divisor_adaptive = false;
unsigned long g_gc_divisor_current = 0;
uint32_t g_gc_divisor_last_mark_count = 0;

void* gc_get_divisor_locked(void* out) {
    *static_cast<unsigned long*>(out) = GC_get_free_space_divisor();
    return nullptr;
}

void* gc_set_divisor_locked(void* arg) {
    GC_set_free_space_divisor(*static_cast<const unsigned long*>(arg));
    return nullptr;
}

unsigned long get_gc_free_space_divisor_locked() {
    unsigned long value = 0;
    GC_call_with_alloc_lock(gc_get_divisor_locked, &value);
    return value;
}

void set_gc_free_space_divisor_locked(unsigned long target) {
    GC_call_with_alloc_lock(gc_set_divisor_locked, &target);
}

void apply_adaptive_gc_divisor(bool log_always) {
    const size_t free_user = vita_gc_free_kernel_bytes();
    const unsigned long target = radical_vita_gc_free_space_divisor(free_user);
    const unsigned long prev = g_gc_divisor_current;
    if (target != prev || log_always) {
        set_gc_free_space_divisor_locked(target);
        g_gc_divisor_current = target;
        if (log_always) {
            RLOG("gc", "GC free_space_divisor: %lu (auto; kernel user free %.1f MiB)",
                 target, mib(double(free_user)));
        } else {
            RLOG("gc", "GC free_space_divisor: %lu -> %lu (auto; kernel user free %.1f MiB)",
                 prev, target, mib(double(free_user)));
        }
    }
}

void init_gc_free_space_divisor() {
    g_gc_divisor_last_mark_count = g_gc_mark_end_count.load(std::memory_order_acquire);
    g_gc_divisor_current = get_gc_free_space_divisor_locked();
    const char* e = std::getenv("RADICAL_VITA_GC_FREE_SPACE_DIVISOR");
    unsigned long v = 0;
    const int parsed = radical_vita_parse_gc_divisor(e, &v);
    if (parsed == RADICAL_VITA_GC_DIVISOR_AUTO) {
        g_gc_divisor_adaptive = true;
        apply_adaptive_gc_divisor(/*log_always=*/true);
        return;
    }
    if (parsed != RADICAL_VITA_GC_DIVISOR_PINNED) {
        RWARN("gc",
              "RADICAL_VITA_GC_FREE_SPACE_DIVISOR=%s invalid (expected \"auto\" or integer in %lu..%lu); using auto",
              e ? e : "", RADICAL_VITA_GC_DIVISOR_MIN, RADICAL_VITA_GC_DIVISOR_MAX);
        g_gc_divisor_adaptive = true;
        apply_adaptive_gc_divisor(/*log_always=*/true);
        return;
    }
    g_gc_divisor_adaptive = false;
    set_gc_free_space_divisor_locked(v);
    g_gc_divisor_current = v;
    RLOG("gc", "GC free_space_divisor: %lu (pinned via RADICAL_VITA_GC_FREE_SPACE_DIVISOR)", v);
}

void update_gc_divisor_for_free_ram(int frame, bool force = false) {
    if (!g_gc_divisor_adaptive) return;
    const uint32_t mark_count = g_gc_mark_end_count.load(std::memory_order_acquire);
    const bool gc_advanced = (mark_count != g_gc_divisor_last_mark_count);
    if (!force && !gc_advanced && (frame % 30) != 0) return;
    g_gc_divisor_last_mark_count = mark_count;
    apply_adaptive_gc_divisor(/*log_always=*/false);
}

// RADICAL_GC_PROFILE=1 or 2: each stop of the world timed in its phases (runtime/dn2cpp/gc/vita_gc_profile.h), logged
// at the end of the run.
int g_gc_profile = 0;

void time_gc() {
    g_gc_ms.reserve(kGcKept);
    g_gc_pause_ms.reserve(kGcKept);
    g_gc_chained = GC_get_on_collection_event();
    GC_set_on_collection_event(on_gc_event);
    g_gc_timed = true;
    if (const char* e = std::getenv("RADICAL_GC_PROFILE"); e && *e) {
        const int mode = std::atoi(e);
        if (mode >= 1 && mode <= 2) {
            g_gc_profile = mode;
            radical_gc_profile_set(mode);
            RLOG("gc", "stop profile on: mode %d (%s)", mode,
                 mode == 2 ? "the mark stack emptied at each phase's end" : "times at the phases' edges");
        } else {
            RWARN("gc", "RADICAL_GC_PROFILE=%s: not 1 or 2; no stop profile", e);
        }
    }
}

struct GcProfileCopy {
    std::vector<RadicalGcStopProfile> stops;
    RadicalGcProfileSummary summary{};
};

void* copy_gc_profile(void* out) {
    auto& c = *static_cast<GcProfileCopy*>(out);
    const unsigned n = std::min<unsigned>(radical_gc_profile_count(), unsigned(c.stops.capacity()));
    for (unsigned i = 0; i < n; i++) {
        RadicalGcStopProfile r;
        if (radical_gc_profile_get(i, &r)) c.stops.push_back(r);
    }
    radical_gc_profile_summary(&c.summary);
    return nullptr;
}

unsigned stop_total_us(const RadicalGcStopProfile& r) {
    return r.suspend_us + r.fence_us + r.dirty_us + r.roots_us + r.stacks_us + r.rest_us + r.resume_us;
}

void log_gc_stop(const char* label, size_t i, const RadicalGcStopProfile& r) {
    RLOG("gc", "%s %zu at %.3f s: %.2f %.2f %.2f %.2f %.2f %.2f [%.2f] %.2f = %.2f; %u pages, %u KiB, %u KiB, %u, "
         "%s%s%s%s", label, i, double(r.at_us) / 1e6, r.suspend_us / 1000.0, r.fence_us / 1000.0, r.dirty_us / 1000.0,
         r.roots_us / 1000.0, r.stacks_us / 1000.0, r.rest_us / 1000.0, r.ephemeron_us / 1000.0, r.resume_us / 1000.0,
         stop_total_us(r) / 1000.0, r.dirty_pages, r.static_root_bytes / 1024, r.stack_bytes / 1024,
         r.mark_stack_entries, (r.flags & RADICAL_GC_PROFILE_FINISHED) ? "finished" : "abandoned",
         (r.flags & RADICAL_GC_PROFILE_ROOTS) ? " roots" : "", (r.flags & RADICAL_GC_PROFILE_FULL) ? " full" : "",
         (r.flags & RADICAL_GC_PROFILE_STACK_GREW) ? " stack-grew" : "");
}

// One line a stop kept (the run's first RADICAL_GC_PROFILE_KEPT): its phases in ms, then what it scanned. Then every
// stop's sums, and the longest stop, whether kept or not.
void log_gc_profile() {
    if (!g_gc_profile) return;
    GcProfileCopy c;
    c.stops.reserve(RADICAL_GC_PROFILE_KEPT);
    GC_call_with_alloc_lock(copy_gc_profile, &c);
    const RadicalGcProfileSummary& s = c.summary;
    RLOG("gc", "stop profile, mode %d: %u stops, the first %zu listed, %u not listed (ms: suspend fence dirty roots "
         "stacks rest [ephemerons] resume = total; dirty pages, static roots KiB, stacks KiB, mark stack entries at "
         "the end, flags)", g_gc_profile, s.stops, c.stops.size(), s.stops - unsigned(c.stops.size()));
    for (size_t i = 0; i < c.stops.size(); i++) log_gc_stop("stop", i, c.stops[i]);
    const unsigned long long total =
        s.suspend_us + s.fence_us + s.dirty_us + s.roots_us + s.stacks_us + s.rest_us + s.resume_us;
    RLOG("gc", "stop profile, all %u stops: %.2f %.2f %.2f %.2f %.2f %.2f [%.2f] %.2f = %.2f ms; %u finished a mark, "
         "%u with stack-grew", s.stops, s.suspend_us / 1000.0, s.fence_us / 1000.0, s.dirty_us / 1000.0,
         s.roots_us / 1000.0, s.stacks_us / 1000.0, s.rest_us / 1000.0, s.ephemeron_us / 1000.0, s.resume_us / 1000.0,
         total / 1000.0, s.finished, s.stack_grew);
    if (s.stops) log_gc_stop("longest: stop", s.worst_index, s.worst);
}

struct GcCopy {
    GcTotals totals;
    std::vector<float> ms, pause_ms;  // reserved to kGcKept before the copy, so it doesn't allocate under the lock
};

void* copy_gc(void* out) {
    GcCopy& c = *static_cast<GcCopy*>(out);
    c.totals = g_gc;
    c.totals.allocated = GC_get_total_bytes();
    c.ms.assign(g_gc_ms.begin(), g_gc_ms.end());
    c.pause_ms.assign(g_gc_pause_ms.begin(), g_gc_pause_ms.end());
    return nullptr;
}

// Nearest rank on a sorted vector, as frames.py and the log's other quantiles.
double quantile_of_sorted(const std::vector<float>& v, double q) {
    if (v.empty()) return 0.0;
    return double(v[size_t(q * double(v.size() - 1) + 0.5)]);
}

gc::SliceFigures drain_gc_slices() {
    const gc::SliceFigures slices = gc::take_slices();
    g_gc_slice_ms += slices.seconds * 1000.0;
    g_gc_busy_slices += slices.busy_slices;
    g_gc_disabled_slices += slices.disabled_slices;
    return slices;
}

void log_gc() {
    if (!g_gc_timed) return;
    drain_gc_slices();
    GcCopy c;
    c.ms.reserve(kGcKept);
    c.pause_ms.reserve(kGcKept);
    GC_call_with_alloc_lock(copy_gc, &c);
    std::sort(c.ms.begin(), c.ms.end());
    std::sort(c.pause_ms.begin(), c.pause_ms.end());
    RLOG("gc", "%u collections, the collector's own time %.1f ms in all; %u run whole, %.1f ms in all, each p50 %.2f / "
         "p90 %.2f / max %.2f ms; the world stopped %u times, %.1f ms in all, each p50 %.2f / p90 %.2f / max %.2f ms; "
         "%u stop attempts failed and were retried, %.1f ms with the world running; frame slices %.1f ms in all, %d "
         "with a collection in progress, %d with the GC disabled; %.1f MiB allocated in all",
         unsigned(c.totals.collections), double(c.totals.busy_us) / 1000.0, unsigned(c.totals.whole),
         double(c.totals.whole_us) / 1000.0, quantile_of_sorted(c.ms, 0.5), quantile_of_sorted(c.ms, 0.9),
         quantile_of_sorted(c.ms, 1.0), unsigned(c.totals.pauses), double(c.totals.pause_us) / 1000.0,
         quantile_of_sorted(c.pause_ms, 0.5), quantile_of_sorted(c.pause_ms, 0.9),
         quantile_of_sorted(c.pause_ms, 1.0), unsigned(c.totals.stop_retries),
         double(c.totals.stop_retry_us) / 1000.0, g_gc_slice_ms, g_gc_busy_slices, g_gc_disabled_slices,
         mib(double(c.totals.allocated)));
    // Each GC handle is a root every stop of the world scans again; the table's wrappers aren't (managed.cpp).
    const managed::WrapperCounts w = managed::wrapper_counts();
    RLOG("gc", "wrappers: %u held by the keep-alive table (%u slots made); %u GC handles for them (icall returns), %u "
         "of them holding a wrapper the full table couldn't; %llu wrappers and %llu handles made in all",
         unsigned(w.kept), unsigned(w.slots), unsigned(w.handles), unsigned(w.table_full),
         (unsigned long long)w.wrappers_made, (unsigned long long)w.handles_made);
}

// The CPU and GPU clocks. An app starts at the system's defaults (CPU 333 MHz, GPU 111 MHz on a console); the game
// asks for the highest an app may set, as the Vita's ports do, unless RADICAL_VITA_CLOCKS=system. Each setter's result
// and what the clock reads back are logged. The bus clock is only read: no hardware test has shown that setting it
// does anything (it reads 222 MHz before and after). A suspend and resume can put the system's clocks back, so the
// resume watch (watch_resume) applies them again; with RADICAL_VITA_CLOCKS=system it only logs what they read.
constexpr int kCpuMHz = 444, kGpuMHz = 222, kGpuXbarMHz = 166;
bool g_system_clocks = false;
int g_gpu_mhz = kGpuMHz;

void apply_clocks(const char* when) {
    if (g_system_clocks) {
        RLOG("host", "clocks (%s): the system's, RADICAL_VITA_CLOCKS=system: CPU %d MHz, bus %d MHz, GPU %d MHz, GPU "
             "crossbar %d MHz", when, scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(),
             scePowerGetGpuClockFrequency(), scePowerGetGpuXbarClockFrequency());
        return;
    }
    const int r_cpu = scePowerSetArmClockFrequency(kCpuMHz);
    const int r_gpu = scePowerSetGpuClockFrequency(g_gpu_mhz);
    const int r_xbar = scePowerSetGpuXbarClockFrequency(kGpuXbarMHz);
    const int cpu = scePowerGetArmClockFrequency(), gpu = scePowerGetGpuClockFrequency();
    const int xbar = scePowerGetGpuXbarClockFrequency(), bus = scePowerGetBusClockFrequency();
    const bool ok = r_cpu >= 0 && r_gpu >= 0 && r_xbar >= 0 && cpu == kCpuMHz && gpu == g_gpu_mhz && xbar == kGpuXbarMHz;
    if (ok) {
        RLOG("host", "clocks (%s): CPU %d MHz set (0x%08X), reads %d; GPU %d MHz set (0x%08X), reads %d; GPU crossbar %d "
             "MHz set (0x%08X), reads %d; bus reads %d MHz (not set)", when, kCpuMHz, unsigned(r_cpu), cpu, g_gpu_mhz,
             unsigned(r_gpu), gpu, kGpuXbarMHz, unsigned(r_xbar), xbar, bus);
    } else {
        RWARN("host", "clocks (%s): not all as asked: CPU %d MHz set (0x%08X), reads %d; GPU %d MHz set (0x%08X), reads "
              "%d; GPU crossbar %d MHz set (0x%08X), reads %d; bus reads %d MHz (not set)", when, kCpuMHz,
              unsigned(r_cpu), cpu, g_gpu_mhz, unsigned(r_gpu), gpu, kGpuXbarMHz, unsigned(r_xbar), xbar, bus);
    }
}

void set_clocks() {
    const char* e = std::getenv("RADICAL_VITA_CLOCKS");
    g_system_clocks = e && std::strcmp(e, "system") == 0;
    if (const char* gm = std::getenv("RADICAL_VITA_GPU_MHZ"); gm && gm[0]) {
        char* end = nullptr;
        const long v = std::strtol(gm, &end, 10);
        if (end != gm && *end == '\0' && v >= 41 && v <= 222) {
            g_gpu_mhz = int(v);
            RLOG("host", "RADICAL_VITA_GPU_MHZ=%d: overriding GPU clock (CPU stays %d MHz)", g_gpu_mhz, kCpuMHz);
        } else {
            RWARN("host", "RADICAL_VITA_GPU_MHZ=%s ignored (expected 41..222)", gm);
        }
    }
    apply_clocks("start");
}

// --- The stall watchdog -------------------------------------------------------------------------
// A console has no debugger, and a game thread that stops finishing frames (a loop, or a wait that never ends) leaves
// nothing useful in radical.log: its last lines say what happened before, not where the thread is. When no frame has
// begun for RADICAL_STALL_SECONDS (default 15; 0: off), the resume watch suspends the game thread as the GC does
// (SCE_KERNEL_THREAD_ATTR_VM, runtime/dn2cpp/gc/vita_platform.inc), reads its registers, copies the top of its stack,
// resumes it, and appends to <out>/stall.txt: pc, lr, sp, r0-r12 and the stack's words that point into the eboot's
// code, as offsets from its text segment (radical.log's "eboot text segment" line; the build's .map names the
// functions). Every 5 s, at most 8 times a stall; stall.txt stops at 256 KiB.
// The snapshot is taken only while this thread holds the GC's allocation lock, taken only if free
// (radical_gc_try_hold): a collection stops the world under it, so the watchdog never suspends or resumes a thread the
// collector stopped, and no collection starts meanwhile. A thread stuck holding that lock (a collection or an
// allocation that never ends) gets a line saying so instead, after 5 s of trying.
// The stalled thread may hold the C heap's lock or the log's: nothing here allocates, takes a lock it could hold, or
// waits for the log. The text goes into static buffers (integers only), the file is written with sceIo, and the log
// gets a copy through RLOG_NOWAIT, which drops it rather than wait.
extern "C" {
struct RadicalStallCpu {
    SceSize size;
    SceUInt32 cpsr;
    SceUInt32 reg[16];
    SceUInt32 tpidrurw, teehbr, sb, st;
};
struct RadicalStallVfp {
    SceSize size;
    SceUInt32 fpscr;
    SceUInt32 reg[64];
};
int sceKernelSuspendThreadForVM(SceUID thid);
int sceKernelResumeThreadForVM(SceUID thid);
int sceKernelGetThreadContextForVM(SceUID thid, RadicalStallCpu* cpu, RadicalStallVfp* vfp);
int radical_gc_try_hold(void);  // runtime/dn2cpp/gc/vita_platform.inc
void radical_gc_unhold(void);
}

constexpr SceOff kStallFileCap = 256 * 1024;  // stall.txt's size at most
std::atomic<int> g_stall_frame{-1};           // the frame begun last; -1 before the first and after the last
std::atomic<uint64_t> g_stall_frame_us{0};    // when (sceKernelGetProcessTimeWide)
std::atomic<int> g_stall_thread{-1};          // the game thread, from its first frame
uintptr_t g_text_base = 0, g_text_size = 0;   // the eboot's text segment
double g_stall_seconds = 15;
char g_stall_path[256];                       // <out>/stall.txt, made before the watch starts

void note_frame_begun(int frame) {
    if (g_stall_thread.load(std::memory_order_relaxed) < 0) g_stall_thread.store(sceKernelGetThreadId());
    g_stall_frame_us.store(sceKernelGetProcessTimeWide(), std::memory_order_release);
    g_stall_frame.store(frame, std::memory_order_release);
}

// Appends n bytes to stall.txt unless that takes it past kStallFileCap (it keeps what earlier launches wrote).
void append_stall(const char* text, int n) {
    static bool full = false;
    if (full || n <= 0 || !g_stall_path[0]) return;
    const SceUID fd = sceIoOpen(g_stall_path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0) return;
    const SceOff size = sceIoLseek(fd, 0, SCE_SEEK_END);
    if (size >= 0 && size + n <= kStallFileCap) sceIoWrite(fd, text, SceSize(n));
    else full = true;
    sceIoClose(fd);
}

// The resume watch's thread, every 500 ms.
void check_stall() {
    static int reported_frame = -1, reports = 0, busy_ticks = 0;
    static uint64_t last_us = 0;
    static RadicalStallCpu cpu;
    static RadicalStallVfp vfp;
    static uint32_t stack[2048];
    static char text[8192];
    if (g_stall_seconds <= 0) return;
    const SceUID thread = g_stall_thread.load(std::memory_order_relaxed);
    const int frame = g_stall_frame.load(std::memory_order_acquire);
    const uint64_t begun = g_stall_frame_us.load(std::memory_order_acquire);
    const uint64_t now = sceKernelGetProcessTimeWide();
    // A frame begun between the reads (frame and begun from different frames, or begun after now) is no stall.
    if (frame < 0 || thread < 0 || frame != g_stall_frame.load(std::memory_order_acquire) || begun >= now) return;
    const uint64_t since = now - begun;
    if (since < uint64_t(g_stall_seconds * 1e6)) return;
    if (frame != reported_frame) reported_frame = frame, reports = 0, busy_ticks = 0;
    if (reports >= 8 || (reports > 0 && now - last_us < 5000000)) return;
    const auto in_text = [](uint32_t a) { return a >= g_text_base && a < g_text_base + g_text_size; };
    const auto off = [&](uint32_t a) { return in_text(a) ? unsigned(a - g_text_base) : 0u; };
    const auto put = [](int n, const char* fmt, auto... args) {  // snprintf into text[n..], n stays within it
        if (n >= int(sizeof text) - 1) return n;
        const int w = std::snprintf(text + n, sizeof text - size_t(n), fmt, args...);
        return w < 0 ? n : std::min(n + w, int(sizeof text) - 1);
    };
    int n = put(0, "stall: frame %d begun %u ms ago, thread 0x%08X: ", frame, unsigned(since / 1000), unsigned(thread));
    if (!radical_gc_try_hold()) {
        // A collection (or an allocation) holds the GC's lock: try again at the next tick, and say so after 5 s.
        if (++busy_ticks < 10) return;
        busy_ticks = 0;
        reports++;
        last_us = now;
        n = put(n, "(report %d) no snapshot: the GC's allocation lock has been held for 5 s (a collection, or an "
                   "allocation, that doesn't end)\n", reports);
    } else {
        busy_ticks = 0;
        reports++;
        last_us = now;
        std::memset(&cpu, 0, sizeof cpu);
        cpu.size = sizeof cpu;
        std::memset(&vfp, 0, sizeof vfp);
        vfp.size = sizeof vfp;
        size_t words = 0;
        const int rs = sceKernelSuspendThreadForVM(thread);
        int rc = rs, rr = 0;
        if (rs >= 0) {
            rc = sceKernelGetThreadContextForVM(thread, &cpu, &vfp);
            const uintptr_t sp = cpu.reg[13], lo = std::min(cpu.sb, cpu.st), hi = std::max(cpu.sb, cpu.st);
            if (rc >= 0 && lo && sp >= lo && sp < hi) {
                words = std::min<size_t>((hi - sp) / 4, sizeof stack / 4);
                std::memcpy(stack, reinterpret_cast<const void*>(sp), words * 4);
            }
            rr = sceKernelResumeThreadForVM(thread);
        }
        radical_gc_unhold();
        n = put(n, "(report %d) ", reports);
        if (rs < 0 || rc < 0) {
            n = put(n, "suspend 0x%08X, context 0x%08X", unsigned(rs), unsigned(rc));
        } else {
            const uint32_t pc = cpu.reg[15], lr = cpu.reg[14] & ~1u;
            n = put(n, "pc 0x%08X (text+0x%X) lr 0x%08X (text+0x%X) sp 0x%08X cpsr 0x%08X; r0-r12", unsigned(pc),
                    off(pc), unsigned(lr), off(lr), unsigned(cpu.reg[13]), unsigned(cpu.cpsr));
            for (int i = 0; i < 13; i++) n = put(n, " %08X", unsigned(cpu.reg[i]));
            n = put(n, "; code addresses on the stack (text+, of %u words):", unsigned(words));
            int shown = 0;
            for (size_t i = 0; i < words && shown < 64; i++)
                if (in_text(stack[i] & ~1u)) {
                    n = put(n, " [%u]0x%X", unsigned(i), off(stack[i] & ~1u));
                    shown++;
                }
        }
        if (rr < 0) n = put(n, "; RESUME FAILED 0x%08X: the game thread may stay suspended", unsigned(rr));
        n = put(n, "\n");
    }
    append_stall(text, n);
    sceClibPrintf("radical_vita_game: %s", text);
    RLOG_NOWAIT("host", "%.*s", n > 0 && text[n - 1] == '\n' ? n - 1 : n, text);
}

platform::NativeThread g_resume_thread;
std::atomic<bool> g_resume_stop{false};
std::atomic<bool> g_power_suspended{false};
bool g_prevent_auto_suspend = true;

// ScePower's notifications: a system resume (SCE_POWER_CB_SYSTEM_RESUME, or the one after it) applies the clocks again.
// Every notification is logged, so a run shows what the console sent.
int on_power(int, int, int info, void*) {
    if (g_resume_stop.load(std::memory_order_acquire)) return 0;
    RLOG("host", "power notification 0x%08X", unsigned(info));
    if (info & (SCE_POWER_CB_SYSTEM_SUSPEND | SCE_POWER_CB_APP_SUSPEND)) {
        g_power_suspended.store(true, std::memory_order_release);
        trophy::set_suspended(true);
    }
    // Flush buffered frames.tsv rows and log before the OS suspends or terminates the app
    // (including PS-button LiveArea suspend, reported as bit 0x20000000 on Vita hardware).
    if (info & (SCE_POWER_CB_SYSTEM_SUSPEND | SCE_POWER_CB_APP_SUSPEND | 0x20000000)) {
        player::stats::flush();
        log_flush();
    }
    if (info & (SCE_POWER_CB_SYSTEM_RESUME | SCE_POWER_CB_AFTER_SYSTEM_RESUME | SCE_POWER_CB_APP_RESUME)) {
        g_power_suspended.store(false, std::memory_order_release);
        trophy::set_suspended(false);
    }
    if (info & (SCE_POWER_CB_SYSTEM_RESUME | SCE_POWER_CB_AFTER_SYSTEM_RESUME)) apply_clocks("resumed: power callback");
    return 0;
}

// The resume watch: a native engine thread (never runs managed code and is not registered with the GC, so
// it doesn't need SCE_KERNEL_THREAD_ATTR_VM or a 256 KiB stack) that holds the power callback (callbacks run
// on the thread that made them, while it waits with CB), polls AppMgr's system events, whose
// SCE_APPMGR_SYSTEMEVENT_ON_RESUME comes when the app is resumed from the LiveArea, and periodically
// issues sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND) while active so long loading
// screens, cutscenes, or unattended runs don't trigger OS auto-suspend (while preserving OLED dimming
// and --screen off). Either resume event applies the clocks again. Stopped and joined before log_close().
void watch_resume() {
    const SceUID cb = sceKernelCreateCallback("radical_power", 0, on_power, nullptr);
    const int r = cb < 0 ? cb : scePowerRegisterCallback(cb);
    RLOG("host", "resume watch: power callback %s (0x%08X); AppMgr's resume event polled every 500 ms",
         r >= 0 ? "registered" : "NOT registered", unsigned(r));
    uint64_t last_power_tick_us = 0;
    bool power_tick_warned = false;
    int ticks = 0;
    while (!g_resume_stop.load(std::memory_order_acquire)) {
        sceKernelDelayThreadCB(50 * 1000);
        if (g_resume_stop.load(std::memory_order_acquire)) break;
        if (++ticks < 10) continue;
        ticks = 0;
        check_stall();
        for (int i = 0; i < 4; i++) {
            SceAppMgrSystemEvent ev;
            std::memset(&ev, 0, sizeof ev);
            if (sceAppMgrReceiveSystemEvent(&ev) < 0) break;
            RLOG("host", "AppMgr system event 0x%08X", unsigned(ev.systemEvent));
            if (ev.systemEvent == SCE_APPMGR_SYSTEMEVENT_ON_RESUME) {
                g_power_suspended.store(false, std::memory_order_release);
                trophy::set_suspended(false);
                apply_clocks("resumed: AppMgr event");
            }
        }
        // Only disable auto-suspend (never DEFAULT / DISABLE_OLED_OFF / DISABLE_OLED_DIMMING)
        // so OLED dimming and --screen off remain intact.
        const uint64_t now_us = uint64_t(sceKernelGetProcessTimeWide());
        if (vita::power_tick::should_tick(g_prevent_auto_suspend,
                                          g_power_suspended.load(std::memory_order_acquire),
                                          now_us, last_power_tick_us)) {
            const int tr = sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND);
            if (tr < 0 && !power_tick_warned) {
                power_tick_warned = true;
                RWARN("host", "sceKernelPowerTick(DISABLE_AUTO_SUSPEND) failed: 0x%08X", unsigned(tr));
            }
            last_power_tick_us = now_us;
        }
    }
    if (r >= 0) scePowerUnregisterCallback(cb);
    if (cb >= 0) sceKernelDeleteCallback(cb);
}

void start_resume_watch() {
    if (const char* e = std::getenv("RADICAL_STALL_SECONDS"); e && *e) g_stall_seconds = std::atof(e);
    std::snprintf(g_stall_path, sizeof g_stall_path, "%s/stall.txt", g_out.c_str());
    const char* prevent_env = std::getenv("RADICAL_VITA_PREVENT_AUTO_SUSPEND");
    const vita::power_tick::ParseResult prevent_cfg = vita::power_tick::parse_env(prevent_env);
    g_prevent_auto_suspend = prevent_cfg.enabled;
    if (!prevent_cfg.valid) {
        RWARN("host",
              "RADICAL_VITA_PREVENT_AUTO_SUSPEND=%s invalid (expected 0/false/off or 1/true/on); using default enabled",
              prevent_env ? prevent_env : "");
    }
    RLOG("host", "auto-suspend prevention: %s (%s)",
         g_prevent_auto_suspend ? "enabled" : "disabled",
         prevent_cfg.valid && prevent_cfg.explicit_value ? "RADICAL_VITA_PREVENT_AUTO_SUSPEND" : "default");
    g_power_suspended.store(false, std::memory_order_release);
    g_resume_stop.store(false, std::memory_order_release);
    if (!g_resume_thread.start("radical_resume", watch_resume, 64 * 1024, platform::NativeThread::Priority::Normal,
                               platform::NativeThread::Affinity::Core1))
        RWARN("host", "resume watch: thread start failed");
}

void stop_resume_watch() {
    g_resume_stop.store(true, std::memory_order_release);
    g_resume_thread.join();
}

// What the screen showed over the run (gxm::take_display_figures, frames.tsv's disp_ columns), for the end's line.
uint64_t g_disp_flips = 0, g_disp_vblanks = 0, g_disp_missed = 0, g_disp_lost = 0;
double g_disp_max_ms = 0;

gfx::gxm::DisplayFigures drain_display_figures() {
    const gfx::gxm::DisplayFigures disp = gfx::gxm::take_display_figures();
    g_disp_flips += disp.flips;
    g_disp_vblanks += disp.vblanks;
    g_disp_missed += disp.missed_vblanks;
    g_disp_lost += disp.flips_lost;
    g_disp_max_ms = std::max(g_disp_max_ms, disp.max_interval_ms);
    return disp;
}

void log_display() {
    drain_display_figures();
    if (!g_disp_flips) return;
    const double minutes = double(g_disp_vblanks) / 59.94 / 60.0;
    RLOG("host", "display: %llu flips over %llu vblanks; %llu vblanks repeated a frame (%.1f dropped frames a minute); "
         "the longest frame on screen %.1f ms%s",
         (unsigned long long)g_disp_flips, (unsigned long long)g_disp_vblanks, (unsigned long long)g_disp_missed,
         minutes > 0 ? double(g_disp_missed) / minutes : 0.0, g_disp_max_ms,
         g_disp_lost ? (", " + std::to_string(g_disp_lost) + " flips not recorded").c_str() : "");
}

// Hardware performance telemetry collected directly in user mode (sceKernelGetSystemInfo per-core idle clocks,
// scePowerGet*ClockFrequency, scePowerGetBattery*): sampled at 500 ms for CPU load and 5 s for battery so frames.tsv
// rows pay no per-frame I2C/syscall overhead, and summarized at run end in radical.log even without vitacompanion perf.
struct VitaPerfState {
    bool cpu_ready = false;
    bool is_pstv = false;
    SceUInt64 start_us = 0;
    SceUInt64 last_cpu_us = 0;
    SceUInt64 last_batt_us = 0;
    SceUInt64 start_idle[4] = {};
    SceUInt64 last_idle[4] = {};
    float cpu_pct[4] = {};
    float cpu_peak[4] = {};
    float batt_c = -1.0f;
};
VitaPerfState g_perf;

float cpu_load_pct(SceUInt64 idle_delta, SceUInt64 elapsed_us) {
    if (elapsed_us == 0) return 0.0f;
    const double busy = 100.0 - (double(idle_delta) * 100.0 / double(elapsed_us));
    return float(std::clamp(busy, 0.0, 100.0));
}

void sample_battery_now(SceUInt64 now) {
    g_perf.last_batt_us = now;
    if (g_perf.is_pstv) {
        g_perf.batt_c = -1.0f;
        return;
    }
    const int temp = scePowerGetBatteryTemp();
    g_perf.batt_c = temp > 0 ? float(temp) / 100.0f : -1.0f;
}

void init_perf_telemetry() {
    g_perf = VitaPerfState{};
    g_perf.is_pstv = sceKernelIsPSVitaTV() != 0;
    const SceUInt64 now = sceKernelGetProcessTimeWide();
    SceKernelSystemInfo info{};
    info.size = sizeof info;
    if (sceKernelGetSystemInfo(&info) >= 0) {
        g_perf.cpu_ready = true;
        g_perf.start_us = now;
        g_perf.last_cpu_us = now;
        for (int i = 0; i < 4; ++i) {
            g_perf.start_idle[i] = info.cpuInfo[i].idleClock;
            g_perf.last_idle[i] = info.cpuInfo[i].idleClock;
        }
    }
    sample_battery_now(now);
}

void sample_perf_telemetry() {
    const SceUInt64 now = sceKernelGetProcessTimeWide();
    if (g_perf.cpu_ready && now >= g_perf.last_cpu_us + 500000ULL) {
        SceKernelSystemInfo info{};
        info.size = sizeof info;
        if (sceKernelGetSystemInfo(&info) >= 0) {
            const SceUInt64 elapsed = now - g_perf.last_cpu_us;
            for (int i = 0; i < 4; ++i) {
                const SceUInt64 idle = info.cpuInfo[i].idleClock;
                const float pct = cpu_load_pct(idle >= g_perf.last_idle[i] ? idle - g_perf.last_idle[i] : 0, elapsed);
                g_perf.cpu_pct[i] = pct;
                if (pct > g_perf.cpu_peak[i]) g_perf.cpu_peak[i] = pct;
                g_perf.last_idle[i] = idle;
            }
            g_perf.last_cpu_us = now;
        }
    }
    if (now >= g_perf.last_batt_us + 5000000ULL) sample_battery_now(now);
}

void log_perf() {
    const int cpu_mhz = scePowerGetArmClockFrequency();
    const int bus_mhz = scePowerGetBusClockFrequency();
    const int gpu_mhz = scePowerGetGpuClockFrequency();
    const int xbar_mhz = scePowerGetGpuXbarClockFrequency();

    char cpu_buf[128] = "cpu_load unavailable";
    if (g_perf.cpu_ready) {
        const SceUInt64 now = sceKernelGetProcessTimeWide();
        SceKernelSystemInfo info{};
        info.size = sizeof info;
        if (sceKernelGetSystemInfo(&info) >= 0 && now > g_perf.start_us) {
            const SceUInt64 total = now - g_perf.start_us;
            float avg[4] = {};
            for (int i = 0; i < 4; ++i) {
                const SceUInt64 idle = info.cpuInfo[i].idleClock;
                avg[i] = cpu_load_pct(idle >= g_perf.start_idle[i] ? idle - g_perf.start_idle[i] : 0, total);
                if (avg[i] > g_perf.cpu_peak[i]) g_perf.cpu_peak[i] = avg[i];
            }
            std::snprintf(cpu_buf, sizeof cpu_buf,
                          "cpu_load avg %.0f%% %.0f%% %.0f%% %.0f%% (peak %.0f%% %.0f%% %.0f%% %.0f%%)",
                          avg[0], avg[1], avg[2], avg[3],
                          g_perf.cpu_peak[0], g_perf.cpu_peak[1], g_perf.cpu_peak[2], g_perf.cpu_peak[3]);
        }
    }

    char batt_buf[96];
    if (g_perf.is_pstv) {
        std::snprintf(batt_buf, sizeof batt_buf, "battery none");
    } else {
        const int pct = scePowerGetBatteryLifePercent();
        const int temp = scePowerGetBatteryTemp();
        const int mv = scePowerGetBatteryVolt();
        const bool chg = scePowerIsBatteryCharging() != 0;
        std::snprintf(batt_buf, sizeof batt_buf, "battery %d%% %.1fC %dmV%s",
                      pct, double(temp) / 100.0, mv, chg ? " charging" : "");
    }

    RLOG("host", "perf: clocks cpu=%d bus=%d gpu=%d gpu_xbar=%d MHz; %s; %s",
         cpu_mhz, bus_mhz, gpu_mhz, xbar_mhz, cpu_buf, batt_buf);
}

// The Vita's heaps, in every row of frames.tsv (player/stats.h), and the GC since the row before: the collections
// finished (gc_collections), the collector's own time (gc_ms) and the world stopped (gc_pause_ms), as on_gc_event
// counts them; the stops (gc_stops) and the longest (gc_stop_max_ms); the player's frame slice (gc_slice_ms,
// scripting/gc.h); and what managed code allocated (gc_alloc_kib, GC_get_total_bytes). The first row counts from the
// first frame's start, not from il2cpp_init.
void add_heap_columns() {
    player::stats::set_host_frame_begin([](int frame) {
        note_frame_begun(frame);  // the stall watchdog's clock
        gfx::gxm::take_frame_figures();  // the GXM columns cover the frame's work, as work_ms does
        update_gc_divisor_for_free_ram(frame);
        if (frame == 0) {
            g_gc_row = take_gc_totals();
            g_gc_alloc_row = g_gc_row.allocated;
            gc::take_slices();
            return;
        }
        // When frames.tsv is disabled, g_host_values doesn't run; drain the lightweight flip ring
        // (256 entries) and GC slice accumulators once per frame so end-of-run summaries stay exact
        // without paying for mallinfo(), kernel memory queries, or taking the GC alloc lock.
        if (!player::stats::frames_enabled()) {
            drain_gc_slices();
            drain_display_figures();
            sample_perf_telemetry();
        }
    });
    player::stats::set_host_columns(
        {"c_heap_used_mib", "c_heap_taken_mib", "gc_heap_mib", "cdram_used_mib", "lpddr_used_mib", "kernel_user_free_mib",
         "kernel_cdram_free_mib", "gc_collections", "gc_ms", "gc_pause_ms", "gc_stops", "gc_stop_max_ms", "gc_slice_ms",
         "gc_alloc_kib", "gpu_wait_ms", "gxm_blocks_made", "gxm_blocks_released", "gxm_block_ms", "gxm_clear_ms",
         "disp_flips", "disp_vblanks", "disp_missed", "disp_max_ms",
         "cpu0_pct", "cpu1_pct", "cpu2_pct", "cpu3_pct", "batt_c"},
        [](std::vector<float>& out) {
            sample_perf_telemetry();
            const auto mi = mallinfo();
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
            const GcTotals t = take_gc_totals();
            out.push_back(float(t.collections - g_gc_row.collections));
            out.push_back(float(double(t.busy_us - g_gc_row.busy_us) / 1000.0));
            out.push_back(float(double(t.pause_us - g_gc_row.pause_us) / 1000.0));
            out.push_back(float(t.pauses - g_gc_row.pauses));
            out.push_back(float(double(t.row_pause_max_us) / 1000.0));
            g_gc_row = t;
            const gc::SliceFigures slices = drain_gc_slices();
            out.push_back(float(slices.seconds * 1000.0));
            out.push_back(float(double(gc::counter_advance(g_gc_alloc_row, t.allocated)) / 1024.0));
            const gfx::gxm::FrameFigures gx = gfx::gxm::take_frame_figures();
            out.push_back(float(gx.gpu_wait_seconds * 1000.0));
            out.push_back(float(gx.blocks_made));
            out.push_back(float(gx.blocks_released));
            out.push_back(float(gx.block_seconds * 1000.0));
            out.push_back(float(gx.clear_seconds * 1000.0));
            const gfx::gxm::DisplayFigures disp = drain_display_figures();
            out.push_back(float(disp.flips));
            out.push_back(float(disp.vblanks));
            out.push_back(float(disp.missed_vblanks));
            out.push_back(float(disp.max_interval_ms));
            out.push_back(g_perf.cpu_pct[0]);
            out.push_back(g_perf.cpu_pct[1]);
            out.push_back(g_perf.cpu_pct[2]);
            out.push_back(g_perf.cpu_pct[3]);
            out.push_back(g_perf.batt_c);
        });
}

// The game port's texture pack (docs/texture-pack.md), opened before the first scene loads so that the game's
// LoadImage calls on its sources make stand-ins. Its pages' budget, unless texture_budget names one:
//   the CDRAM textures can still get once GXM is up (gfx::gxm::FreeMemory::cdram_for_textures: free in GXM's CDRAM
//   heap, plus the kernel's free CDRAM in whole heap blocks), less texture_reserve for what the game makes later (its
//   render targets and its other textures); render/texture_budget.h says what happens when little is left.
// With the auto budget the pages go in CDRAM. Other textures go to LPDDR when CDRAM is full, but LPDDR is the
// kernel's user memory, which the C heap's arena and the GC heap grow into, so pages there take it from the game: a
// page that finds no CDRAM goes to LPDDR only up to texture_slow and while the kernel keeps enough user memory free
// (texture_budget::slow_allows), and stays there while it is drawn; otherwise its draws use the fallback, its source
// decoded (texture_pack.h). And the game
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
    if (const char* e = std::getenv("RADICAL_TEXTURE_BUDGET"); e && *e) budget = e;
    if (const char* e = std::getenv("RADICAL_TEXTURE_RESERVE")) reserve = e;
    std::string preload = g_config.texture_preload;
    if (const char* e = std::getenv("RADICAL_TEXTURE_PRELOAD")) preload = e;
    std::string slow = g_config.texture_slow;
    if (const char* e = std::getenv("RADICAL_TEXTURE_SLOW")) slow = e;
    if (manifest.empty() || manifest == "none") {
        RLOG("host", "no texture pack (%s): sources the game decodes are decoded whole", manifest.empty() ? "none named" : where);
        return true;
    }
    if (!digest.empty() && (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)) {
        RERROR("host", "texture_pack_sha256 '%s': expected 64 lower-case hex digits", digest.c_str());
        return false;
    }
    if (!digest.empty() && data_pack_check::allow_mismatch_env()) {
        RWARN("host", "RADICAL_ALLOW_DATA_MISMATCH=1: bypassing texture_pack_sha256 check (%s...)",
              digest.substr(0, 16).c_str());
        digest.clear();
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
    uint64_t slow_mib = tb::kDefaultSlowMiB;
    if (!slow.empty() && !tb::parse_mib(slow, max, slow_mib, why)) {
        RERROR("host", "texture_slow: %s; expected a whole number of MiB, 0 to %llu", why.c_str(), (unsigned long long)max);
        return false;
    }
    if (!automatic && !slow.empty()) RWARN("host", "texture_slow is for the auto budget: texture_budget %s ignores it", budget.c_str());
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
              (reserve_given ? "reserve asked for" : "default reserve") +
              (slow_mib ? ", pages in CDRAM, or up to " + std::to_string(slow_mib) + " MiB of them in LPDDR when it is full"
                        : std::string(", pages in CDRAM only"));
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
    if (automatic) {
        options.slow_memory_bytes = size_t(slow_mib << 20);
        options.slow_memory_allows = [](size_t bytes) {
            gfx::gxm::collect_retired_memory();  // what the GPU is done with counts as free
            return tb::slow_allows(gfx::gxm::free_memory().kernel_user, bytes);
        };
    }
    options.manifest_sha256 = digest;
    options.preload_bytes = size_t(preload_mib << 20);
    options.cache_dir = g_out;
    double t0 = platform::now();
    if (!render::texture_pack::open(manifest, size_t(bytes), options)) {
        RERROR("host", "texture pack %s can't be opened (stage it with the game port's tool, or set texture_pack none)",
               manifest.c_str());
        return false;
    }
    RLOG("host", "texture pack open in %.0f ms", (platform::now() - t0) * 1000);
    if (bytes > 0) {
        // Pre-allocate shared CDRAM blocks up to the pack's budget now (startup) so mid-gameplay
        // page uploads don't stall for ~27 ms on sceKernelAllocMemBlock + sceGxmMapMemory.
        const double tw = platform::now();
        const size_t reserved = gfx::gxm::prewarm_cdram(size_t(bytes));
        RLOG("host", "CDRAM prewarmed to %.1f MiB in %.0f ms", mib(double(reserved)), (platform::now() - tw) * 1000);
    }
    return true;
}

// Pre-allocates shared GXM CDRAM and (opt-in) LPDDR heap blocks once at startup so mid-gameplay
// shared allocations (< 8 MiB CDRAM / < 2 MiB LPDDR) don't stall for 25-55 ms on
// sceKernelAllocMemBlock + sceGxmMapMemory. Requests at or above half a block use dedicated
// kernel blocks and bypass the shared heap. Respects kernel headroom and env overrides (0 disables).
// LPDDR defaults to 0 (opt-in via RADICAL_VITA_GXM_PREWARM_LPDDR_MIB) because GXM LPDDR shares the
// kernel user partition with Boehm GC, and empty GXM blocks are only reclaimed on a GXM allocation
// failure, not when Boehm GC grows its heap.
void prewarm_gxm_heaps() {
    constexpr size_t kCdramBlock = size_t(16) << 20;
    constexpr size_t kLpddrBlock = size_t(4) << 20;
    constexpr size_t kDefaultCdramMib = 48;
    constexpr size_t kDefaultLpddrMib = 0;
    constexpr size_t kKeepCdramFree = size_t(32) << 20;
    constexpr size_t kKeepUserFree = size_t(64) << 20;

    auto read_mib = [](const char* name, size_t fallback, size_t cap) -> size_t {
        const char* e = std::getenv(name);
        if (!e || !*e) return fallback;
        errno = 0;
        char* end = nullptr;
        const long v = std::strtol(e, &end, 10);
        if (errno == ERANGE) {
            RWARN("host", "%s=%s out of range (overflow); using default %zu MiB", name, e, fallback);
            return fallback;
        }
        if (end == e || *end != '\0' || v < 0) {
            RWARN("host", "%s=%s invalid; using default %zu MiB", name, e, fallback);
            return fallback;
        }
        return std::min(size_t(v), cap);
    };

    const size_t want_cdram = read_mib("RADICAL_VITA_GXM_PREWARM_CDRAM_MIB", kDefaultCdramMib, 96) << 20;
    const size_t want_lpddr = read_mib("RADICAL_VITA_GXM_PREWARM_LPDDR_MIB", kDefaultLpddrMib, 64) << 20;
    const gfx::gxm::MemoryStats before = gfx::gxm::memory_stats();
    const gfx::gxm::FreeMemory fm = gfx::gxm::free_memory();

    const size_t cdram_target =
        gfx::gxm::prewarm_target(want_cdram, before.cdram.reserved, fm.kernel_cdram, kKeepCdramFree, kCdramBlock);
    if (cdram_target > before.cdram.reserved) {
        const double tw = platform::now();
        const size_t reserved = gfx::gxm::prewarm_cdram(cdram_target);
        RLOG("host", "GXM CDRAM prewarmed %.1f -> %.1f MiB in %.0f ms", mib(double(before.cdram.reserved)),
             mib(double(reserved)), (platform::now() - tw) * 1000);
    }

    const size_t lpddr_target =
        gfx::gxm::prewarm_target(want_lpddr, before.lpddr.reserved, fm.kernel_user, kKeepUserFree, kLpddrBlock);
    if (lpddr_target > before.lpddr.reserved) {
        const double tw = platform::now();
        const size_t reserved = gfx::gxm::prewarm_lpddr(lpddr_target);
        RLOG("host", "GXM LPDDR prewarmed %.1f -> %.1f MiB in %.0f ms", mib(double(before.lpddr.reserved)),
             mib(double(reserved)), (platform::now() - tw) * 1000);
    }
}

_Unwind_Reason_Code print_frame(struct _Unwind_Context* context, void* arg) {
    int* n = static_cast<int*>(arg);
    uint32_t pc = 0;
    _Unwind_VRS_Get(context, 0, 15, 0, &pc);
    RERROR("native", "  #%02d 0x%08X", *n, unsigned(pc & ~1u));
    return ++*n < 40 ? 0 : 5;
}

// The same through the log's no-wait route, for the new-handler (no lock wait, no write-through wait).
_Unwind_Reason_Code print_frame_nowait(struct _Unwind_Context* context, void* arg) {
    int* n = static_cast<int*>(arg);
    uint32_t pc = 0;
    _Unwind_VRS_Get(context, 0, 15, 0, &pc);
    RERROR_NOWAIT("native", "  #%02d 0x%08X", *n, unsigned(pc & ~1u));
    return ++*n < 40 ? 0 : 5;
}

std::atomic<bool> g_in_fatal{false};
core::OomLogLimiter g_oom_limiter;  // lock-free OOM failure count + 5 s diagnostic rate limiter

// `detail`, when given, is logged after the first line (once the log is in emergency mode).
void fatal(const char* why, const char* detail = nullptr) {
    if (g_in_fatal.exchange(true)) return;
    log_enter_emergency();  // no lock another thread may hold (core/log.h)
    char phase[256];
    icalls::current_phase_copy(phase, sizeof phase);
    RERROR("native", "%s on thread 0x%08X [%s], backtrace:", why, unsigned(sceKernelGetThreadId()), phase);
    if (detail) RERROR("native", "%s", detail);
    int n = 0;
    _Unwind_Backtrace(print_frame, &n);
    // Skip report::write() and log_close(): both take locks or allocate (or join a
    // thread whose teardown frees memory), which can deadlock when Boehm aborts with the world stopped.
    // log_enter_emergency() already drained the queue and every RERROR above went straight to the file.
}

// The calling thread's name, for a fatal line (no allocation).
void thread_name(char* out, size_t size) {
    SceKernelThreadInfo info{};
    info.size = sizeof info;
    if (sceKernelGetThreadInfo(sceKernelGetThreadId(), &info) < 0) {
        std::snprintf(out, size, "?");
        return;
    }
    std::snprintf(out, size, "%.*s", int(sizeof info.name), info.name);
}

std::atomic<bool> g_in_terminate{false};

void on_terminate() {
    if (g_in_terminate.exchange(true, std::memory_order_acq_rel)) {
        __real_abort();
    }
    // Name what was thrown, when that is why: a C++ exception no one caught (the engine's own code; dn2cpp's managed
    // exceptions aren't C++ ones). Inspect abi::__cxa_current_exception_type() directly (zero allocation) instead of
    // using a sticky OOM latch so an earlier caught/recovered std::bad_alloc never mislabels a later unrelated
    // exception. Skip std::current_exception() / rethrow when the active exception is std::bad_alloc.
    char detail[192] = "";
    const std::type_info* t = abi::__cxa_current_exception_type();
    char name[40];
    thread_name(name, sizeof name);
    if (core::is_bad_alloc_exception_type(t)) {
        std::snprintf(detail, sizeof detail,
                      "uncaught C++ exception on thread '%s': std::bad_alloc (oom_failures=%u)",
                      name, unsigned(g_oom_limiter.failure_count()));
    } else if (t) {
        // What it says, too: rethrown and caught here (the exception exists already; nothing is allocated).
        char what[96] = "";
        if (std::exception_ptr ep = std::current_exception()) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                std::snprintf(what, sizeof what, ": %s", e.what());
            } catch (...) {
            }
        }
        std::snprintf(detail, sizeof detail, "uncaught C++ exception on thread '%s': %s%s", name, t->name(), what);
    }
    fatal("std::terminate", detail[0] ? detail : nullptr);
    __real_abort();
}

// Non-blocking, zero-allocation OOM cache evictions shared by operator new (on_new_failed) and
// Boehm GC's mandatory memblock allocation failure callback (on_gc_mem_reclaim). Every evictor uses
// try_lock() and only frees C-heap / kernel-backed buffers (empty TLSF pools and empty shared GXM
// LPDDR blocks return to the Vita kernel via sceKernelFreeMemBlock) without waiting or allocating.
size_t evict_one_cache_for_oom(const char* reason_prefix) {
    // 1. Serialized-file block cache (try_lock, std::free only).
    if (const size_t freed = serialize::BlockCache::try_release_shared_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: dropped serialized-file block cache (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    // 2. Audio decode-once PCM cache (try_lock, stack batch, std::free only; empty TLSF pools return to kernel).
    if (const size_t freed = audio::ClipAudio::try_evict_decoded_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: evicted audio decode cache (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    // 3. Serialized prefetch read-ahead buffers (try_lock, std::free only).
    if (const size_t freed = serialize::prefetch::try_clear_everywhere_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: dropped serialized prefetch buffers (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    // 4. UnityFS bundle decompressed block LRU caches (try_lock, std::free only).
    if (const size_t freed = serialize::Bundle::try_release_all_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: dropped UnityFS bundle block cache (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    // 5. Texture substitution read-ahead / staged buffers (try_lock, stack batch, std::free / kernel free only).
    if (const size_t freed = render::texture_subst::try_drop_prefetched_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: dropped texture substitution prefetch/stage (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    // 6. Reloadable FontFace raw font buffers (try_lock, intrusive list, stack batch, std::free only).
    if (const size_t freed = text::Font::try_evict_reloadable_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: evicted reloadable font faces (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    // 7. Empty shared GXM LPDDR blocks (owner-thread-only, try_lock, stack batch, sceGxmUnmapMemory +
    //    sceKernelFreeMemBlock outside lock, std::free only; safe under GC_allocate_lock when world is
    //    not stopped because GXM never acquires GC_allocate_lock and background threads defer to present()).
    if (const size_t freed = gfx::gxm::try_reclaim_empty_lpddr_for_oom(); freed > 0) {
        RLOG_NOWAIT("native", "%s: reclaimed empty GXM LPDDR blocks (%u KiB) and retrying",
                    reason_prefix, unsigned(freed >> 10));
        return freed;
    }
    return 0;
}

size_t on_gc_mem_reclaim(void*) {
    return evict_one_cache_for_oom("GC heap low on kernel user RAM");
}

// operator new found no memory: try non-blocking, zero-allocation cache evictions first so transient caches
// cannot push a mandatory allocation over the ceiling; if nothing can be freed, rate-limit a no-wait
// diagnostic (first 2 immediately, then at most once per 5 s) while the failing call's stack is still
// intact, and throw std::bad_alloc directly per C++ [new.handler]. Never uninstalls itself via
// std::set_new_handler(nullptr), so after any recoverable catch (const std::bad_alloc&) future OOMs still
// evict newly-refilled caches.
// Nothing here allocates, waits or blocks on a mutex: the lines go through the log's no-wait route (stack
// buffers, dropped and counted if the queue is full), so a thread holding up the writer can't block it.
// The game host's mallinfo reads atomic counters without locking, even if GC stopped the lock owner.
void on_new_failed() {
    core::handle_new_failure(
        g_oom_limiter, []() { return evict_one_cache_for_oom("operator new low on C heap"); },
        []() { return uint64_t(sceKernelGetProcessTimeWide()); },
        [](const core::OomLogDecision& d) {
            char phase[256];
            icalls::current_phase_copy(phase, sizeof phase);
            RERROR_NOWAIT("native", "operator new failed #%u (suppressed %u) on thread 0x%08X [%s], backtrace:",
                          unsigned(d.failure_index), unsigned(d.suppressed), unsigned(sceKernelGetThreadId()), phase);
            int n = 0;
            _Unwind_Backtrace(print_frame_nowait, &n);
            // Integers only: newlib's floating-point formatting allocates.
            const auto mi = mallinfo();
            SceKernelFreeMemorySizeInfo fm{};
            fm.size = sizeof fm;
            size_t free_user = 0;
            if (sceKernelGetFreeMemorySize(&fm) >= 0)
                free_user = gfx::gxm::clamp_kernel_free_bytes(uint32_t(fm.size_user));
            RERROR_NOWAIT("native", "C heap: %u bytes used, %u taken (peak %u); kernel user free: %u bytes",
                          unsigned(mi.uordblks), unsigned(mi.arena), unsigned(mi.usmblks), unsigned(free_user));
        });
}

void configure_heap_reserves() {
    const size_t default_soft_mib = radical_vita_heap_soft_reserve() >> 20;
    const size_t default_hard_mib = radical_vita_heap_hard_reserve() >> 20;
    auto parse_mib = [](const char* name, size_t fallback, size_t cap, bool& overridden) -> size_t {
        const char* e = std::getenv(name);
        if (!e || !*e) return fallback;
        errno = 0;
        char* end = nullptr;
        const long v = std::strtol(e, &end, 10);
        if (errno == ERANGE || end == e || *end != '\0' || v < 0) {
            RWARN("host", "%s=%s invalid; keeping %zu MiB", name, e, fallback);
            return fallback;
        }
        overridden = true;
        return std::min(size_t(v), cap);
    };
    bool soft_set = false, hard_set = false;
    const size_t soft_mib = parse_mib("RADICAL_VITA_USER_RESERVE_MIB", default_soft_mib, 128, soft_set);
    size_t hard_mib = parse_mib("RADICAL_VITA_EMERGENCY_RESERVE_MIB", default_hard_mib, 64, hard_set);
    if (hard_mib > soft_mib) hard_mib = soft_mib;
    if (soft_set || hard_set) {
        radical_vita_heap_set_reserves(soft_mib << 20, hard_mib << 20);
    }
    RLOG("host", "Vita C heap reserves: soft %zu MiB (caches), emergency %zu MiB (OOM floor)",
         radical_vita_heap_soft_reserve() >> 20, radical_vita_heap_hard_reserve() >> 20);
}

// The world may be stopped, and a stopped thread may hold the log's lock: the emergency route takes none.
void gc_abort(const char* msg) {
    log_enter_emergency();
    RERROR("gc", "GC abort: %s", msg ? msg : "(null)");
}

void* stack_top_of_current_thread() {
    SceKernelThreadInfo info;
    std::memset(&info, 0, sizeof info);
    info.size = sizeof info;
    sceKernelGetThreadInfo(sceKernelGetThreadId(), &info);
    return static_cast<char*>(info.stack) + info.stackSize;
}

// A folder a run names in RADICAL_DATA or RADICAL_SCHEMAS: inside ux0:radical-data, its parts letters, digits and
// _.- with no '.' or '..' part and no empty one (a trailing '/' aside). tools/recovered/vita_emu.sh checks the same.
bool staged_folder(const std::string& p) {
    static const std::string kRoot = "ux0:radical-data/";
    if (p.compare(0, kRoot.size(), kRoot) != 0 || p.size() == kRoot.size()) return false;
    size_t i = kRoot.size();
    while (i < p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        const std::string part = p.substr(i, j - i);
        if (part.empty() || part == "." || part == "..") return false;
        for (char c : part)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.' && c != '-') return false;
        i = j + 1;
    }
    return true;
}

bool valid_sandbox_save_root(const std::string& p) {
    if (p == g_out + "/sandbox") return true;
    static const std::string kTestRoot = "ux0:data/radical-test";
    if (p == kTestRoot) return true;
    if (p.size() <= kTestRoot.size() + 1 || p.compare(0, kTestRoot.size(), kTestRoot) != 0 ||
        p[kTestRoot.size()] != '/') {
        return false;
    }
    size_t i = kTestRoot.size() + 1;
    while (i < p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        const std::string part = p.substr(i, j - i);
        if (part.empty() || part == "." || part == "..") return false;
        for (char c : part)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '.' && c != '-') return false;
        if (j == p.size()) break;
        i = j + 1;
        if (i == p.size()) return false;
    }
    return true;
}

bool make_dirs_vita(const std::string& path) {
    const size_t colon = path.find(':');
    if (colon == std::string::npos) return platform::make_dir(path);
    size_t pos = colon + 1;
    while (pos < path.size()) {
        size_t slash = path.find('/', pos);
        if (slash == std::string::npos) slash = path.size();
        if (slash > pos) {
            const std::string sub = path.substr(0, slash);
            if (!platform::make_dir(sub)) return false;
        }
        if (slash == path.size()) break;
        pos = slash + 1;
    }
    return dir_exists(path);
}

// True for an interactive player launch from LiveArea (no run.txt, no frame limit, no test script/call harness).
bool is_interactive_launch() {
    if (g_has_run_txt || g_config.frames > 0) return false;
    if (const char* e = std::getenv("RADICAL_INPUT_SCRIPT"); e && *e) return false;
    if (const char* e = kTestControls ? std::getenv("RADICAL_TEST_CALLS") : nullptr; e && *e) return false;
    return true;
}

void present_dialog(gfx::Device* dev) {
    const float bg[4] = {0.06f, 0.06f, 0.08f, 1.0f};
    dev->set_render_target(nullptr, nullptr);
    dev->set_viewport({0, 0, 960, 544});
    dev->set_scissor({0, 0, 960, 544});
    dev->clear(true, bg, false, 1.0f, false, 0);
    dev->present(1);
}

// Presents a native Vita OK message dialog for boot-time errors when launched interactively by a player.
// Automated runs (run.txt, --frames, input scripts, test calls) skip the modal dialog so they never hang.
void show_boot_error_dialog(const std::string& message, gfx::Device* dev = nullptr) {
    if (!is_interactive_launch()) return;
    if (!dev) dev = gfx::device();
    if (!dev) return;

    std::string text = message;
    if (text.size() > 500) text.resize(500);

    SceMsgDialogParam param;
    sceMsgDialogParamInit(&param);
    param.mode = SCE_MSG_DIALOG_MODE_USER_MSG;
    SceMsgDialogUserMessageParam msg_param{};
    msg_param.buttonType = SCE_MSG_DIALOG_BUTTON_TYPE_OK;
    msg_param.msg = reinterpret_cast<const SceChar8*>(text.c_str());
    param.userMsgParam = &msg_param;

    const int init_r = sceMsgDialogInit(&param);
    if (init_r < 0) {
        RWARN("host", "sceMsgDialogInit failed: 0x%08X", unsigned(init_r));
        return;
    }
    gfx::gxm::set_common_dialog_active(true);
    while (sceMsgDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_FINISHED) present_dialog(dev);
    sceMsgDialogTerm();
    gfx::gxm::set_common_dialog_active(false);
}

bool prepare_launch_shaders() {
    static constexpr uint8_t mask[] = {
#include "shader_boot.inc"
    };
    std::vector<uint8_t> atlas;
    std::unique_ptr<vita::ShaderScreen> screen;
    double start = 0;
    auto progress = [&](unsigned done, unsigned total) {
        if (!screen) {
            if (!gfx::gxm::boot_device([](gfx::Device* display) {
                    show_boot_error_dialog("Cannot start the shader compiler. Check that libshacccg.suprx is installed "
                                           "in ur0:data/ or ur0:data/external/ and restart the game.", display);
                })) return false;
            int w, h;
            if (!render::image::decode(mask, sizeof mask, atlas, w, h) ||
                w != vita::ShaderScreen::mask_width || h != vita::ShaderScreen::mask_height) return false;
            screen = std::make_unique<vita::ShaderScreen>(atlas.data());
            start = platform::now();
        }
        gfx::gxm::present_boot_frame(screen->frame(done, total, platform::now() - start));
        return true;
    };
    std::string why;
    const bool ok = gfx::gxm::prepare_shaders("app0:cg-jobs.bin", g_out + "/shader-cache/ready.bin", progress, why);
    if (!ok) {
        RERROR("host", "shader preparation failed: %s", why.c_str());
        show_boot_error_dialog(why);
    }
    return ok;
}

int fail_data_check(const std::string& detail) {
    RERROR("host", "%s (%s)", data_pack_check::kMismatchHeadline, detail.c_str());
    show_boot_error_dialog(data_pack_check::format_player_error(detail));
    return 1;
}

int run_game() {
    const double t_start = platform::now();
    RLOG("host", "radical_vita_game %s (%s), built " __DATE__ " " __TIME__ "; process age %.0f ms",
         g_config.title_id.c_str(), g_config.title.c_str(), platform::process_age_ms());
    {
        // The game thread's float mode. The Vita starts threads with FZ (subnormals flushed to zero) and DN (the
        // default NaN) on, where a PC runs IEEE: results that are or pass through a subnormal (|x| < 1.2e-38) differ
        // from the PC's in float arithmetic and in core/det_math.h's exp, log, pow and atan2 (docs/gate.md).
        uint32_t fpscr;
        asm volatile("vmrs %0, fpscr" : "=r"(fpscr));
        RLOG("host", "FPSCR 0x%08x: flush-to-zero %s, default NaN %s", (unsigned)fpscr, (fpscr >> 24) & 1 ? "on" : "off",
             (fpscr >> 25) & 1 ? "on" : "off");
    }
    // A run that holds a published version (a port's run tool holds the version folder a staged link names, on the Vita host,
    // so a publish can't change it under the run) names that version's own folders, not the link.
    // A name that isn't a staged folder stops the run: falling back to the link would read what the hold protects.
    if (const char* e = std::getenv("RADICAL_DATA"); e && *e) {
        if (!staged_folder(e)) {
            RERROR("host", "RADICAL_DATA %s is not a folder inside ux0:radical-data", e);
            return 1;
        }
        g_config.data = e;
    }
    if (const char* e = std::getenv("RADICAL_SCHEMAS"); e && *e) {
        const std::string list = e;
        for (size_t i = 0; i <= list.size();) {
            size_t j = list.find(';', i);
            if (j == std::string::npos) j = list.size();
            if (!staged_folder(list.substr(i, j - i))) {
                RERROR("host", "RADICAL_SCHEMAS %s names a folder that isn't inside ux0:radical-data", e);
                return 1;
            }
            i = j + 1;
        }
        g_config.schemas = list;
        g_config.schemas_given = true;
    }
    if (!g_config.schemas_given) {
        // A port's own schemas beside its data are searched before the shared folder, version by version, and both
        // before any fallback version (serialize::SchemaSet), so a stale port folder can't hide an exact shared one.
        std::string data = g_config.data;
        while (!data.empty() && data.back() == '/') data.pop_back();
        const size_t slash = data.find_last_of('/');
        const std::string beside = slash == std::string::npos ? std::string() : data.substr(0, slash) + "/typetrees";
        if (!beside.empty() && dir_exists(beside)) g_config.schemas = beside + ";" + g_config.schemas;
    }
    RLOG("host", "data %s; schemas %s; frames %d", g_config.data.c_str(), g_config.schemas.c_str(), g_config.frames);
    for (const std::string& e : g_config.env) RLOG("host", "env %s", e.c_str());
    for (const std::string& a : g_config.args) RLOG("host", "arg %s", a.c_str());
    {
        const uintptr_t self_pc = reinterpret_cast<uintptr_t>(&run_game) & ~uintptr_t(1);
        SceUID modules[64];
        SceSize count = sizeof modules / sizeof modules[0];
        if (sceKernelGetModuleList(0xFF, modules, &count) >= 0) {
            for (SceSize i = 0; i < count; i++) {
                SceKernelModuleInfo info;
                std::memset(&info, 0, sizeof info);
                info.size = sizeof info;
                if (sceKernelGetModuleInfo(modules[i], &info) < 0) continue;
                const uintptr_t base = reinterpret_cast<uintptr_t>(info.segments[0].vaddr);
                const uintptr_t size = info.segments[0].memsz;
                if (base && size && self_pc >= base && self_pc < base + size) {
                    icalls::set_game_module(base, size);
                    g_text_base = base;
                    g_text_size = size;
                    RLOG("host", "eboot text segment at 0x%08X, %u bytes", unsigned(base), unsigned(size));
                    break;
                }
            }
        }
    }
    profile::set_main_thread();
    set_clocks();
    configure_heap_reserves();
    platform::log_mutex_bench();
    RLOG("mem", "start: %s", platform::kernel_object_summary().c_str());
    // TEST-ONLY: RADICAL_VITA_CDRAM_BALLAST_MIB=<n> takes n MiB of kernel CDRAM for the whole run before GXM starts, so
    // Vita3K (90 MiB free for an app) runs with a console's 74 MiB: the texture budget and the kernel blocks the pages
    // and render targets can get are then the console's.
    if (const char* e = kTestControls ? std::getenv("RADICAL_VITA_CDRAM_BALLAST_MIB") : nullptr; e && *e) {
        const int mib_asked = std::atoi(e);
        if (mib_asked > 0) {
            const SceUID uid = sceKernelAllocMemBlock("radical_test_cdram_ballast", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                                      SceSize(mib_asked) << 20, nullptr);
            if (uid < 0) RWARN("host", "RADICAL_VITA_CDRAM_BALLAST_MIB: %d MiB of CDRAM not taken (0x%08X)", mib_asked, unsigned(uid));
            else RWARN("host", "TEST-ONLY: %d MiB of kernel CDRAM taken for the run (RADICAL_VITA_CDRAM_BALLAST_MIB)", mib_asked);
        }
    }
    // TEST-ONLY: RADICAL_VITA_GXM_CDRAM_CAP_MIB=<n>, the kernel CDRAM the GXM heap's blocks may hold (gfx/gxm/gxm.h): with
    // the ballast, a console's limits on Vita3K (90 for T2D's 16 + 74 MiB).
    if (const char* e = kTestControls ? std::getenv("RADICAL_VITA_GXM_CDRAM_CAP_MIB") : nullptr; e && std::atoi(e) > 0) {
        gfx::gxm::cap_cdram_blocks_for_tests(size_t(std::atoi(e)) << 20);
        RWARN("host", "TEST-ONLY: the GXM heap's CDRAM blocks hold %d MiB at most (RADICAL_VITA_GXM_CDRAM_CAP_MIB)", std::atoi(e));
    }
    log_memory("start");
    const char* bench = player::bench_entry();
    if (!bench && g_config.data.empty()) {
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
    serialize::BlockCache::set_initial_blocks(serialize::BlockCache::kVitaStartupBlocks);
    serialize::BlockCache::set_free_heap_probe(vita_soft_heap_headroom);
    serialize::BlockCache::set_soft_alloc(vita_soft_alloc);
    gc::set_free_heap_probe(vita_gc_free_kernel_bytes);
    gfx::gxm::set_cache_dir(g_out + "/shader-cache");
    {
        std::string pre_dir = g_config.shader_cache;
        if (const char* e = std::getenv("RADICAL_SHADER_CACHE")) pre_dir = e;
        if (pre_dir.empty()) {
            if (file_exists("app0:shader-cache.bin")) pre_dir = "app0:shader-cache.bin";
            else if (dir_exists("app0:shader-cache")) pre_dir = "app0:shader-cache";
        }
        if (!pre_dir.empty() && pre_dir != "none") {
            gfx::gxm::set_precompiled_cache_dir(pre_dir);
            RLOG("host", "pre-compiled GXP shader cache: %s", pre_dir.c_str());
        } else {
            gfx::gxm::set_precompiled_cache_dir("");
            RLOG("host", "pre-compiled GXP shader cache: disabled");
            if (!bench && pre_dir.empty() && file_exists("app0:cg-jobs.bin") && !prepare_launch_shaders())
                return 1;
        }
    }

    // The game's Cg programs, before any shader loads (render/program_source.h).
    {
        std::string manifest = g_config.cg_programs;
        if (const char* e = std::getenv("RADICAL_CG_PROGRAMS")) manifest = e;
        if (!manifest.empty() && manifest != "none") {
            std::string why;
            bool ok;
            {
                profile::Scope timed(profile::counter("host: cg programs load"));
                ok = render::load_cg_programs(manifest, why);
            }
            if (!ok) {
                RERROR("host", "the game's Cg programs: %s", why.c_str());
                return 1;
            }
        } else {
            RLOG("host", "no Cg programs of the game: only Radical's built-in programs draw");
        }
    }

    // The game data: settings now, scenes and assets once managed code is up.
    double t0 = platform::now();
    if (bench) {
        RLOG("host", "bench mode (%s): skipping game data and texture pack", bench);
    } else {
        bool opened;
        {
            profile::Scope timed(profile::counter("host: asset database open"));
            opened = assets::open(g_config.data, g_config.schemas);
        }
        if (!opened) {
            return fail_data_check("game data not readable at " + g_config.data);
        }
        RLOG("host", "asset database open in %.0f ms", (platform::now() - t0) * 1000);
        // Before any texture loads: a listed texture is read from the pack, never from its own data.
        std::string subst = g_config.texture_subst;
        if (const char* e = std::getenv("RADICAL_TEXTURE_SUBST")) subst = e;
        bool subst_ok;
        {
            profile::Scope timed(profile::counter("host: texture substitution pack open"));
            subst_ok = render::texture_subst::open_for_data(g_config.data, subst);
        }
        if (!subst_ok) {
            return fail_data_check("texture substitution pack failed to open for " + g_config.data);
        }
        {
            data_pack_check::Expect expect;
            expect.data_dir = g_config.data;
            expect.stage_sha256 = g_config.data_stage_sha256;
            if (const char* e = std::getenv("RADICAL_DATA_STAGE_SHA256")) expect.stage_sha256 = e;
            expect.texture_subst_sha256 = g_config.texture_subst_sha256;
            if (const char* e = std::getenv("RADICAL_TEXTURE_SUBST_SHA256")) expect.texture_subst_sha256 = e;
            expect.actual_texture_subst_sha256 = render::texture_subst::digest();
            expect.allow_mismatch = data_pack_check::allow_mismatch_env();
            const data_pack_check::Result check = data_pack_check::verify(expect);
            if (!check.ok) {
                return fail_data_check(check.detail);
            }
            if (check.bypassed) {
                RWARN("host", "RADICAL_ALLOW_DATA_MISMATCH=1: continuing despite staged data mismatch (%s)",
                      check.detail.c_str());
            }
        }
        log_memory("texture substitution pack");
    }
    const assets::Settings& settings = assets::settings();

    if (!il2cpp::load(radical_il2cpp_static_resolve, nullptr)) return 1;
    il2cpp::il2cpp_set_data_dir("app0:/il2cpp_data");
    il2cpp::il2cpp_set_config_dir("app0:/il2cpp_data/etc");
    std::vector<const char*> game_argv;
    game_argv.reserve(1 + g_config.args.size());
    game_argv.push_back("app0:/eboot.bin");
    for (const std::string& a : g_config.args) game_argv.push_back(a.c_str());
    il2cpp::il2cpp_set_commandline_arguments(int(game_argv.size()), game_argv.data(), nullptr);

    icalls::set_phase("il2cpp_init");
    t0 = platform::now();
    bool inited;
    {
        profile::Scope timed(profile::counter("host: il2cpp_init"));
        inited = il2cpp::il2cpp_init("IL2CPP Root Domain");
    }
    if (!inited) {
        RERROR("host", "il2cpp_init failed");
        return 1;
    }
    RLOG("host", "il2cpp_init done in %.0f ms", (platform::now() - t0) * 1000);
    log_gc_mode();
    init_gc_free_space_divisor();
    verify_roots();
    time_gc();
    start_resume_watch();
    il2cpp::il2cpp_set_config("app0:/eboot.bin");
    log_memory("il2cpp_init");
    bool bound;
    {
        profile::Scope timed(profile::counter("host: managed init and icall binding"));
        bound = managed::init() && icalls::bind_all();
    }
    if (!bound) {
        RERROR("host", "managed init or icall binding failed (or no engine icalls found)");
        return 1;
    }

    // Unity's rule on the Vita, as docs/plan.md has it: ux0:data/radical/<product>.
    // Automated runs (tools/vita-console/run.py) redirect saves to a sandbox root via run.txt's save_root or
    // RADICAL_SAVE_ROOT (inside ux0:data/radical-test or <out>/sandbox) so they never touch or wipe real player saves.
    // A run with the TEST-ONLY call harness (RADICAL_TEST_CALLS, runtime/player/test_calls.h) requires <out>/sandbox.
    const char* test_calls = kTestControls ? std::getenv("RADICAL_TEST_CALLS") : nullptr;
    const bool has_test_calls = test_calls && *test_calls;
    std::string save_root = g_has_run_txt ? g_config.save_root : std::string();
    if (g_has_run_txt) {
        if (const char* e = std::getenv("RADICAL_SAVE_ROOT"); e && *e) save_root = e;
    }
    std::string base = "ux0:data/radical";
    if (has_test_calls) {
        if (!save_root.empty() && save_root != g_out + "/sandbox") {
            RERROR("host", "save_root %s conflicts with RADICAL_TEST_CALLS (must be %s/sandbox)", save_root.c_str(),
                   g_out.c_str());
            return 1;
        }
        base = g_out + "/sandbox";
    } else if (!save_root.empty()) {
        if (!valid_sandbox_save_root(save_root)) {
            RERROR("host", "save_root %s is not inside ux0:data/radical-test or %s/sandbox", save_root.c_str(),
                   g_out.c_str());
            return 1;
        }
        base = save_root;
    }
    const std::string product = safe_component(settings.product_name.empty() ? g_config.title_id : settings.product_name);
    const std::string persistent = base + "/" + product;
    if (!make_dirs_vita(base)) {
        RERROR("host", "could not create save root %s", base.c_str());
        return 1;
    }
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
    if (radical_win32_recover_replace_tree) {
        if (const size_t n = radical_win32_recover_replace_tree(persistent.c_str()); n > 0) {
            RLOG("host", "recovered/cleaned %zu interrupted save-replace leftover(s) under %s", n, persistent.c_str());
        }
    }
    // Device paths ("ux0:..."), as Unity's Vita player gives them; the runtime's PS Vita PAL opens them as they are
    // (runtime/dn2cpp/dn2cpp_pal_vita.cpp).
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

    if (!bench) {
        // The texture pack, before the first scene loads.
        bool pack_ok;
        {
            profile::Scope timed(profile::counter("host: texture pack open"));
            pack_ok = open_texture_pack();
        }
        if (!pack_ok) {
            return fail_data_check("texture pack failed to open or did not match expected SHA-256");
        }
        log_memory("texture pack");
        init_perf_telemetry();
        add_heap_columns();

        // Native PS Vita trophies (SceNpTrophy + SceNpTrophySetupDialog): needs GXM and CommonDialog up first.
        if (gfx::device()) {
            prewarm_gxm_heaps();
            std::string comm_id = g_config.trophy_comm_id;
            if (comm_id.empty() && g_config.title_id.size() == 9) comm_id = g_config.title_id + "_00";
            if (!comm_id.empty()) trophy::init(comm_id.c_str());
        }
    }

    {
        profile::Scope timed(profile::counter("host: engine init"));
        player::engine_managed_init();
    }
    update_gc_divisor_for_free_ram(0, /*force=*/true);
    log_memory("engine init");

    int rc = 0;
    if (bench) {
        rc = player::run_bench(bench, g_report_path);
    } else {
        player::Options options;
        options.frames = g_config.frames;
        options.game_dir = "app0:";
        options.data_dir = g_config.data;
        options.work_dir = g_out;
        options.sandbox_dir = base;
        options.report_path = g_report_path;
        // Interactive LiveArea launches skip frames.tsv by default so periodic ux0: flushes don't
        // collide with gameplay asset reads (RADICAL_FRAMES=1 opts in; automated runs stay on).
        options.record_frames = !is_interactive_launch();
        rc = player::run(options);
        g_stall_frame.store(-1, std::memory_order_release);  // no more frames: shutting down is not a stall
    }
    log_memory("end");
    gfx::gxm::MemoryStats g = gfx::gxm::memory_stats();
    RLOG("gxm", "peak CDRAM %.1f MiB, peak LPDDR %.1f MiB (peak LPDDR tex spill %.1f MiB); %zu vertex and %zu fragment program variants, %zu scenes, "
         "%zu draws; %zu stencil state calls, %zu scenes keeping depth and stencil (%zu loading), %zu dropping it, "
         "%zu draws testing what was dropped", mib(g.cdram.peak), mib(g.lpddr.peak), mib(g.lpddr_textures_peak),
         g.vertex_programs,
         g.fragment_programs, g.scenes, g.draws, g.stencil_state_calls, g.kept_scenes, g.loaded_scenes,
         g.dropped_scenes, g.lost_tests);
    RLOG("gxm", "clears: %zu scenes only cleared; %zu depth/stencil clears deferred (%zu drawn later), %zu colour clears "
         "of a target already that colour skipped, %zu replaced by a later clear before a draw", g.clear_only_scenes,
         g.deferred_clears, g.deferred_drawn, g.repeat_clears_skipped, g.replaced_clears);
    struct mallinfo mi = mallinfo();
    log_gc();
    log_gc_profile();
    log_display();
    log_perf();
    RLOG("host", "done in %.1f s, exit code %d; C heap peak taken %.1f MiB", platform::now() - t_start, rc,
         mib(mi.usmblks));
    return rc;
}

struct ManagedMainArgs {
    platform::WakeSignal* done;
};

void* managed_main(void* arg) {
    struct NotifyOnExit {
        platform::WakeSignal* done;
        ~NotifyOnExit() {
            if (done) done->notify();
        }
    } notify_exit{static_cast<ManagedMainArgs*>(arg)->done};
    // Dedicate user Core 0 to the main gameplay/render thread; engine NativeThread workers are
    // affinity-pinned to Cores 1–2 (runtime/core/native_thread.cpp) so audio mixing and background
    // decode/load bursts never preempt gameplay frames.
    (void)sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);
    void* top = stack_top_of_current_thread();
    GC_stackbottom = static_cast<char*>(top);
    __stack_base__ = top;
    GC_set_abort_func(gc_abort);
    radical_gc_set_reclaim_callback(on_gc_mem_reclaim, nullptr);
    std::set_terminate(on_terminate);
    std::set_new_handler(on_new_failed);
    g_rc = run_game();
    return nullptr;
}

}  // namespace

extern "C" void __wrap__ZSt20__throw_system_errori(int ec) {
    char name[40];
    thread_name(name, sizeof name);
    RERROR_NOWAIT("native", "std::system_error thrown on thread 0x%08X '%s': error %d (%s); where:",
                  unsigned(sceKernelGetThreadId()), name, ec, std::strerror(ec));
    int n = 0;
    _Unwind_Backtrace(print_frame_nowait, &n);
    __real__ZSt20__throw_system_errori(ec);
}

void __wrap_abort(void) {
    fatal("abort()");
    __real_abort();
}

int main() {
    platform::note_thread(sceKernelGetThreadId());
    if (!read_config("app0:radical-game.txt", g_config))
        sceClibPrintf("radical_vita_game: no app0:radical-game.txt\n");
    platform::make_dir("ux0:data");
    platform::make_dir("ux0:data/radical-game");
    g_out = "ux0:data/radical-game/" + safe_component(g_config.title_id);
    platform::make_dir(g_out);
    g_has_run_txt = read_config((g_out + "/run.txt").c_str(), g_config, true);
    // The engine's variables come from app0:radical-game.txt (pack defaults) followed by run.txt (user/test overrides);
    // there is no shell. Applying in order with overwrite=1 means run.txt (and later lines) always win over pack defaults.
    setenv("RADICAL_RENDER_PROBE_DIR", g_out.c_str(), 1);
    std::vector<std::string> ignored;
    for (const std::string& e : g_config.env) {
        if (!kTestControls && is_test_control(e)) {
            ignored.push_back(e);
            continue;
        }
        size_t eq = e.find('=');
        if (eq != std::string::npos && eq > 0) setenv(e.substr(0, eq).c_str(), e.substr(eq + 1).c_str(), 1);
    }
    platform::configure_kernel_objects();  // before any thread starts
    // Coalesce async log writes on Vita (5 s default; RADICAL_LOG_COALESCE_MS overrides, 0 disables)
    // so infrequent Info/Warn lines don't issue immediate ux0: writes that collide with concurrent
    // sceIoPread asset reads. Errors, RESULT lines, power-suspend log_flush(), and log_close() still
    // flush immediately.
    log_set_write_coalesce_ms(5000);
    log_open((g_out + "/radical.log").c_str());
    g_report_path = g_out + "/icall-report.txt";
    for (const std::string& e : ignored)
        RWARN("host", "env %s ignored: a TEST-ONLY control, and this VPK was built without test controls "
              "(tools/recovered/build.py --vita-test-controls)", e.c_str());

    platform::WakeSignal managed_done;
    ManagedMainArgs managed_args{&managed_done};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4 * 1024 * 1024);
    pthread_t thread;
    const int created = pthread_create(&thread, &attr, managed_main, &managed_args);
    pthread_attr_destroy(&attr);
    if (created != 0) {
        RERROR("host", "pthread_create failed");
        RLOG("host", "RESULT exit 1");
        log_close();
        sceKernelExitProcess(1);
        return 1;
    }
    // Block on a kernel semaphore while managed_main runs instead of sitting in pthread_join:
    // vitasdk's pthread-embedded pthread_join uses a cancellable wait that polls every 500 us
    // (~7-8% of a core on the console). Reap the pthread only after managed_main signals exit.
    managed_done.wait();
    pthread_join(thread, nullptr);
    stop_resume_watch();
    trophy::shutdown();
    log_flush();
    if (g_rc == 0 && log_had_failure()) {
        RERROR("host", "the log file is incomplete: an earlier write to it failed (exit 1)");
        g_rc = 1;
    }
    if (!RLOG("host", "RESULT exit %d", g_rc) && g_rc == 0) g_rc = 1;
    if (!log_close()) {
        RERROR("host", "the log file is incomplete: a write to it failed (exit 1)");  // the console only
        if (g_rc == 0) g_rc = 1;
    }
    // Audio, the GC and the game own threads that aren't shut down; leave without unwinding them.
    sceKernelExitProcess(g_rc);
    return g_rc;
}

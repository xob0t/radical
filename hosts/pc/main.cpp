// radical.exe: runs a Unity IL2CPP game's own GameAssembly.dll without Unity's player.
//
//   radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]
//           [--schemas <dir>] [--hand-scene] [--probe <names>]
//           [--game-assembly <dll> --il2cpp-data <dir>] [--plugins <dir>]
//           [--texture-pack <manifest> [--texture-budget <MiB>]] [-- ...]
//
// --game-assembly runs that GameAssembly.dll instead of the game's own (<game>/GameAssembly.dll), with
// the il2cpp_data folder it was built with (Metadata/global-metadata.dat, Resources/) from --il2cpp-data
// instead of <game>/<name>_Data/il2cpp_data. The game data (scenes, assets, settings) is still the
// game's. That is how a build of the game's code from recovered IL (tools/recovered/build.py) runs
// against the user's own data. The DLL's own folder is searched first for its imports (baselib.dll).
// --game-assembly needs the manifest tools/recovered/build.py writes next to the DLL
// (radical-manifest.txt): the SHA-256 of the DLL and of the global-metadata.dat built with it. A DLL or
// metadata that doesn't match it stops the run (exit 2).
// --plugins is the folder P/Invoke libraries are looked up in, instead of <game>/<name>_Data/Plugins/x86_64.
// It must exist and hold every DLL the game's own Plugins/x86_64 holds (exit 2 otherwise), so a mistyped
// folder can't send a library to the system search.
//
// --texture-pack serves source textures the game decodes from a game port's texture pack (runtime/render/texture_pack.h,
// docs/texture-pack.md): its manifest, with its pages next to it. --texture-budget caps the device memory the pages
// hold, frees the GPU hasn't finished counted (default: no cap; 0: a cache of no capacity, where a page goes as soon as
// nothing pending needs it; at most 1 TiB, render/texture_budget.h); past it the least recently drawn pages go.
// RADICAL_TEXTURE_PACK and RADICAL_TEXTURE_BUDGET set the same when the options aren't given. RADICAL_TEXTURE_PRELOAD
// is the CPU memory, in MiB, the pack's worker may hold for pages it reads ahead (default 32; 0: no loading ahead;
// render/texture_pack.h).
//
// Steam: before it loads anything of the game's, radical checks the game's installed
// <name>_Data/Plugins/x86_64/steam_api64.dll and, if --plugins names another folder, the steam_api64.dll there
// too. Each must carry a valid Authenticode signature (WinVerifyTrust) whose signer is O=Valve Corp.;
// otherwise radical refuses to run (exit 1) and says why. Radical does no Steam emulation (AGENTS.md), and
// there is no switch to skip this. `radical --check-steam-api <file>` runs the same check on one file, which must
// also be named steam_api64.dll, and exits 0 if it passes, 1 if not.
//
// Everything after "--" is ignored, so radical can stand in a Steam launch option
// ("<path>/radical.exe" --game "<game dir>" -- %command%) and run as the Steam-launched game.
//
// Relative paths in --game, --work, --schemas, --dump-icalls, --game-assembly, --il2cpp-data, --plugins, --texture-pack,
// RADICAL_ICALL_TRACE, RADICAL_INPUT_SCRIPT,
// RADICAL_RENDER_PROBE_DIR, RADICAL_AUDIO=wav:<path> and RADICAL_TEST_CALLS are resolved against the directory
// radical was launched from, before it changes directory.
//
// Runs with the working directory set to <work>/run (default work/ next to build/), writes
// radical.log and icall-report.txt there, and points Application.persistentDataPath at
// <work>/sandbox/<company>/<product> (Unity's rule, inside the sandbox). The game data is read
// with the type-tree schemas in --schemas (default <work>/typetrees, made by
// tools/typetrees/gen_schema.py). --hand-scene builds level0 by hand instead of loading it, for
// comparison; --probe runs test probes (runtime/player/probe.cpp) instead of the game.
//
// --frames N stops after N frames; without it (or with 0) the game runs until it quits or its
// window is closed. Exit codes: 0 the run ended normally; 1 a runtime error (no game data or
// scene, a failed probe, or the player suspended with nothing able to give focus back);
// 2 bad command-line arguments, a path (argument or variable above) that can't be resolved or
// set, or a bad RADICAL_INPUT_SCRIPT, or a --game-assembly or --plugins that fails its checks; 3 a native
// crash. A steam_api64.dll that isn't Valve's is exit 1.
#include <windows.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "checks.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/profile.h"
#include "player/player.h"
#include "render/texture_budget.h"
#include "render/texture_pack.h"
#include "player/report.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

using namespace radical;

namespace {

constexpr const char* kSteamAppId = "1718460";

std::string narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// Makes `p` absolute against the current directory, without trailing separators (a drive root
// keeps its own). GetFullPathNameW is asked for the size first, then fills a heap buffer of that
// size. False if either call fails, with `out` untouched.
bool full_path(const std::wstring& p, std::wstring& out) {
    DWORD need = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (need == 0) return false;
    std::vector<wchar_t> buf(need);
    DWORD n = GetFullPathNameW(p.c_str(), need, buf.data(), nullptr);
    if (n == 0 || n >= need) return false;  // failed, or the result no longer fits
    std::wstring r(buf.data(), n);
    while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
    out = std::move(r);
    return true;
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

// A whole number of MiB, 0 to 1 TiB.
// A size in whole MiB (render/texture_budget.h): digits only, range-checked before it becomes bytes.
bool parse_mib(const wchar_t* v, int64_t& out) {
    uint64_t n = 0;
    std::string why;
    if (!render::texture_budget::parse_mib(narrow(v), render::texture_budget::max_mib(), n, why)) {
        std::fprintf(stderr, "%s\n", why.c_str());
        return false;
    }
    out = int64_t(n);
    return true;
}

bool is_dir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// The names of the *.dll files in a folder (none if it doesn't exist).
std::vector<std::wstring> dlls_in(const std::wstring& dir) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.dll").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// radical-manifest.txt next to a --game-assembly DLL: "GameAssembly.dll <sha256>" and
// "global-metadata.dat <sha256>" lines, written by tools/recovered/build.py's package stage.
bool check_manifest(const std::wstring& dll, const std::wstring& metadata, std::string& why) {
    const std::wstring manifest = dll.substr(0, dll.find_last_of(L"\\/") + 1) + L"radical-manifest.txt";
    std::FILE* f = _wfopen(manifest.c_str(), L"rb");
    if (!f) {
        why = "no radical-manifest.txt next to it (the package stage of tools/recovered/build.py writes one)";
        return false;
    }
    std::string want_dll, want_meta;
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        char name[128], hash[128];
        if (std::sscanf(line, "%127s %127s", name, hash) != 2) continue;
        if (std::strcmp(name, "GameAssembly.dll") == 0) want_dll = hash;
        if (std::strcmp(name, "global-metadata.dat") == 0) want_meta = hash;
    }
    std::fclose(f);
    if (want_dll.empty() || want_meta.empty()) {
        why = "radical-manifest.txt lacks a GameAssembly.dll or global-metadata.dat hash";
        return false;
    }
    if (host::sha256_file(dll) != want_dll) {
        why = "the DLL's SHA-256 is not the manifest's: it isn't the build the manifest describes";
        return false;
    }
    if (host::sha256_file(metadata) != want_meta) {
        why = "--il2cpp-data's global-metadata.dat is not the one built with this DLL (SHA-256 differs from the manifest)";
        return false;
    }
    return true;
}

// Creates a directory and its parents.
void make_dirs(const std::wstring& p) {
    for (size_t i = 3; i <= p.size(); i++)
        if (i == p.size() || p[i] == L'\\' || p[i] == L'/') CreateDirectoryW(p.substr(0, i).c_str(), nullptr);
}

// A file-name component: Unity replaces characters Windows doesn't allow with '_'.
std::wstring safe_component(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& c : out)
        if (c < 32 || std::wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) out.pop_back();
    return out.empty() ? L"_" : out;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
    return w;
}

std::string forward_slashes(std::string s) {
    for (char& c : s)
        if (c == '\\') c = '/';
    return s;
}

// --- GameAssembly and plugins -----------------------------------------------------------------

HMODULE g_game_assembly = nullptr;
uintptr_t g_game_base = 0, g_game_size = 0;
uintptr_t g_exe_base = 0, g_exe_size = 0;
std::wstring g_plugins_dir;
std::mutex g_plugin_paths_mutex;
std::deque<std::wstring> g_plugin_paths;  // stable storage: libil2cpp keeps the pointers we return

void* resolve_export(const char* name, void*) {
    return reinterpret_cast<void*>(GetProcAddress(g_game_assembly, name));
}

const Il2CppNativeChar* find_plugin(const Il2CppNativeChar* name) {
    if (!name || !*name) return name;
    std::wstring n = name;
    if (n.find(L'\\') == std::wstring::npos && n.find(L'/') == std::wstring::npos) {
        for (const std::wstring& candidate : {g_plugins_dir + L"\\" + n, g_plugins_dir + L"\\" + n + L".dll"}) {
            if (exists(candidate)) {
                const wchar_t* stored = nullptr;
                {
                    std::lock_guard<std::mutex> lock(g_plugin_paths_mutex);
                    for (const std::wstring& existing : g_plugin_paths) {
                        if (existing == candidate) {
                            stored = existing.c_str();
                            break;
                        }
                    }
                    if (!stored) {
                        g_plugin_paths.push_back(candidate);
                        stored = g_plugin_paths.back().c_str();
                    }
                }
                RLOG("plugin", "P/Invoke library '%s' -> %s", narrow(n).c_str(), narrow(candidate).c_str());
                return stored;
            }
        }
    }
    RLOG("plugin", "P/Invoke library '%s' (not in Plugins, left to the system search)", narrow(n).c_str());
    return name;
}

// --- Deterministic randomness -------------------------------------------------------------------

// With RADICAL_FIXED_DT the class libraries' random seeds (System.Random's GenerateSeed, which
// the game's RNGs use) come from a fixed stream instead of the OS, so runs replay exactly.
// libil2cpp reaches the OS through GameAssembly's import of bcrypt!BCryptGenRandom.
// Any thread may ask for random bytes (the GC, thread pools, the game), so the stream is locked.
uint64_t g_random_state = 0x9E3779B97F4A7C15ull;
SRWLOCK g_random_lock = SRWLOCK_INIT;

LONG WINAPI fixed_gen_random(void*, unsigned char* buffer, ULONG size, ULONG) {
    if (!buffer && size) return LONG(0xC000000Dl);  // STATUS_INVALID_PARAMETER
    AcquireSRWLockExclusive(&g_random_lock);
    for (ULONG i = 0; i < size; i++) {
        g_random_state ^= g_random_state << 13;
        g_random_state ^= g_random_state >> 7;
        g_random_state ^= g_random_state << 17;
        buffer[i] = static_cast<unsigned char>(g_random_state >> 24);
    }
    ReleaseSRWLockExclusive(&g_random_lock);
    return 0;  // STATUS_SUCCESS
}

// Points one import of `module` at `replacement`. Returns false with `why` set if the module
// doesn't import it by name, has no name table for that DLL, or the slot can't be written.
bool patch_import(HMODULE module, const char* dll, const char* function, void* replacement, std::string& why) {
    auto base = reinterpret_cast<uint8_t*>(module);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    why = std::string("no import of ") + dll + "!" + function;
    if (!dir.VirtualAddress) return false;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; d++) {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dll) != 0) continue;
        // Names come only from the import name table. Without one, FirstThunk holds resolved
        // addresses after loading, not names, so the descriptor can't be searched.
        if (!d->OriginalFirstThunk) {
            why = std::string(dll) + " import has no name table (OriginalFirstThunk 0)";
            continue;
        }
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            auto* by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), function) != 0) continue;
            DWORD old = 0;
            if (!VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, PAGE_READWRITE, &old)) {
                why = "VirtualProtect failed: " + std::to_string(GetLastError());
                return false;
            }
            slots->u1.Function = reinterpret_cast<ULONGLONG>(replacement);
            DWORD ignored = 0;
            if (!VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, old, &ignored))
                RWARN("host", "restoring the protection of the %s!%s import slot failed: %lu", dll, function, GetLastError());
            FlushInstructionCache(GetCurrentProcess(), &slots->u1.Function, sizeof slots->u1.Function);
            why.clear();
            return true;
        }
    }
    return false;
}

// --- Native crash reporting -------------------------------------------------------------------
// Every handler below runs in an SEH, VEH or signal context where any user-mode lock (the heap,
// the loader lock, icalls::g_first, the log queue) may already be held by a crashed or paused
// thread. They must not allocate or take blocking locks.

std::string g_report_path;
// Lock-free, allocation-free per-thread re-entrancy guard for first_chance(): never calls TlsSetValue
// (which allocates a TLS expansion array on first use of an index >= 64) or compiler emutls.
constexpr size_t kVehGuardSlots = 64;
std::atomic<DWORD> g_veh_active_tid[kVehGuardSlots];
std::atomic<int> g_first_chance_logged{0};
std::atomic<bool> g_in_unhandled{false};

int veh_guard_enter(DWORD tid) {
    if (tid == 0) return -1;
    for (size_t i = 0; i < kVehGuardSlots; i++) {
        if (g_veh_active_tid[i].load(std::memory_order_acquire) == tid) return -1;
    }
    for (size_t i = 0; i < kVehGuardSlots; i++) {
        DWORD expected = 0;
        if (g_veh_active_tid[i].compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) return int(i);
    }
    return -1;
}

void veh_guard_leave(int slot) {
    if (slot >= 0 && size_t(slot) < kVehGuardSlots) g_veh_active_tid[slot].store(0, std::memory_order_release);
}

DWORD64 context_gpr(const CONTEXT& ctx, uint8_t reg) {
    switch (reg) {
        case 0: return ctx.Rax;
        case 1: return ctx.Rcx;
        case 2: return ctx.Rdx;
        case 3: return ctx.Rbx;
        case 4: return ctx.Rsp;
        case 5: return ctx.Rbp;
        case 6: return ctx.Rsi;
        case 7: return ctx.Rdi;
        case 8: return ctx.R8;
        case 9: return ctx.R9;
        case 10: return ctx.R10;
        case 11: return ctx.R11;
        case 12: return ctx.R12;
        case 13: return ctx.R13;
        case 14: return ctx.R14;
        case 15: return ctx.R15;
        default: return 0;
    }
}

void describe_address_raw(uintptr_t a, char* buf, size_t size) {
    if (g_game_size && a >= g_game_base && a < g_game_base + g_game_size) {
        std::snprintf(buf, size, "GameAssembly+0x%llx", (unsigned long long)(a - g_game_base));
        return;
    }
    if (g_exe_size && a >= g_exe_base && a < g_exe_base + g_exe_size) {
        std::snprintf(buf, size, "radical.exe+0x%llx", (unsigned long long)(a - g_exe_base));
        return;
    }
    std::snprintf(buf, size, "0x%llx", (unsigned long long)a);
}

bool readable_memory(uintptr_t addr, size_t n) {
    if (!addr || n == 0) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const DWORD prot = mbi.Protect & 0xffu;
    const bool ok = prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                    prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
    if (!ok) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    const uintptr_t end = base + mbi.RegionSize;
    return addr >= base && n <= end - addr;
}

bool step_frame(CONTEXT& ctx) {
    const DWORD64 prev_rip = ctx.Rip, prev_rsp = ctx.Rsp;
    if (!readable_memory(uintptr_t(ctx.Rsp), sizeof(DWORD64))) return false;
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image_base, nullptr);
    if (!fn) {
        // Leaf function: the return address is at [rsp].
        ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
        ctx.Rsp += 8;
        return ctx.Rip != 0 && ctx.Rsp > prev_rsp && (ctx.Rip != prev_rip || ctx.Rsp != prev_rsp);
    }
    // Validate the runtime function entry, its UNWIND_INFO, and any frame register before calling
    // RtlVirtualUnwind so a corrupt non-leaf frame stops unwinding instead of faulting inside the unwinder.
    if (!readable_memory(uintptr_t(fn), sizeof(RUNTIME_FUNCTION))) return false;
    const uintptr_t unwind_addr = uintptr_t(image_base) + uintptr_t(fn->UnwindData & ~DWORD(1));
    if (fn->UnwindData & 1u) {
        if (!readable_memory(unwind_addr, sizeof(RUNTIME_FUNCTION))) return false;
    } else {
        if (!readable_memory(unwind_addr, 4)) return false;
        const auto* hdr = reinterpret_cast<const uint8_t*>(unwind_addr);
        const uint8_t version = hdr[0] & 0x07u;
        if (version != 1 && version != 2) return false;
        const size_t code_slots = (size_t(hdr[2]) + 1u) & ~size_t(1u);
        if (!readable_memory(unwind_addr, 4 + code_slots * 2)) return false;
        const uint8_t frame_reg = hdr[3] & 0x0fu;
        if (frame_reg != 0 && !readable_memory(uintptr_t(context_gpr(ctx, frame_reg)), sizeof(DWORD64))) return false;
    }
    void* handler_data = nullptr;
    DWORD64 establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx.Rip, fn, &ctx, &handler_data, &establisher, nullptr);
    return ctx.Rip != 0 && ctx.Rsp > prev_rsp && (ctx.Rip != prev_rip || ctx.Rsp != prev_rsp);
}

bool is_fatal_code(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_STACK_OVERFLOW:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
        case EXCEPTION_IN_PAGE_ERROR:
            return true;
    }
    return false;
}

void format_exception_head(const EXCEPTION_RECORD* r, char* out, size_t size) {
    char addr[64];
    describe_address_raw(reinterpret_cast<uintptr_t>(r->ExceptionAddress), addr, sizeof addr);
    char phase[128];
    icalls::current_phase_copy(phase, sizeof phase);
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
        const char* op = r->ExceptionInformation[0] == 0 ? "read" : r->ExceptionInformation[0] == 1 ? "write" : "execute";
        std::snprintf(out, size, "exception 0x%08lx at %s (%s 0x%llx) [%s]", r->ExceptionCode, addr, op,
                      (unsigned long long)r->ExceptionInformation[1], phase);
    } else {
        std::snprintf(out, size, "exception 0x%08lx at %s [%s]", r->ExceptionCode, addr, phase);
    }
}

LONG CALLBACK first_chance(EXCEPTION_POINTERS* info) {
    // Logged, not handled: libil2cpp or the game may handle it. Only the first few.
    // Skip stack overflow: walking or formatting on an exhausted stack would immediately recurse.
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_STACK_OVERFLOW || !is_fatal_code(code)) return EXCEPTION_CONTINUE_SEARCH;
    if (g_first_chance_logged.load(std::memory_order_relaxed) >= 8) return EXCEPTION_CONTINUE_SEARCH;
    const int guard_slot = veh_guard_enter(GetCurrentThreadId());
    if (guard_slot < 0) return EXCEPTION_CONTINUE_SEARCH;
    if (g_first_chance_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        char head[384];
        format_exception_head(info->ExceptionRecord, head, sizeof head);
        // Emit the diagnostic line BEFORE unwinding so a corrupt frame that faults or stops unwinding
        // cannot lose the exception summary.
        logf_nowait(LogLevel::Warn, "native", "first-chance %s", head);
        if (info->ContextRecord) {
            char frames[1536];
            size_t pos = 0;
            frames[0] = '\0';
            CONTEXT ctx = *info->ContextRecord;
            for (int i = 0; i < 32 && ctx.Rip && pos + 8 < sizeof frames; i++) {
                char a[64];
                describe_address_raw(uintptr_t(ctx.Rip), a, sizeof a);
                int n = std::snprintf(frames + pos, sizeof frames - pos, "\n    %s", a);
                if (n <= 0) break;
                pos += std::min(size_t(n), sizeof frames - pos - 1);
                if (!step_frame(ctx)) break;
            }
            if (pos > 0) logf_nowait(LogLevel::Warn, "native", "first-chance stack:%s", frames);
        }
    }
    veh_guard_leave(guard_slot);
    return EXCEPTION_CONTINUE_SEARCH;
}

LONG WINAPI unhandled(EXCEPTION_POINTERS* info) {
    if (g_in_unhandled.exchange(true)) TerminateProcess(GetCurrentProcess(), 3);
    log_enter_emergency();  // no lock another thread may hold (core/log.h)
    char head[384];
    format_exception_head(info->ExceptionRecord, head, sizeof head);
    RERROR("native", "UNHANDLED %s", head);
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW && info->ContextRecord) {
        CONTEXT ctx = *info->ContextRecord;
        for (int i = 0; i < 32 && ctx.Rip; i++) {
            char a[64];
            describe_address_raw(uintptr_t(ctx.Rip), a, sizeof a);
            RERROR("native", "    %s", a);
            if (!step_frame(ctx)) break;
        }
    }
    // Skip report::write(), icalls::trace_close() and log_close(): all take locks or allocate;
    // log_enter_emergency() already drained the queue and every RERROR above went straight to the file.
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_EXECUTE_HANDLER;
}

// abort() (std::terminate's too) runs no atexit callback: drain and write straight to the file.
void on_abort_signal(int) {
    log_enter_emergency();
    char phase[256];
    icalls::current_phase_copy(phase, sizeof phase);
    RERROR("native", "abort() [%s]", phase);
}

// Makes a path-valued environment variable absolute against the current (launch) directory, so it
// still names the same file after the host enters <work>/run. `prefix` is a value prefix that is
// not part of the path ("wav:" in RADICAL_AUDIO); values without it are left alone. Returns false,
// after saying why on stderr, if the path can't be resolved or the variable can't be set.
bool absolutize_env(const wchar_t* name, const wchar_t* prefix = L"") {
    const wchar_t* v = _wgetenv(name);
    if (!v || !*v) return true;
    std::wstring value = v;
    const size_t n = std::wcslen(prefix);
    if (value.compare(0, n, prefix) != 0 || value.size() == n) return true;
    std::wstring path;
    if (!full_path(value.substr(n), path)) {
        std::fprintf(stderr, "cannot resolve %s=%s: GetFullPathName failed (%lu)\n", narrow(name).c_str(),
                     narrow(value).c_str(), GetLastError());
        return false;
    }
    std::wstring resolved = std::wstring(prefix) + path;
    if (resolved == value) return true;
    if (errno_t e = _wputenv_s(name, resolved.c_str())) {
        std::fprintf(stderr, "cannot set %s=%s: _wputenv_s failed (%d)\n", narrow(name).c_str(),
                     narrow(resolved).c_str(), int(e));
        return false;
    }
    return true;
}

void usage() {
    std::fprintf(stderr,
                 "usage: radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]\n"
                 "               [--schemas <dir>] [--hand-scene] [--probe all|scene,find,resources,audio,settings,prefs,fields,input,testcalls]\n"
                 "               [--game-assembly <dll> --il2cpp-data <dir>] [--plugins <dir>]\n"
                 "               [--texture-pack <manifest> [--texture-budget <MiB>]]\n"
                 "  --frames N   stop after N frames; default 0: run until the game quits or the window is closed\n"
                 "exit codes: 0 normal end; 1 runtime error (no game data or scene, a failed probe, suspended with\n"
                 "            nothing able to give focus back); 2 bad arguments or input script; 3 native crash\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring game_dir, dump_path, work_dir, schema_dir, probe, game_assembly, il2cpp_data_dir, plugins_dir, pack_manifest;
    int64_t pack_budget_mib = -1;  // -1: none given (no cap)
    if (argc == 3 && std::wstring(argv[1]) == L"--check-steam-api") {
        std::string why;
        bool ok = host::valve_steam_api(argv[2], why);
        std::printf("%s: %s\n", narrow(argv[2]).c_str(), why.c_str());
        return ok ? 0 : 1;
    }
    int frames = 0;  // no limit
    bool ignore_quit = false, hand_scene = false;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--game" && i + 1 < argc) game_dir = argv[++i];
        else if (a == L"--frames" && i + 1 < argc) frames = _wtoi(argv[++i]);
        else if (a == L"--dump-icalls" && i + 1 < argc) dump_path = argv[++i];
        else if (a == L"--work" && i + 1 < argc) work_dir = argv[++i];
        else if (a == L"--ignore-quit") ignore_quit = true;
        else if (a == L"--schemas" && i + 1 < argc) schema_dir = argv[++i];
        else if (a == L"--hand-scene") hand_scene = true;
        else if (a == L"--probe" && i + 1 < argc) probe = argv[++i];
        else if (a == L"--game-assembly" && i + 1 < argc) game_assembly = argv[++i];
        else if (a == L"--il2cpp-data" && i + 1 < argc) il2cpp_data_dir = argv[++i];
        else if (a == L"--plugins" && i + 1 < argc) plugins_dir = argv[++i];
        else if (a == L"--texture-pack" && i + 1 < argc) pack_manifest = argv[++i];
        else if (a == L"--texture-budget" && i + 1 < argc) {
            if (!parse_mib(argv[++i], pack_budget_mib)) {
                std::fprintf(stderr, "--texture-budget takes a size in MiB\n");
                return 2;
            }
        }
        else if (a == L"--") break;  // the rest is ignored (e.g. Steam's %command%)
        else {
            usage();
            return 2;
        }
    }
    if (game_dir.empty()) {
        usage();
        return 2;
    }
    // Every path is resolved against the launch directory before the chdir below. One that can't be
    // resolved stops the run here (exit 2) rather than meaning something else after the chdir.
    auto resolve = [](const char* what, std::wstring& p) {
        if (full_path(p, p)) return true;
        std::fprintf(stderr, "cannot resolve %s %s: GetFullPathName failed (%lu)\n", what, narrow(p).c_str(),
                     GetLastError());
        return false;
    };
    if (!resolve("--game", game_dir)) return 2;
    if (!dump_path.empty() && !resolve("--dump-icalls", dump_path)) return 2;
    if (!game_assembly.empty() && !resolve("--game-assembly", game_assembly)) return 2;
    if (!il2cpp_data_dir.empty() && !resolve("--il2cpp-data", il2cpp_data_dir)) return 2;
    if (!plugins_dir.empty() && !resolve("--plugins", plugins_dir)) return 2;
    if (pack_manifest.empty())
        if (const wchar_t* e = _wgetenv(L"RADICAL_TEXTURE_PACK")) pack_manifest = e;
    if (pack_budget_mib < 0)
        if (const wchar_t* e = _wgetenv(L"RADICAL_TEXTURE_BUDGET"); e && *e)
            if (!parse_mib(e, pack_budget_mib)) {
                std::fprintf(stderr, "RADICAL_TEXTURE_BUDGET takes a size in MiB\n");
                return 2;
            }
    if (!pack_manifest.empty() && !resolve("--texture-pack", pack_manifest)) return 2;
    if (!pack_manifest.empty() && !exists(pack_manifest)) {
        std::fprintf(stderr, "no texture pack manifest %s\n", narrow(pack_manifest).c_str());
        return 2;
    }
    int64_t preload_mib = -1;
    if (const wchar_t* e = _wgetenv(L"RADICAL_TEXTURE_PRELOAD"); e && *e)
        if (!parse_mib(e, preload_mib)) {
            std::fprintf(stderr, "RADICAL_TEXTURE_PRELOAD takes a size in MiB\n");
            return 2;
        }
    if (pack_budget_mib >= 0 && pack_manifest.empty()) {
        std::fprintf(stderr, "--texture-budget needs --texture-pack\n");
        return 2;
    }
    // Code built from other IL needs the metadata built with it: the two go together.
    if (game_assembly.empty() != il2cpp_data_dir.empty()) {
        std::fprintf(stderr, "--game-assembly and --il2cpp-data go together\n");
        return 2;
    }
    if (!il2cpp_data_dir.empty() && !exists(il2cpp_data_dir + L"\\Metadata\\global-metadata.dat")) {
        std::fprintf(stderr, "no Metadata\\global-metadata.dat in --il2cpp-data %s\n", narrow(il2cpp_data_dir).c_str());
        return 2;
    }
    if (!game_assembly.empty()) {
        std::string why;
        if (!check_manifest(game_assembly, il2cpp_data_dir + L"\\Metadata\\global-metadata.dat", why)) {
            std::fprintf(stderr, "--game-assembly %s: %s\n", narrow(game_assembly).c_str(), why.c_str());
            return 2;
        }
    }
    if (!plugins_dir.empty() && !is_dir(plugins_dir)) {
        std::fprintf(stderr, "--plugins %s is not a folder\n", narrow(plugins_dir).c_str());
        return 2;
    }
    if (work_dir.empty()) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring e = exe;
        work_dir = e.substr(0, e.find_last_of(L"\\/")) + L"\\..\\work";
    }
    if (!resolve("--work", work_dir)) return 2;
    if (schema_dir.empty()) schema_dir = work_dir + L"\\typetrees";
    if (!resolve("--schemas", schema_dir)) return 2;
    const std::wstring run_dir = work_dir + L"\\run";
    const std::wstring sandbox_dir = work_dir + L"\\sandbox";
    if (!absolutize_env(L"RADICAL_INPUT_SCRIPT") || !absolutize_env(L"RADICAL_RENDER_PROBE_DIR") ||
        !absolutize_env(L"RADICAL_AUDIO", L"wav:") || !absolutize_env(L"RADICAL_TEST_CALLS") ||
        !absolutize_env(L"RADICAL_ICALL_TRACE"))
        return 2;
    CreateDirectoryW(work_dir.c_str(), nullptr);
    CreateDirectoryW(run_dir.c_str(), nullptr);
    CreateDirectoryW(sandbox_dir.c_str(), nullptr);
    CreateDirectoryW((sandbox_dir + L"\\temp").c_str(), nullptr);
    if (!SetCurrentDirectoryW(run_dir.c_str())) {
        std::fprintf(stderr, "cannot enter %s\n", narrow(run_dir).c_str());
        return 1;
    }
    // steam_api reads this from the working directory; without it RestartAppIfNecessary
    // relaunches the game through Steam.
    if (std::FILE* f = _wfopen((run_dir + L"\\steam_appid.txt").c_str(), L"w")) {
        std::fputs(kSteamAppId, f);
        std::fclose(f);
    }
    log_open(narrow(run_dir + L"\\radical.log").c_str());
    if (!pack_manifest.empty()) {
        render::texture_pack::OpenOptions options;
        if (preload_mib >= 0) options.preload_bytes = size_t(uint64_t(preload_mib) << 20);
        if (!render::texture_pack::open(narrow(pack_manifest),
                                        pack_budget_mib < 0 ? render::texture_pack::kNoBudget : size_t(uint64_t(pack_budget_mib) << 20),
                                        options))
            return 2;
    }
    g_report_path = narrow(run_dir + L"\\icall-report.txt");
    if (HMODULE self = GetModuleHandleW(nullptr)) {
        g_exe_base = reinterpret_cast<uintptr_t>(self);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_exe_base);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_exe_base + dos->e_lfanew);
        g_exe_size = nt->OptionalHeader.SizeOfImage;
    }
    AddVectoredExceptionHandler(1, first_chance);
    SetUnhandledExceptionFilter(unhandled);
    std::signal(SIGABRT, on_abort_signal);

    // The game's executable is "<name>.exe" next to "<name>_Data".
    std::wstring data_dir, exe_path;
    {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((game_dir + L"\\*_Data").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            data_dir = game_dir + L"\\" + fd.cFileName;
            std::wstring name = fd.cFileName;
            exe_path = game_dir + L"\\" + name.substr(0, name.size() - 5) + L".exe";
            FindClose(h);
        }
    }
    if (data_dir.empty()) {
        RERROR("host", "no *_Data folder in %s", narrow(game_dir).c_str());
        return 1;
    }
    const std::wstring game_plugins = data_dir + L"\\Plugins\\x86_64";
    g_plugins_dir = plugins_dir.empty() ? game_plugins : plugins_dir;
    if (!plugins_dir.empty()) {
        std::vector<std::wstring> missing;
        for (const std::wstring& dll : dlls_in(game_plugins))
            if (!exists(g_plugins_dir + L"\\" + dll)) missing.push_back(dll);
        if (!missing.empty()) {
            std::string list;
            for (const std::wstring& m : missing) list += " " + narrow(m);
            RERROR("host", "--plugins %s lacks the game's plugins:%s", narrow(g_plugins_dir).c_str(), list.c_str());
            std::fprintf(stderr, "--plugins %s lacks the game's plugins:%s\n", narrow(g_plugins_dir).c_str(), list.c_str());
            return 2;
        }
    }
    // Real Steam only: the installed steam_api64.dll and the one that would be loaded must both be Valve's.
    {
        std::vector<std::wstring> checked;
        for (const std::wstring& dir : {game_plugins, g_plugins_dir}) {
            const std::wstring dll = dir + L"\\steam_api64.dll";
            if (!exists(dll) || (!checked.empty() && checked[0] == dll)) continue;
            checked.push_back(dll);
            std::string why;
            if (!host::valve_signed(dll, why)) {
                RERROR("host", "refusing to run: %s is not Valve's steam_api64.dll (%s). Radical does no Steam "
                       "emulation; restore Valve's DLL (Steam: Verify integrity of game files).",
                       narrow(dll).c_str(), why.c_str());
                std::fprintf(stderr, "refusing to run: %s is not Valve's steam_api64.dll (%s)\n", narrow(dll).c_str(), why.c_str());
                log_close();
                return 1;
            }
            RLOG("host", "steam_api64.dll %s: %s", narrow(dll).c_str(), why.c_str());
        }
    }
    RLOG("host", "game %s", narrow(game_dir).c_str());
    RLOG("host", "data %s", narrow(data_dir).c_str());
    RLOG("host", "work %s", narrow(work_dir).c_str());
    RLOG("host", "plugins %s", narrow(g_plugins_dir).c_str());

    profile::set_main_thread();
    // The game data: settings now, scenes and assets once managed code is up.
    if (!assets::open(forward_slashes(narrow(data_dir)), forward_slashes(narrow(schema_dir))))
        RERROR("host", "game data not readable: running without it (the hand-built level0)");
    const assets::Settings& settings = assets::settings();

    const std::wstring ga_path = game_assembly.empty() ? game_dir + L"\\GameAssembly.dll" : game_assembly;
    g_game_assembly = LoadLibraryExW(ga_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_game_assembly) {
        RERROR("host", "LoadLibrary %s failed: %lu", narrow(ga_path).c_str(), GetLastError());
        return 1;
    }
    g_game_base = reinterpret_cast<uintptr_t>(g_game_assembly);
    {
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_game_base);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_game_base + dos->e_lfanew);
        g_game_size = nt->OptionalHeader.SizeOfImage;
    }
    icalls::set_game_module(g_game_base, g_game_size);
    RLOG("host", "GameAssembly.dll at %p, %llu bytes", g_game_assembly, (unsigned long long)g_game_size);
    player::timing::init();
    if (player::timing::deterministic()) {
        std::string why;
        if (patch_import(g_game_assembly, "bcrypt.dll", "BCryptGenRandom", reinterpret_cast<void*>(&fixed_gen_random), why))
            RLOG("host", "deterministic mode: class-library random seeds fixed");
        else
            RWARN("host", "deterministic mode: class-library random seeds NOT fixed (%s); runs may differ", why.c_str());
    }
    if (!il2cpp::load(resolve_export, nullptr)) return 1;

    const std::string data_u8 = narrow(data_dir);
    const std::string il2cpp_data = il2cpp_data_dir.empty() ? data_u8 + "\\il2cpp_data" : narrow(il2cpp_data_dir);
    RLOG("host", "GameAssembly %s; il2cpp_data %s", narrow(ga_path).c_str(), il2cpp_data.c_str());
    il2cpp::il2cpp_set_data_dir(il2cpp_data.c_str());
    il2cpp::il2cpp_set_config_dir((il2cpp_data + "\\etc").c_str());
    const std::string exe_u8 = narrow(exe_path);
    const char* game_argv[] = {exe_u8.c_str()};
    il2cpp::il2cpp_set_commandline_arguments(1, game_argv, nullptr);
    if (il2cpp::il2cpp_set_find_plugin_callback) il2cpp::il2cpp_set_find_plugin_callback(find_plugin);

    icalls::set_phase("il2cpp_init");
    RLOG("host", "il2cpp_init");
    if (!il2cpp::il2cpp_init("IL2CPP Root Domain")) {
        RERROR("host", "il2cpp_init failed");
        return 1;
    }
    RLOG("host", "il2cpp_init done");
    // Needs the domain, so after init: the AppDomain base becomes the game folder instead of ours.
    il2cpp::il2cpp_set_config(exe_u8.c_str());
    if (!managed::init()) return 1;
    if (!icalls::bind_all()) {
        RERROR("host", "no engine icalls found");
        return 1;
    }
    if (!dump_path.empty()) icalls::dump_names(narrow(dump_path).c_str());
    icalls::trace_init();

    player::state.data_path = forward_slashes(data_u8);
    {
        // Unity: <LocalLow>/<company>/<product>; ours: the same under the sandbox.
        std::wstring company = safe_component(widen(settings.company_name));
        std::wstring product = safe_component(widen(settings.product_name));
        std::wstring persistent = sandbox_dir + L"\\" + company + L"\\" + product;
        std::wstring prefs_dir = sandbox_dir + L"\\PlayerPrefs\\" + company;
        make_dirs(persistent);
        make_dirs(prefs_dir);
        player::state.persistent_data_path = forward_slashes(narrow(persistent));
        player::state.prefs_path = forward_slashes(narrow(prefs_dir + L"\\" + product + L".txt"));
        RLOG("host", "persistentDataPath %s; PlayerPrefs %s", player::state.persistent_data_path.c_str(),
             player::state.prefs_path.c_str());
    }
    player::state.temporary_cache_path = forward_slashes(narrow(sandbox_dir + L"\\temp"));
    player::state.streaming_assets_path = forward_slashes(data_u8) + "/StreamingAssets";

    player::engine_managed_init();

    player::Options options;
    options.frames = frames;
    options.ignore_quit = ignore_quit;
    options.hand_built_scene = hand_scene;
    options.probe = narrow(probe);
    options.game_dir = narrow(game_dir);
    options.data_dir = data_u8;
    options.work_dir = narrow(work_dir);
    options.sandbox_dir = narrow(sandbox_dir);
    options.report_path = g_report_path;
    int rc = player::run(options);
    icalls::trace_close();
    if (!log_close()) {
        RERROR("host", "the log file is incomplete: a write to it failed (exit 1)");
        if (rc == 0) rc = 1;
    }
    // Steam, InControl and the GC own threads we do not shut down; leave without unloading.
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), rc);
    return rc;
}

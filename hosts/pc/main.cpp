// radical.exe: runs a Unity IL2CPP game's own GameAssembly.dll without Unity's player.
//
//   radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]
//           [--schemas <dir>] [--probe <names>]
//           [--game-assembly <dll> [--il2cpp-data <dir>]] [--plugins <dir>]
//           [--steam-appid <id>] [--texture-pack <manifest> [--texture-budget <MiB>]] [--cg-programs <manifest>]
//           [--texture-subst <manifest>|none]
//           [-- ...]
//
// --game-assembly runs that GameAssembly.dll instead of the game's own (<game>/GameAssembly.dll). For
// IL2CPP builds it pairs with --il2cpp-data (Metadata/global-metadata.dat, Resources/) instead of
// <game>/<name>_Data/il2cpp_data; for dn2cpp builds (radical-manifest.txt carries "backend dn2cpp") no
// --il2cpp-data or global-metadata.dat is needed. The game data (scenes, assets, settings) is still the
// game's. That is how a build of the game's code from recovered or Mono IL (tools/recovered/build.py)
// runs against the user's own data. The DLL's own folder is searched first for its imports (baselib.dll).
// --game-assembly needs the manifest tools/recovered/build.py writes next to the DLL
// (radical-manifest.txt): the SHA-256 of the DLL (and of global-metadata.dat for IL2CPP builds). A DLL
// or metadata that doesn't match it stops the run (exit 2).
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
// --texture-subst reads a game port's texture substitution pack (runtime/render/texture_subst.h,
// docs/texture-subst.md): device-ready texels for the game's serialized Texture2D assets, read instead of their own
// data. Without it, the data folder's own pack (<name>_Data/radical-textures/manifest.bin) is used if it has one;
// "none" turns that off. RADICAL_TEXTURE_SUBST sets the same when the option isn't given. A pack that doesn't open, or
// that isn't the one the data's radical-textures.required names, stops the run (exit 2).
//
// --cg-programs loads a game port's Cg programs (runtime/render/program_source.h, docs/vita-shaders.md): the manifest
// (cg-programs.txt) and the files it names. The PC draws with the game's DXBC either way; the programs give the digests
// of what GXM would run (--probe programs, a texture pack's pass declarations). RADICAL_CG_PROGRAMS sets the same when
// the option isn't given. A manifest that doesn't load stops the run (exit 2).
//
// Store APIs: Radical is store-agnostic and does not check or assume Steam or any other store.
// When running an un-stubbed Steam binary on PC directly, --steam-appid <id> (non-zero uint32)
// writes steam_appid.txt into <work>/run so the game's steam_api64.dll finds it without
// relaunching through Steam; when omitted, any existing <work>/run/steam_appid.txt is removed.
//
// Everything after "--" is ignored, so radical can stand in a launcher command line
// (e.g. a Steam launch option "<path>/radical.exe" --game "<game dir>" -- %command%).
//
// Relative paths in --game, --work, --schemas, --dump-icalls, --game-assembly, --il2cpp-data, --plugins, --texture-pack,
// --texture-subst (and RADICAL_TEXTURE_SUBST),
// --cg-programs (and RADICAL_CG_PROGRAMS),
// RADICAL_ICALL_TRACE, RADICAL_INPUT_SCRIPT,
// RADICAL_RENDER_PROBE_DIR, RADICAL_AUDIO=wav:<path>, RADICAL_TEST_CALLS and RADICAL_TEST_CALLS_ALLOW=@<path> are
// resolved against the directory radical was launched from, before it changes directory.
//
// Runs with the working directory set to <work>/run (default work/ next to build/), writes
// radical.log and icall-report.txt there, and points Application.persistentDataPath at
// <work>/sandbox/<company>/<product> (Unity's rule, inside the sandbox). The game data is read
// with the type-tree schemas in --schemas (default <work>/typetrees, made by
// tools/typetrees/gen_schema.py). --probe runs test probes (runtime/player/probe.cpp) instead of the game.
//
// --frames N stops after N frames; without it (or with 0) the game runs until it quits or its
// window is closed. Exit codes: 0 the run ended normally; 1 a runtime error (no game data or
// scene, a failed probe, or the player suspended with nothing able to give focus back);
// 2 bad command-line arguments, a path (argument or variable above) that can't be resolved or
// set, or a bad RADICAL_INPUT_SCRIPT, or a --game-assembly or --plugins that fails its checks; 3 a native
// crash.
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "assets/assets.h"
#include "assets/scene.h"
#include "unwind.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/profile.h"
#include "core/sha256.h"
#include "gfx/gxm/shader_cache.h"
#include "player/bench.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/program_source.h"
#include "render/renderer.h"
#include "render/texture_budget.h"
#include "render/texture_pack.h"
#include "render/texture_subst.h"
#include "player/report.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "shader_sources_digest.h"

using namespace radical;

namespace {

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

// Non-zero unsigned 32-bit decimal integer (1..UINT32_MAX).
bool parse_steam_appid(const std::wstring& s, uint32_t& out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        v = v * 10 + uint64_t(c - L'0');
        if (v > UINT32_MAX) return false;
    }
    if (v == 0) return false;
    out = uint32_t(v);
    return true;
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

// Hardware-accelerated SHA-256 via Windows CNG (SHA-NI / AVX2); returns false to fall back to software Sha256.
bool sha256_file_cng(const std::wstring& path, uint8_t digest[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    DWORD obj_len = 0, got_prop = 0;
    bool ok = false;
    std::vector<uint8_t> hash_obj;  // CNG uses this buffer until BCryptDestroyHash, so it outlives `hash`
    BCRYPT_HASH_HANDLE hash = nullptr;
    HANDLE f = INVALID_HANDLE_VALUE;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof obj_len, &got_prop, 0) >= 0 &&
        obj_len > 0) {
        hash_obj.resize(obj_len);
        f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (f != INVALID_HANDLE_VALUE &&
            BCryptCreateHash(alg, &hash, hash_obj.data(), obj_len, nullptr, 0, 0) >= 0) {
            std::vector<uint8_t> buf(4 << 20);
            ok = true;
            for (;;) {
                DWORD n = 0;
                if (!ReadFile(f, buf.data(), DWORD(buf.size()), &n, nullptr)) {
                    ok = false;
                    break;
                }
                if (n == 0) break;
                if (BCryptHashData(hash, buf.data(), n, 0) < 0) {
                    ok = false;
                    break;
                }
            }
            if (ok && BCryptFinishHash(hash, digest, 32, 0) < 0) ok = false;
        }
    }
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// SHA-256 of a file as lowercase hex; empty if it can't be read.
std::string sha256_file(const std::wstring& path) {
    uint8_t digest[32];
    if (sha256_file_cng(path, digest)) return hex(digest, sizeof digest);
    std::FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return std::string();
    Sha256 h;
    std::vector<uint8_t> buf(1 << 20);
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) > 0) h.update(buf.data(), n);
    bool ok = !std::ferror(f);
    std::fclose(f);
    if (!ok) return std::string();
    h.finish(digest);
    return hex(digest, sizeof digest);
}

// radical-manifest.txt next to a --game-assembly DLL, written by tools/recovered/build.py's package stage.
// IL2CPP builds record "GameAssembly.dll <sha256>" and "global-metadata.dat <sha256>" (backend defaults to "il2cpp").
// dn2cpp builds record "backend dn2cpp" and "GameAssembly.dll <sha256>" (no global-metadata.dat required).
struct GameAssemblyManifest {
    std::string backend = "il2cpp";
    std::string dll_sha256;
    std::string metadata_sha256;
};

bool read_manifest(const std::wstring& dll, GameAssemblyManifest& out, std::string& why) {
    const std::wstring manifest = dll.substr(0, dll.find_last_of(L"\\/") + 1) + L"radical-manifest.txt";
    std::FILE* f = _wfopen(manifest.c_str(), L"rb");
    if (!f) {
        why = "no radical-manifest.txt next to it (the package stage of tools/recovered/build.py writes one)";
        return false;
    }
    out = GameAssemblyManifest{};
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        char name[128], value[128];
        if (std::sscanf(line, "%127s %127s", name, value) != 2) continue;
        if (std::strcmp(name, "backend") == 0) out.backend = value;
        else if (std::strcmp(name, "GameAssembly.dll") == 0) out.dll_sha256 = value;
        else if (std::strcmp(name, "global-metadata.dat") == 0) out.metadata_sha256 = value;
    }
    std::fclose(f);
    if (out.backend != "il2cpp" && out.backend != "dn2cpp") {
        why = "radical-manifest.txt names unknown backend '" + out.backend + "'";
        return false;
    }
    if (out.dll_sha256.empty()) {
        why = "radical-manifest.txt lacks a GameAssembly.dll hash";
        return false;
    }
    if (out.backend == "il2cpp" && out.metadata_sha256.empty()) {
        why = "radical-manifest.txt lacks a GameAssembly.dll or global-metadata.dat hash";
        return false;
    }
    return true;
}

bool check_manifest(const std::wstring& dll, const std::wstring& il2cpp_data_dir, std::string& backend_out,
                    std::string& why) {
    GameAssemblyManifest m;
    if (!read_manifest(dll, m, why)) return false;
    if (sha256_file(dll) != m.dll_sha256) {
        why = "the DLL's SHA-256 is not the manifest's: it isn't the build the manifest describes";
        return false;
    }
    if (m.backend == "dn2cpp") {
        if (!il2cpp_data_dir.empty()) {
            why = "--il2cpp-data is not used with a dn2cpp GameAssembly.dll";
            return false;
        }
        backend_out = m.backend;
        return true;
    }
    if (il2cpp_data_dir.empty()) {
        why = "IL2CPP --game-assembly requires --il2cpp-data";
        return false;
    }
    const std::wstring metadata = il2cpp_data_dir + L"\\Metadata\\global-metadata.dat";
    if (!exists(metadata)) {
        why = "no Metadata\\global-metadata.dat in --il2cpp-data " + narrow(il2cpp_data_dir);
        return false;
    }
    if (sha256_file(metadata) != m.metadata_sha256) {
        why = "--il2cpp-data's global-metadata.dat is not the one built with this DLL (SHA-256 differs from the manifest)";
        return false;
    }
    backend_out = m.backend;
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

bool step_frame(CONTEXT& ctx) { return pc_unwind::step_frame(ctx); }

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

// Exports every Vita Cg -> GXP compile job needed by the game's serialized shaders (all variants of every
// shader that matches a built-in or game Cg program, all vertex/fragment cross-variant pair alternates, plus
// GXM's two internal clear programs) without loading GameAssembly.dll or creating a GPU device.
int export_cg_jobs(const std::wstring& out_dir_w) {
    make_dirs(out_dir_w);
    const std::string out_dir = narrow(out_dir_w);
    serialize::AssetDatabase& db = assets::db();
    // assets::open() opens files lazily; exporting every shader's Cg jobs needs every serialized file in the data dir.
    db.discover();

    std::map<uint64_t, gfx::gxm::CgCompileJob> jobs;
    auto add_job = [&](gfx::Stage stage, const std::string& label, const std::string& source,
                       const std::vector<std::string>& defines) {
        const uint64_t key = gfx::gxm::cache_key(stage, source, defines);
        if (jobs.count(key)) return;
        gfx::gxm::CgCompileJob j;
        j.key = key;
        j.stage = stage;
        j.label = label;
        j.source = source;
        j.defines = defines;
        jobs.emplace(key, std::move(j));
    };

    // Always include GXM's two internal clear programs so runtime never needs SceShaccCg on device init.
    add_job(gfx::Stage::Vertex, "<gxm-clear> vertex", gfx::gxm::kClearVertexCg, {});
    add_job(gfx::Stage::Fragment, "<gxm-clear> fragment", gfx::gxm::kClearFragmentCg, {});

    size_t shaders_seen = 0, shaders_with_cg = 0;
    for (serialize::SerializedFile* f : db.files()) {
        for (const serialize::ObjectInfo& info : f->objects()) {
            if (f->object_class_id(info) != 48) continue;
            auto sd = render::load_shader(db, serialize::ObjectHandle{f, &info});
            if (!sd) continue;
            shaders_seen++;
            bool had_cg = false;
            for (const render::SubShader& sub : sd->subshaders) {
                for (size_t pi = 0; pi < sub.passes.size(); pi++) {
                    const render::ShaderPass& pass = sub.passes[pi];
                    // Only materialize variants for passes with a built-in or game Cg program;
                    // unported shaders have no Vita Cg jobs to export, and passes whose programs
                    // restrict allowed_keywords skip disallowed variants without decompressing them.
                    auto has_pass_cg = [&](const std::vector<render::CgProgram>& list) {
                        for (const render::CgProgram& p : list)
                            if (p.pass == int(pi) && p.shader == sd->name) return true;
                        return false;
                    };
                    if (!has_pass_cg(render::game_cg_programs()) && !has_pass_cg(render::builtin_cg_programs()))
                        continue;
                    auto variant_kws = [](const render::ProgramVariant& v) -> const std::vector<std::string>& {
                        static const std::vector<std::string> empty;
                        if (v.materialized) return v.key.keywords;
                        return v.deferred ? v.deferred->keyword_names : empty;
                    };
                    auto variant_allowed = [&](const std::vector<std::string>& kws) {
                        auto check = [&](const std::vector<render::CgProgram>& list) {
                            for (const render::CgProgram& p : list) {
                                if (p.pass != int(pi) || p.shader != sd->name) continue;
                                if (p.allowed_keywords.empty()) return true;
                                bool ok = true;
                                for (const std::string& k : kws)
                                    if (std::find(p.allowed_keywords.begin(), p.allowed_keywords.end(), k) ==
                                        p.allowed_keywords.end()) {
                                        ok = false;
                                        break;
                                    }
                                if (ok) return true;
                            }
                            return false;
                        };
                        return check(render::game_cg_programs()) || check(render::builtin_cg_programs());
                    };
                    auto emit_variant = [&](const render::ProgramVariant& v, const render::CgProgram* cg) {
                        if (!cg) return;
                        had_cg = true;
                        const bool vert = v.key.stage == gfx::Stage::Vertex;
                        const std::vector<std::string> defs = render::cg_defines(v.key, v.layout);
                        std::string label = sd->name + " pass " + std::to_string(pi) + (vert ? " vs" : " fs");
                        if (!v.key.keywords.empty()) {
                            label += " [";
                            for (size_t k = 0; k < v.key.keywords.size(); k++)
                                label += (k ? " " : "") + v.key.keywords[k];
                            label += "]";
                        }
                        add_job(v.key.stage, label, vert ? cg->vertex : cg->fragment, defs);
                    };
                    std::vector<const render::ProgramVariant*> active_vs, active_ps;
                    for (const render::ProgramVariant& vs : pass.vs.variants) {
                        if (!variant_allowed(variant_kws(vs))) continue;
                        render::ensure_variant_ready(vs);
                        active_vs.push_back(&vs);
                        emit_variant(vs, vs.cg);
                    }
                    for (const render::ProgramVariant& ps : pass.ps.variants) {
                        if (!variant_allowed(variant_kws(ps))) continue;
                        render::ensure_variant_ready(ps);
                        active_ps.push_back(&ps);
                        emit_variant(ps, ps.cg);
                    }
                    for (const render::ProgramVariant* vs : active_vs) {
                        for (const render::ProgramVariant* ps : active_ps) {
                            const render::CgProgram* pair_cg = render::pick_cg_pair_program(
                                vs->cg, ps->cg, vs->key.shader, vs->key.pass, vs->key.keywords, ps->key.keywords);
                            if (!pair_cg) continue;
                            if (pair_cg != vs->cg) emit_variant(*vs, pair_cg);
                            if (pair_cg != ps->cg) emit_variant(*ps, pair_cg);
                        }
                    }
                }
            }
            if (had_cg) shaders_with_cg++;
        }
    }

    std::vector<gfx::gxm::CgCompileJob> ordered;
    ordered.reserve(jobs.size());
    for (auto& kv : jobs) ordered.push_back(std::move(kv.second));
    const std::vector<uint8_t> bin = gfx::gxm::encode_cg_jobs(ordered);

    const std::string bin_path = out_dir + "/cg-jobs.bin";
    const std::string tsv_path = out_dir + "/cg-jobs.tsv";
    {
        std::FILE* bf = std::fopen(bin_path.c_str(), "wb");
        if (!bf || (!bin.empty() && std::fwrite(bin.data(), 1, bin.size(), bf) != bin.size())) {
            if (bf) std::fclose(bf);
            RERROR("host", "--export-cg-jobs: failed to write %s", bin_path.c_str());
            return 1;
        }
        std::fclose(bf);
    }
    {
        std::FILE* tf = std::fopen(tsv_path.c_str(), "wb");
        if (!tf) {
            RERROR("host", "--export-cg-jobs: failed to write %s", tsv_path.c_str());
            return 1;
        }
        std::fprintf(tf, "key\tstage\tlabel\tdefines\n");
        for (const gfx::gxm::CgCompileJob& j : ordered) {
            std::string defs;
            for (size_t i = 0; i < j.defines.size(); i++) defs += (i ? " " : "") + j.defines[i];
            std::fprintf(tf, "%016llx\t%s\t%s\t%s\n", (unsigned long long)j.key,
                         j.stage == gfx::Stage::Vertex ? "vs" : "fs", j.label.c_str(), defs.c_str());
        }
        std::fclose(tf);
    }
    RLOG("host", "--export-cg-jobs: %zu unique GXP compile jobs from %zu shaders (%zu with Cg programs) -> %s (%zu bytes)",
         ordered.size(), shaders_seen, shaders_with_cg, bin_path.c_str(), bin.size());
    std::fprintf(stdout, "cg-jobs: %zu unique jobs from %zu shaders (%zu with Cg programs) -> %s\n", ordered.size(),
                 shaders_seen, shaders_with_cg, bin_path.c_str());
    return 0;
}

void usage() {
    std::fprintf(stderr,
                 "usage: radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]\n"
                 "               [--schemas <dir>] [--probe all|scene,find,resources,audio,settings,prefs,fields,input,testcalls]\n"
                 "               [--game-assembly <dll> [--il2cpp-data <dir>]] [--plugins <dir>]\n"
                 "               [--steam-appid <id>] [--texture-pack <manifest> [--texture-budget <MiB>]]\n"
                 "               [--cg-programs <manifest>] [--texture-subst <manifest>|none]\n"
                 "  --frames N         stop after N frames; default 0: run until the game quits or the window is closed\n"
                 "  --steam-appid <id>  optional: write steam_appid.txt (1..4294967295) in <work>/run for un-stubbed\n"
                 "                      Steam binaries; when omitted, any existing steam_appid.txt is removed\n"
                 "exit codes: 0 normal end; 1 runtime error (no game data or scene, a failed probe, suspended with\n"
                 "            nothing able to give focus back); 2 bad arguments or input script; 3 native crash\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring game_dir, dump_path, work_dir, schema_dir, probe, game_assembly, il2cpp_data_dir, plugins_dir,
        pack_manifest, cg_manifest, subst_manifest, export_cg_jobs_dir;
    uint32_t steam_appid = 0;
    int64_t pack_budget_mib = -1;  // -1: none given (no cap)
    int frames = 0;  // no limit
    bool ignore_quit = false;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--game" && i + 1 < argc) game_dir = argv[++i];
        else if (a == L"--frames" && i + 1 < argc) frames = _wtoi(argv[++i]);
        else if (a == L"--dump-icalls" && i + 1 < argc) dump_path = argv[++i];
        else if (a == L"--work" && i + 1 < argc) work_dir = argv[++i];
        else if (a == L"--ignore-quit") ignore_quit = true;
        else if (a == L"--schemas" && i + 1 < argc) schema_dir = argv[++i];
        else if (a == L"--probe" && i + 1 < argc) probe = argv[++i];
        else if (a == L"--game-assembly" && i + 1 < argc) game_assembly = argv[++i];
        else if (a == L"--il2cpp-data" && i + 1 < argc) il2cpp_data_dir = argv[++i];
        else if (a == L"--plugins" && i + 1 < argc) plugins_dir = argv[++i];
        else if (a == L"--steam-appid" && i + 1 < argc) {
            if (!parse_steam_appid(argv[++i], steam_appid)) {
                std::fprintf(stderr, "--steam-appid takes a non-zero unsigned 32-bit integer (1..4294967295)\n");
                return 2;
            }
        }
        else if (a == L"--texture-pack" && i + 1 < argc) pack_manifest = argv[++i];
        else if (a == L"--cg-programs" && i + 1 < argc) cg_manifest = argv[++i];
        else if (a == L"--texture-subst" && i + 1 < argc) subst_manifest = argv[++i];
        else if (a == L"--export-cg-jobs" && i + 1 < argc) export_cg_jobs_dir = argv[++i];
        else if (a == L"--shader-sources-digest") {
            std::printf("%s\n", RADICAL_SHADER_SOURCES_DIGEST);
            return 0;
        }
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
    const char* bench = player::bench_entry();
    if (game_dir.empty() && !(bench && !game_assembly.empty())) {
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
    if (!game_dir.empty() && !resolve("--game", game_dir)) return 2;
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
    if (!export_cg_jobs_dir.empty() && !resolve("--export-cg-jobs", export_cg_jobs_dir)) return 2;
    if (!pack_manifest.empty() && !resolve("--texture-pack", pack_manifest)) return 2;
    if (!pack_manifest.empty() && !exists(pack_manifest)) {
        std::fprintf(stderr, "no texture pack manifest %s\n", narrow(pack_manifest).c_str());
        return 2;
    }
    if (cg_manifest.empty())
        if (const wchar_t* e = _wgetenv(L"RADICAL_CG_PROGRAMS")) cg_manifest = e;
    if (subst_manifest.empty())
        if (const wchar_t* e = _wgetenv(L"RADICAL_TEXTURE_SUBST")) subst_manifest = e;
    if (!subst_manifest.empty() && subst_manifest != L"none") {
        if (!resolve("--texture-subst", subst_manifest)) return 2;
        if (!exists(subst_manifest)) {
            std::fprintf(stderr, "no texture substitution manifest %s\n", narrow(subst_manifest).c_str());
            return 2;
        }
    }
    if (!cg_manifest.empty() && !resolve("--cg-programs", cg_manifest)) return 2;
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
    // Code built from other IL needs its manifest checked; IL2CPP builds require --il2cpp-data, while
    // dn2cpp builds carry all metadata inside the DLL and take no --il2cpp-data.
    std::string game_assembly_backend = "il2cpp";
    if (game_assembly.empty() && !il2cpp_data_dir.empty()) {
        std::fprintf(stderr, "--il2cpp-data requires --game-assembly\n");
        return 2;
    }
    if (!game_assembly.empty()) {
        std::string why;
        if (!check_manifest(game_assembly, il2cpp_data_dir, game_assembly_backend, why)) {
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
        !absolutize_env(L"RADICAL_TEST_CALLS_ALLOW", L"@") ||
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
    log_open(narrow(run_dir + L"\\radical.log").c_str());
    // Optional: when running an un-stubbed Steam binary, --steam-appid writes steam_appid.txt in the
    // working directory so steam_api64.dll finds it without relaunching through Steam. When omitted,
    // remove any stale steam_appid.txt so an ID from an earlier run does not stay in effect.
    const std::wstring appid_path = run_dir + L"\\steam_appid.txt";
    if (steam_appid != 0) {
        const std::string text = std::to_string(steam_appid);
        std::FILE* f = _wfopen(appid_path.c_str(), L"wb");
        bool ok = false;
        int err = errno;
        if (f) {
            ok = std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0;
            if (!ok) err = errno;
            if (std::fclose(f) != 0 && ok) {
                ok = false;
                err = errno;
            }
        }
        if (!ok) {
            RERROR("host", "cannot write %s: %s", narrow(appid_path).c_str(), std::strerror(err));
            std::fprintf(stderr, "cannot write %s: %s\n", narrow(appid_path).c_str(), std::strerror(err));
            log_close();
            return 1;
        }
    } else if (!DeleteFileW(appid_path.c_str())) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND) {
            RERROR("host", "cannot remove stale %s: error %lu", narrow(appid_path).c_str(), err);
            std::fprintf(stderr, "cannot remove stale %s: error %lu\n", narrow(appid_path).c_str(), err);
            log_close();
            return 1;
        }
    }
    if (!cg_manifest.empty()) {
        // Before anything loads a shader: a pass's Cg digest is made when its shader loads.
        std::string why;
        if (!render::load_cg_programs(narrow(cg_manifest), why)) {
            RERROR("host", "--cg-programs: %s", why.c_str());
            std::fprintf(stderr, "--cg-programs: %s\n", why.c_str());
            log_close();
            return 2;
        }
    }
    if (!pack_manifest.empty()) {
        render::texture_pack::OpenOptions options;
        if (preload_mib >= 0) options.preload_bytes = size_t(uint64_t(preload_mib) << 20);
        options.cache_dir = narrow(run_dir);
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
    if (!game_dir.empty()) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((game_dir + L"\\*_Data").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            data_dir = game_dir + L"\\" + fd.cFileName;
            std::wstring name = fd.cFileName;
            exe_path = game_dir + L"\\" + name.substr(0, name.size() - 5) + L".exe";
            FindClose(h);
        }
        if (data_dir.empty()) {
            RERROR("host", "no *_Data folder in %s", narrow(game_dir).c_str());
            return 1;
        }
    } else {
        data_dir = run_dir;
        exe_path = game_assembly;
    }
    const std::wstring game_plugins = data_dir + L"\\Plugins\\x86_64";
    g_plugins_dir = plugins_dir.empty() ? game_plugins : plugins_dir;
    if (!plugins_dir.empty() && !game_dir.empty()) {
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
    RLOG("host", "game %s", game_dir.empty() ? "(none - bench mode)" : narrow(game_dir).c_str());
    RLOG("host", "data %s", narrow(data_dir).c_str());
    RLOG("host", "work %s", narrow(work_dir).c_str());
    RLOG("host", "plugins %s", narrow(g_plugins_dir).c_str());

    profile::set_main_thread();
    // The game data: settings now, scenes and assets once managed code is up.
    if (bench) {
        RLOG("host", "bench mode (%s): skipping game data open", bench);
    } else {
        if (!assets::open(forward_slashes(narrow(data_dir)), forward_slashes(narrow(schema_dir))))
            RERROR("host", "game data not readable: the player will stop before the first scene");
        // Before any texture loads: a listed texture is read from the pack, never from its own data.
        if (!render::texture_subst::open_for_data(forward_slashes(narrow(data_dir)),
                                                  subst_manifest == L"none" ? "none" : narrow(subst_manifest))) {
            std::fprintf(stderr, "the texture substitution pack can't be opened (radical.log has why)\n");
            log_close();
            return 2;
        }
    }
    const assets::Settings& settings = assets::settings();

    if (!export_cg_jobs_dir.empty()) {
        int rc = export_cg_jobs(export_cg_jobs_dir);
        log_close();
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), rc);
        return rc;
    }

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
    if (game_assembly_backend == "dn2cpp") {
        RLOG("host", "GameAssembly %s (backend dn2cpp)", narrow(ga_path).c_str());
        il2cpp::il2cpp_set_data_dir(data_u8.c_str());
        il2cpp::il2cpp_set_config_dir((data_u8 + "\\etc").c_str());
    } else {
        const std::string il2cpp_data = il2cpp_data_dir.empty() ? data_u8 + "\\il2cpp_data" : narrow(il2cpp_data_dir);
        RLOG("host", "GameAssembly %s; il2cpp_data %s", narrow(ga_path).c_str(), il2cpp_data.c_str());
        il2cpp::il2cpp_set_data_dir(il2cpp_data.c_str());
        il2cpp::il2cpp_set_config_dir((il2cpp_data + "\\etc").c_str());
    }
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

    if (!probe.empty()) assets::set_keep_field_results(true);
    player::set_probe_runner(&player::run_probes);
    render::set_render_probe_hooks({&render::probe_before_cameras, &render::probe_after_cameras});
    player::engine_managed_init();

    int rc = 0;
    if (bench) {
        rc = player::run_bench(bench, g_report_path);
    } else {
        player::Options options;
        options.frames = frames;
        options.ignore_quit = ignore_quit;
        options.probe = narrow(probe);
        options.game_dir = narrow(game_dir);
        options.data_dir = data_u8;
        options.work_dir = narrow(work_dir);
        options.sandbox_dir = narrow(sandbox_dir);
        options.report_path = g_report_path;
        rc = player::run(options);
    }
    icalls::trace_close();
    if (!log_close()) {
        RERROR("host", "the log file is incomplete: a write to it failed (exit 1)");
        if (rc == 0) rc = 1;
    }
    // Native plugins and the GC may own threads we do not shut down; leave without unloading.
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), rc);
    return rc;
}

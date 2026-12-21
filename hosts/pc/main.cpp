// radical.exe: Windows host for Radical (OS glue over hosts/common/host_common.cpp).
//
//   radical --game <game dir> [--frames N] [--dump-icalls <file>] [--work <dir>] [--ignore-quit]
//           [--schemas <dir>] [--probe <names>]
//           [--game-assembly <dll> [--il2cpp-data <dir>]] [--plugins <dir>]
//           [--steam-appid <id>] [--texture-pack <manifest> [--texture-budget <MiB>]] [--cg-programs <manifest>]
//           [--texture-subst <manifest>|none] [--export-cg-jobs <dir>] [--shader-sources-digest]
//           [-- ...]
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common/host_common.h"
#include "core/log.h"
#include "core/sha256.h"
#include "player/timing.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "unwind.h"

using namespace radical;

namespace {

std::string narrow(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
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

// Makes `p` absolute against the current directory, without trailing separators (a drive root
// keeps its own). GetFullPathNameW is asked for the size first, then fills a heap buffer of that
// size. False if either call fails, with `out` untouched.
bool win_full_path(const std::string& in, std::string& out, std::string& err) {
    const std::wstring p = widen(in);
    DWORD need = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (need == 0) {
        err = "GetFullPathName failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    std::vector<wchar_t> buf(need);
    DWORD n = GetFullPathNameW(p.c_str(), need, buf.data(), nullptr);
    if (n == 0 || n >= need) {  // failed, or the result no longer fits
        err = "GetFullPathName failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    std::wstring r(buf.data(), n);
    while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
    out = narrow(r);
    return true;
}

bool exists_w(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

bool win_exists(const std::string& p) { return exists_w(widen(p)); }

bool win_is_dir(const std::string& p) {
    DWORD a = GetFileAttributesW(widen(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// Creates a directory and its parents, preserving drive roots, UNC \\server\share roots, and \\?\ prefixes.
void win_make_dirs(const std::string& path) {
    const std::wstring p = widen(path);
    auto is_sep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    size_t start = 0;
    if (p.size() >= 8 && is_sep(p[0]) && is_sep(p[1]) && p[2] == L'?' && is_sep(p[3]) &&
        (p[4] == L'U' || p[4] == L'u') && (p[5] == L'N' || p[5] == L'n') && (p[6] == L'C' || p[6] == L'c') &&
        is_sep(p[7])) {
        // Extended UNC path: \\?\UNC\server\share\...
        size_t pos = 8;
        while (pos < p.size() && !is_sep(p[pos])) pos++;
        if (pos >= p.size()) return;
        pos++;
        while (pos < p.size() && !is_sep(p[pos])) pos++;
        if (pos >= p.size()) return;
        start = pos + 1;
    } else if (p.size() >= 4 && is_sep(p[0]) && is_sep(p[1]) && (p[2] == L'?' || p[2] == L'.') && is_sep(p[3])) {
        // Extended or device path: \\?\C:\...
        if (p.size() >= 6 && p[5] == L':') {
            start = (p.size() >= 7 && is_sep(p[6])) ? 7 : 6;
        } else {
            size_t pos = 4;
            while (pos < p.size() && !is_sep(p[pos])) pos++;
            if (pos >= p.size()) return;
            start = pos + 1;
        }
    } else if (p.size() >= 2 && is_sep(p[0]) && is_sep(p[1])) {
        // UNC path: \\server\share\...
        size_t pos = 2;
        while (pos < p.size() && !is_sep(p[pos])) pos++;
        if (pos >= p.size()) return;
        pos++;
        while (pos < p.size() && !is_sep(p[pos])) pos++;
        if (pos >= p.size()) return;
        start = pos + 1;
    } else if (p.size() >= 2 && p[1] == L':') {
        start = (p.size() >= 3 && is_sep(p[2])) ? 3 : 2;
    } else if (!p.empty() && is_sep(p[0])) {
        start = 1;
    }
    for (size_t i = start; i <= p.size(); i++) {
        if (i > start && (i == p.size() || is_sep(p[i])) && !is_sep(p[i - 1])) {
            CreateDirectoryW(p.substr(0, i).c_str(), nullptr);
        }
    }
}

bool win_chdir_to(const std::string& path, std::string& err) {
    if (SetCurrentDirectoryW(widen(path).c_str())) return true;
    err = "error " + std::to_string(GetLastError());
    return false;
}

std::FILE* win_fopen_rb(const std::string& path) { return _wfopen(widen(path).c_str(), L"rb"); }
std::FILE* win_fopen_wb(const std::string& path) { return _wfopen(widen(path).c_str(), L"wb"); }

bool win_remove_file_if_exists(const std::string& path, std::string& err) {
    if (DeleteFileW(widen(path).c_str())) return true;
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND) return true;
    err = "error " + std::to_string(e);
    return false;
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

host::Platform make_platform();

std::string win_sha256_file(const std::string& path) {
    uint8_t digest[32];
    if (sha256_file_cng(widen(path), digest)) return hex(digest, sizeof digest);
    return host::sha256_file_software(path, make_platform());
}

std::string win_exe_dir() {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), DWORD(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            const std::wstring e(buf.data(), n);
            const size_t slash = e.find_last_of(L"\\/");
            return slash == std::wstring::npos ? "." : narrow(e.substr(0, slash));
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
}

bool win_get_env(const char* name, std::string& out) {
    const wchar_t* v = _wgetenv(widen(name).c_str());
    if (!v) return false;
    out = narrow(v);
    return true;
}

bool win_set_env(const char* name, const std::string& value, std::string& err) {
    if (errno_t e = _wputenv_s(widen(name).c_str(), widen(value).c_str())) {
        err = "_wputenv_s failed (" + std::to_string(int(e)) + ")";
        return false;
    }
    return true;
}

// The game's executable is "<name>.exe" next to "<name>_Data".
bool win_find_data_dir(const std::string& game_dir, std::string& data_dir, std::string& exe_path) {
    const std::wstring gd = widen(game_dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((gd + L"\\*_Data").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        const std::wstring name = fd.cFileName;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && name.size() > 5) {
            data_dir = narrow(gd + L"\\" + name);
            exe_path = narrow(gd + L"\\" + name.substr(0, name.size() - 5) + L".exe");
            found = true;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}

// The names of the *.dll files in a folder (none if it doesn't exist).
std::vector<std::string> win_list_plugins(const std::string& dir) {
    std::vector<std::string> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((widen(dir) + L"\\*.dll").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(narrow(fd.cFileName));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// --- GameAssembly and plugins -----------------------------------------------------------------

HMODULE g_game_assembly = nullptr;
uintptr_t g_game_base = 0, g_game_size = 0;
uintptr_t g_exe_base = 0, g_exe_size = 0;
std::wstring g_plugins_dir;
host::PluginPathCache<std::wstring> g_plugin_paths;  // stable storage: libil2cpp keeps the pointers we return

void* resolve_export(const char* name, void*) {
    return reinterpret_cast<void*>(GetProcAddress(g_game_assembly, name));
}

void win_set_plugins_dir(const std::string& dir) { g_plugins_dir = widen(dir); }

const Il2CppNativeChar* find_plugin(const Il2CppNativeChar* name) {
    if (!name || !*name) return name;
    std::wstring n = name;
    if (n.find(L'\\') == std::wstring::npos && n.find(L'/') == std::wstring::npos) {
        for (const std::wstring& candidate : {g_plugins_dir + L"\\" + n, g_plugins_dir + L"\\" + n + L".dll"}) {
            if (exists_w(candidate)) {
                const wchar_t* stored = g_plugin_paths.intern(candidate);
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

bool win_load_game_assembly(const std::string& ga_path) {
    const std::wstring ga_w = widen(ga_path);
    g_game_assembly = LoadLibraryExW(ga_w.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!g_game_assembly) {
        RERROR("host", "LoadLibrary %s failed: %lu", ga_path.c_str(), GetLastError());
        return false;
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
    return il2cpp::load(resolve_export, nullptr);
}

// --- Native crash reporting -------------------------------------------------------------------
// Every handler below runs in an SEH, VEH or signal context where any user-mode lock (the heap,
// the loader lock, icalls::g_first, the log queue) may already be held by a crashed or paused
// thread. They must not allocate or take blocking locks.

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

void win_install_crash_handlers() {
    if (HMODULE self = GetModuleHandleW(nullptr)) {
        g_exe_base = reinterpret_cast<uintptr_t>(self);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_exe_base);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_exe_base + dos->e_lfanew);
        g_exe_size = nt->OptionalHeader.SizeOfImage;
    }
    AddVectoredExceptionHandler(1, first_chance);
    SetUnhandledExceptionFilter(unhandled);
    std::signal(SIGABRT, on_abort_signal);
}

[[noreturn]] void win_fast_exit(int rc) {
    // Native plugins and the GC may own threads we do not shut down; leave without unloading.
    // Flush stdout only: fflush(nullptr) locks stderr and can deadlock if the log console thread is blocked on a pipe.
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), rc);
    std::_Exit(rc);
}

host::Platform make_platform() {
    host::Platform p;
    p.path_sep = '\\';
    p.default_game_assembly = "GameAssembly.dll";
    p.full_path = &win_full_path;
    p.exists = &win_exists;
    p.is_dir = &win_is_dir;
    p.make_dirs = &win_make_dirs;
    p.chdir_to = &win_chdir_to;
    p.fopen_rb = &win_fopen_rb;
    p.fopen_wb = &win_fopen_wb;
    p.remove_file_if_exists = &win_remove_file_if_exists;
    p.sha256_file = &win_sha256_file;
    p.exe_dir = &win_exe_dir;
    p.get_env = &win_get_env;
    p.set_env = &win_set_env;
    p.find_data_dir = &win_find_data_dir;
    p.list_plugins = &win_list_plugins;
    p.to_unity_path = &forward_slashes;
    p.install_crash_handlers = &win_install_crash_handlers;
    p.set_plugins_dir = &win_set_plugins_dir;
    p.find_plugin_callback = &find_plugin;
    p.load_game_assembly = &win_load_game_assembly;
    p.fast_exit = &win_fast_exit;
    return p;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    args.reserve(argc > 1 ? size_t(argc - 1) : 0);
    for (int i = 1; i < argc; i++) args.push_back(narrow(argv[i]));
    return host::run(args, make_platform());
}

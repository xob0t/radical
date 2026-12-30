// Console compatibility shim for Windows .NET CoreLib P/Invokes emitted when
// transpiling on a Windows host SDK (CreateFileW, ReadFile, WriteFile,
// QueryPerformanceCounter, etc.), backed by vitasdk or libnx. MIT License.
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__vita__) || defined(__SWITCH__) || defined(_WIN32)
#include <malloc.h>
#endif

#include "win32_bcrypt_aes.h"
#include "win32_bcrypt_hash.h"
#include "win32_shim_logic.h"
#include "../core/mutex.h"  // the bridge builds with runtime/dn2cpp on the include path only

#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/rng.h>
#include <psp2/kernel/threadmgr.h>

// The engine's descriptor budget (serialize/io_vita.cpp), when the engine is linked: a console process has few
// descriptors and the loader's pool keeps some, so the game's own files open through it. Weak, for a link without it.
extern "C" int radical_io_open(const char* path, int flags, int mode, int held) __attribute__((weak));
extern "C" int radical_io_close(int fd, int held) __attribute__((weak));
extern "C" int radical_profile_is_enabled() __attribute__((weak));
extern "C" void* radical_profile_get_counter(const char* name) __attribute__((weak));
extern "C" void radical_profile_scope_enter(void* counter, void* token, size_t token_size) __attribute__((weak));
extern "C" void radical_profile_scope_leave(void* token) __attribute__((weak));
#endif

#if defined(__vita__) || defined(__SWITCH__)
extern "C" const uint16_t* radical_dn2cpp_get_command_line_utf16() __attribute__((weak));
#include "win32_file_io.h"
#define RADICAL_CONSOLE_IO 1
#endif

namespace {

#ifdef __vita__
struct Win32ProfileScope {
    alignas(8) unsigned char token_[64];
    bool active_ = false;
    explicit Win32ProfileScope(void* (*get_counter)()) {
        if (!radical_profile_is_enabled || !radical_profile_is_enabled()) return;
        void* c = get_counter();
        if (!c || !radical_profile_scope_enter) return;
        radical_profile_scope_enter(c, token_, sizeof(token_));
        active_ = true;
    }
    ~Win32ProfileScope() {
        if (active_ && radical_profile_scope_leave) radical_profile_scope_leave(token_);
    }
    Win32ProfileScope(const Win32ProfileScope&) = delete;
    Win32ProfileScope& operator=(const Win32ProfileScope&) = delete;
};

#define WIN32_PROFILE_SCOPE(var_name, counter_name)                                                \
    Win32ProfileScope var_name([]() -> void* {                                                     \
        static void* c = radical_profile_get_counter ? radical_profile_get_counter(counter_name)   \
                                                     : nullptr;                                    \
        return c;                                                                                  \
    })
#else
#define WIN32_PROFILE_SCOPE(var_name, counter_name) ((void)0)
#endif

namespace ws = radical::win32shim;
using namespace radical::win32shim;

thread_local uint32_t g_last_error = 0;

struct FdEntry {
    radical::platform::Mutex mu;
    bool writable = false;
    std::string path;

    explicit FdEntry(bool is_writable = false, std::string p = {}) : writable(is_writable), path(std::move(p)) {}
};

radical::platform::Mutex g_fd_table_mu;
std::unordered_map<int, std::shared_ptr<FdEntry>> g_fd_entries;

// Leaf lock guarding g_stat_cache: never calls sceIo* or acquires any other lock while held.
radical::platform::Mutex g_stat_cache_mu;
#ifdef __SWITCH__
// The PAL and dn2cpp's stdio intrinsics also write through newlib. Never
// reuse a positive or negative result across these independent paths.
StatCache g_stat_cache{0};
#else
StatCache g_stat_cache;
#endif

uint64_t stat_cache_generation() {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return g_stat_cache.generation();
}

bool stat_cache_get(const std::string& path, CachedStat& out) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return g_stat_cache.get(path, out);
}

bool stat_cache_is_known_file(const std::string& path) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return g_stat_cache.is_known_file(path);
}

bool stat_cache_is_known_dir(const std::string& path) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return g_stat_cache.is_known_dir(path);
}

void stat_cache_put_stat(uint64_t expected_gen, const std::string& path, const CachedStat& st) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    g_stat_cache.put_stat_if_unchanged(expected_gen, path, st);
}


uint64_t stat_cache_invalidate(const std::string& path) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return g_stat_cache.invalidate(path);
}

uint64_t stat_cache_invalidate_two(const std::string& a, const std::string& b) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    g_stat_cache.invalidate(a);
    return g_stat_cache.invalidate(b);
}

uint64_t stat_cache_invalidate_many(const std::string& a, const std::string& b, const std::string& c = {},
                                    const std::string& d = {}) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    g_stat_cache.invalidate(a);
    g_stat_cache.invalidate(b);
    if (!c.empty()) g_stat_cache.invalidate(c);
    if (!d.empty()) g_stat_cache.invalidate(d);
    return g_stat_cache.generation();
}

uint64_t stat_cache_invalidate_tree(const std::string& dir) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return g_stat_cache.invalidate_tree(dir);
}

void stat_cache_commit_kind(uint64_t expected_gen, const std::string& path, CachedPathKind kind) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    g_stat_cache.commit_kind(expected_gen, path, kind);
}

void stat_cache_commit_move_or_replace(uint64_t expected_gen, const std::string& removed_src,
                                       const std::string& written_dst, const std::string& backup_dst = {},
                                       const std::string& aside_used = {}) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    const bool match = (expected_gen == g_stat_cache.generation());
    // Always invalidate all affected paths (source, target, backup, and any parked aside) on
    // completion, and only repopulate when the generation token still matches.
    g_stat_cache.invalidate(removed_src);
    g_stat_cache.invalidate(written_dst);
    if (!backup_dst.empty()) g_stat_cache.invalidate(backup_dst);
    if (!aside_used.empty()) g_stat_cache.invalidate(aside_used);
    if (!match) return;
    uint64_t gen = g_stat_cache.generation();
    if (g_stat_cache.commit_kind(gen, removed_src, CachedPathKind::Missing)) gen = g_stat_cache.generation();
    if (g_stat_cache.commit_kind(gen, written_dst, CachedPathKind::File)) gen = g_stat_cache.generation();
    if (!backup_dst.empty()) g_stat_cache.commit_kind(gen, backup_dst, CachedPathKind::File);
}

std::shared_ptr<FdEntry> register_fd_entry(int fd, bool is_writable, std::string path) {
    auto e = std::make_shared<FdEntry>(is_writable, std::move(path));
    std::lock_guard<radical::platform::Mutex> lk(g_fd_table_mu);
    g_fd_entries[fd] = e;
    return e;
}

std::shared_ptr<FdEntry> get_fd_entry(int fd) {
    std::lock_guard<radical::platform::Mutex> lk(g_fd_table_mu);
    auto& e = g_fd_entries[fd];
    if (!e) e = std::make_shared<FdEntry>(false);
    return e;
}

void erase_fd_entry(int fd) {
    std::lock_guard<radical::platform::Mutex> lk(g_fd_table_mu);
    g_fd_entries.erase(fd);
}

// dn2cpp's dn2cpp_pinvoke_capture_last_error reads errno off Windows, and CoreLib compares the
// captured value with Win32 codes, so errno carries the Win32 code too, as in SetLastError.
void set_win_err(uint32_t err) {
    g_last_error = err;
    errno = static_cast<int>(err);
}

// Convert a Windows UTF-16 path (possibly prefixed with "\\?\" or "\??\" or containing backslashes)
// into a PS Vita UTF-8 path (preserving "ux0:", "app0:", etc.).
std::string utf16_len_path_to_vita_utf8(const uint16_t* p, size_t count) {
    if (!p || count == 0) return {};
    // Strip Windows extended-length "\\?\" or NT "\??\" prefix if present.
    if (count >= 4 && ((p[0] == '\\' && p[1] == '\\' && p[2] == '?' && p[3] == '\\') ||
                       (p[0] == '\\' && p[1] == '?' && p[2] == '?' && p[3] == '\\'))) {
        p += 4;
        count -= 4;
    }
    std::string out;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint32_t cp = p[i];
        if (cp == 0) break;
        if (cp == '\\') cp = '/';
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < count && p[i + 1] >= 0xDC00 && p[i + 1] <= 0xDFFF) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (p[i + 1] - 0xDC00u));
            ++i;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    // Strip any leading slash accidentally placed before a Vita device prefix (e.g. "/ux0:data/...").
    size_t colon = out.find(':');
    if (colon != std::string::npos && colon > 1 && out[0] == '/') {
        bool has_slash_before = false;
        for (size_t i = 1; i < colon; ++i) {
            if (out[i] == '/') {
                has_slash_before = true;
                break;
            }
        }
        if (!has_slash_before) out.erase(0, 1);
    }
    return out;
}

std::string utf16_path_to_vita_utf8(const void* wpath) {
    if (!wpath) return {};
    const auto* p = static_cast<const uint16_t*>(wpath);
    size_t n = 0;
    while (p[n]) ++n;
    return utf16_len_path_to_vita_utf8(p, n);
}

struct WinFileTime {
    uint32_t low;
    uint32_t high;
};

struct WinFileAttributeData {
    int32_t file_attributes;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    uint32_t file_size_high;
    uint32_t file_size_low;
};
static_assert(sizeof(WinFileAttributeData) == 36, "WinFileAttributeData size mismatch");

struct WinFindData {
    uint32_t file_attributes;
    WinFileTime creation_time;
    WinFileTime last_access_time;
    WinFileTime last_write_time;
    uint32_t file_size_high;
    uint32_t file_size_low;
    uint32_t reserved0;
    uint32_t reserved1;
    uint16_t file_name[260];
    uint16_t alternate_file_name[14];
};
static_assert(sizeof(WinFindData) == 592, "WinFindData size mismatch");

struct WinUnicodeString {
    uint16_t length;
    uint16_t maximum_length;
    intptr_t buffer;
};
static_assert(sizeof(WinUnicodeString) == 2 * sizeof(void*), "WinUnicodeString size mismatch");

struct WinObjectAttributes {
    uint32_t length;
    intptr_t root_directory;
    void* object_name;
    uint32_t attributes;
    void* security_descriptor;
    void* security_quality_of_service;
};
static_assert(sizeof(WinObjectAttributes) == 6 * sizeof(void*), "WinObjectAttributes size mismatch");

struct WinIoStatusBlock {
    uintptr_t status;
    intptr_t information;
};
static_assert(sizeof(WinIoStatusBlock) == 2 * sizeof(void*), "WinIoStatusBlock size mismatch");

struct WinRtlOsVersionInfoEx {
    uint32_t os_version_info_size;
    uint32_t major_version;
    uint32_t minor_version;
    uint32_t build_number;
    uint32_t platform_id;
    uint16_t csd_version[128];
};
static_assert(sizeof(WinRtlOsVersionInfoEx) == 276, "WinRtlOsVersionInfoEx size mismatch");

struct DirEnumHandle {
    std::string path;
    std::vector<DirEntry> entries;
    size_t cursor = 0;
    bool populated = false;
};

// Directory handles (CreateFileW with FILE_FLAG_BACKUP_SEMANTICS, NtCreateFile) live in their
// own table; every fd-based API checks it first so a directory handle never reaches sceIo*.
constexpr intptr_t kDirHandleBase = 0x7F000000;
radical::platform::Mutex g_dir_mu;
std::unordered_map<intptr_t, std::shared_ptr<DirEnumHandle>> g_dir_handles;
intptr_t g_next_dir_handle = 1;

bool is_dir_handle(intptr_t h) {
    std::lock_guard<radical::platform::Mutex> lk(g_dir_mu);
    return g_dir_handles.find(h) != g_dir_handles.end();
}

intptr_t alloc_dir_handle(std::string path) {
    auto d = std::make_shared<DirEnumHandle>();
    d->path = std::move(path);
    std::lock_guard<radical::platform::Mutex> lk(g_dir_mu);
    intptr_t h = kDirHandleBase + (g_next_dir_handle++);
    g_dir_handles[h] = std::move(d);
    return h;
}

std::shared_ptr<DirEnumHandle> find_dir_handle(intptr_t h) {
    std::lock_guard<radical::platform::Mutex> lk(g_dir_mu);
    auto it = g_dir_handles.find(h);
    return (it != g_dir_handles.end()) ? it->second : nullptr;
}

bool close_dir_handle(intptr_t h) {
    std::lock_guard<radical::platform::Mutex> lk(g_dir_mu);
    return g_dir_handles.erase(h) > 0;
}

constexpr intptr_t kMutexHandleBase = 0x7E000000;
radical::platform::Mutex g_mutex_mu;
std::unordered_set<intptr_t> g_mutex_handles;
intptr_t g_next_mutex_handle = 1;

inline bool in_mutex_handle_range(intptr_t h) {
    return h >= kMutexHandleBase && h < kDirHandleBase;
}

intptr_t alloc_mutex_handle() {
    std::lock_guard<radical::platform::Mutex> lk(g_mutex_mu);
    intptr_t h = kMutexHandleBase + (g_next_mutex_handle++);
    g_mutex_handles.insert(h);
    return h;
}

bool is_mutex_handle(intptr_t h) {
    std::lock_guard<radical::platform::Mutex> lk(g_mutex_mu);
    return g_mutex_handles.find(h) != g_mutex_handles.end();
}

bool close_mutex_handle(intptr_t h) {
    std::lock_guard<radical::platform::Mutex> lk(g_mutex_mu);
    return g_mutex_handles.erase(h) > 0;
}

#ifdef RADICAL_CONSOLE_IO
void fill_dir_entry_times(DirEntry& de, const io::Stat& st) {
    de.creation_time = io::filetime(st.st_ctime);
    de.access_time = io::filetime(st.st_atime);
    de.write_time = io::filetime(st.st_mtime);
}

// Serializes MoveFileExW, ReplaceFileW, DeleteFileW, directory listing + leftover recovery, and
// ENOENT recovery in CreateFileW / GetFileAttributesExW so a recovery on one thread cannot restore
// a parked `.radical-replace*` file while another thread is mid-replace. Leaf lock: only calls
// sceIo* while held (never acquires g_fd_table_mu, g_dir_mu, g_find_mu, or fd_pool locks).
radical::platform::Mutex g_replace_mu;
CleanReplaceDirTracker g_clean_dirs;  // guarded by g_replace_mu

// Caller holds g_replace_mu (it guards the clean-folder tracker this marks).
bool stat_cache_seed_listing(uint64_t expected_gen, const std::string& dir, const std::vector<DirEntry>& entries,
                             ws::DirListResult result) {
    std::lock_guard<radical::platform::Mutex> lk(g_stat_cache_mu);
    return ws::seed_from_listing(g_stat_cache, expected_gen, dir, entries, result, &g_clean_dirs);
}
// Monotonic seqlock counter around MoveFileExW / ReplaceFileW: odd while a replace is in flight,
// even when idle. Allows ENOENT lookups in known-clean directories to skip directory scans safely.
std::atomic<uint64_t> g_replace_seq{0};

struct ReplaceSeqGuard {
    ReplaceSeqGuard() { g_replace_seq.fetch_add(1, std::memory_order_acq_rel); }
    ~ReplaceSeqGuard() { g_replace_seq.fetch_add(1, std::memory_order_release); }
    ReplaceSeqGuard(const ReplaceSeqGuard&) = delete;
    ReplaceSeqGuard& operator=(const ReplaceSeqGuard&) = delete;
};

// Lists `path` (`max_entries` 0: no limit). OpenFailed: the folder couldn't be opened (`*sce_rc`). A read error midway is
// ReadFailed with the entries read so far in `out`, never a complete listing (win32_shim_logic.h).
enum class BoundedDirRead {
    Ok,
    OpenFailed,
    TooMany,
    ReadFailed,
};

BoundedDirRead read_dir_entries_bounded(const std::string& path, std::vector<DirEntry>& out, size_t max_entries,
                                        int* sce_rc = nullptr) {
    WIN32_PROFILE_SCOPE(prof_dir, "win32io: sceIoDopen+Dread");
    out.clear();
#ifdef __SWITCH__
    DIR* dir = opendir(path.c_str());
    if (!dir) {
        if (sce_rc) *sce_rc = io::result(-1);
        return BoundedDirRead::OpenFailed;
    }
    const ws::DirListResult r = ws::drain_dir_entries(
        [&](DirEntry& de) {
            errno = 0;
            dirent* entry = readdir(dir);
            if (!entry) return errno ? io::result(-1) : 0;
            de.name = entry->d_name;
            if (de.name == "." || de.name == "..") return 1;
            io::Stat st{};
            int rc = io::stat((path + (!path.empty() && path.back() == '/' ? "" : "/") + de.name).c_str(), &st);
            if (rc < 0) return rc;
            de.is_dir = io::is_dir(st.st_mode);
            de.size = st.st_size > 0 ? st.st_size : 0;
            fill_dir_entry_times(de, st);
            return 1;
        },
        out, max_entries, sce_rc);
    closedir(dir);
#else
    SceUID dfd = sceIoDopen(path.c_str());
    if (dfd < 0) {
        if (sce_rc) *sce_rc = dfd;
        return BoundedDirRead::OpenFailed;
    }
    SceIoDirent ent{};
    const ws::DirListResult r = ws::drain_dir_entries(
        [&](DirEntry& de) {
            std::memset(&ent, 0, sizeof(ent));
            const int rc = sceIoDread(dfd, &ent);
            if (rc <= 0) return rc;
            de.name = ent.d_name;
            de.size = ent.d_stat.st_size > 0 ? static_cast<int64_t>(ent.d_stat.st_size) : 0;
            de.is_dir = io::is_dir(ent.d_stat.st_mode) != 0;
            fill_dir_entry_times(de, ent.d_stat);
            return 1;
        },
        out, max_entries, sce_rc);
    sceIoDclose(dfd);
#endif
    switch (r) {
        case ws::DirListResult::Ok:
            return BoundedDirRead::Ok;
        case ws::DirListResult::TooMany:
            return BoundedDirRead::TooMany;
        case ws::DirListResult::ReadFailed:
            break;
    }
    return BoundedDirRead::ReadFailed;
}

// For the game's own enumeration: a listing cut short by a read error still gives what was read, as before; `*result`
// says whether it is the folder's whole content (only then is it cached as such).
bool read_dir_entries_raw(const std::string& path, std::vector<DirEntry>& out, int* sce_rc = nullptr,
                          ws::DirListResult* result = nullptr) {
    const BoundedDirRead r = read_dir_entries_bounded(path, out, 0, sce_rc);
    if (result) *result = r == BoundedDirRead::Ok ? ws::DirListResult::Ok : ws::DirListResult::ReadFailed;
    return r == BoundedDirRead::Ok || r == BoundedDirRead::ReadFailed;
}


CachedStat make_cached_stat(const io::Stat& st) {
    CachedStat cs;
    if (io::is_dir(st.st_mode)) cs.kind = CachedPathKind::Dir;
    else if (io::is_file(st.st_mode)) cs.kind = CachedPathKind::File;
    else cs.kind = CachedPathKind::Other;
    cs.size = (cs.kind != CachedPathKind::Dir && st.st_size > 0) ? static_cast<int64_t>(st.st_size) : 0;
    cs.creation_time = io::filetime(st.st_ctime);
    cs.access_time = io::filetime(st.st_atime);
    cs.write_time = io::filetime(st.st_mtime);
    cs.has_attrs = true;
    return cs;
}

// The console filesystem for ws::move_file / ws::replace_file / ws::delete_file / recovery.
struct ConsoleFs {
    bool use_cache = true;
    int stat(const std::string& path, bool* is_dir) {
        if (use_cache) {
            CachedStat cs;
            if (stat_cache_get(path, cs)) {
                if (cs.kind == CachedPathKind::Missing) return static_cast<int>(0x80010002u);  // ENOENT
                *is_dir = (cs.kind == CachedPathKind::Dir);
                return 0;
            }
        }
        WIN32_PROFILE_SCOPE(prof_st, "win32io: VitaFs.stat");
        const uint64_t gen = stat_cache_generation();
        io::Stat st{};
        int rc = io::stat(path.c_str(), &st);
        if (rc >= 0) {
            *is_dir = io::is_dir(st.st_mode) != 0;
            stat_cache_put_stat(gen, path, make_cached_stat(st));
        } else if (sce_errno(rc) == kSceEnoent) {
            CachedStat miss;
            miss.kind = CachedPathKind::Missing;
            miss.has_attrs = true;
            stat_cache_put_stat(gen, path, miss);
        }
        return rc;
    }
    int remove(const std::string& path) {
        WIN32_PROFILE_SCOPE(prof_rm, "win32io: VitaFs.remove");
        return io::remove(path.c_str());
    }
    int rename(const std::string& from, const std::string& to) {
        WIN32_PROFILE_SCOPE(prof_rn, "win32io: VitaFs.rename");
        return io::rename(from.c_str(), to.c_str());
    }
    // Only a whole listing: recovery marks a folder clean of `.radical-replace*` files from it.
    bool list_dir(const std::string& dir, std::vector<DirEntry>& out) {
        return read_dir_entries_bounded(dir, out, 0) == BoundedDirRead::Ok;
    }
};

// On Vita ux0:, one sceIoDopen+Dread (~1.9 ms) is ~4.5x faster than a single io::stat (~8.8 ms) and populates
// stat metadata for all siblings plus negative lookups. Bounded to 64 entries so large directories fall back to stat.
bool try_seed_parent_dir_for_probe(const std::string& path) {
    if (!ws::is_ux0_path(path)) return false;
    const std::string parent = parent_dir(path);
    if (parent.empty() || normalize_dir_key(parent) == "ux0:/") return false;
    constexpr size_t kMaxProbeDirEntries = 64;
    std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
    CachedStat already;
    // A cached file or folder needs no listing; a cached miss in a folder not known clean of `.radical-replace*`
    // parking files is listed again, which recovers a parked file as a stat's ENOENT path would.
    if (stat_cache_get(path, already) && already.has_attrs &&
        (already.kind != CachedPathKind::Missing || g_clean_dirs.is_clean(parent)))
        return true;
    uint64_t gen = stat_cache_generation();
    std::vector<DirEntry> entries;
    int dir_rc = 0;
    const BoundedDirRead r = read_dir_entries_bounded(parent, entries, kMaxProbeDirEntries, &dir_rc);
    // Too big to list cheaply, or a listing cut short by a read error: the caller stats the file itself.
    if (r == BoundedDirRead::TooMany || r == BoundedDirRead::ReadFailed) return false;
    if (r == BoundedDirRead::OpenFailed) {
        const int err = sce_errno(dir_rc);
        if (err == kSceEnoent || err == 20 /* ENOTDIR */) {
            CachedStat miss;
            miss.kind = CachedPathKind::Missing;
            miss.has_attrs = true;
            stat_cache_put_stat(gen, path, miss);
            return true;
        }
        return false;
    }
    ConsoleFs raw_fs{false};
    RecoverStats rs = ws::recover_replace_dir(raw_fs, parent, entries);
    if (rs.restored > 0 || rs.removed > 0) {
        stat_cache_invalidate_tree(parent);
        gen = stat_cache_generation();
    }
    return stat_cache_seed_listing(gen, parent, entries, ws::DirListResult::Ok);
}
#endif

// Returns false (and a Win32 or NT error) when the directory can't be opened.
bool populate_dir_entries(const std::string& path, std::vector<DirEntry>& out, int* sce_rc = nullptr) {
    out.clear();
#ifdef RADICAL_CONSOLE_IO
    std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
    uint64_t gen = stat_cache_generation();
    ws::DirListResult listed = ws::DirListResult::Ok;
    if (!read_dir_entries_raw(path, out, sce_rc, &listed)) return false;
    // Recover or clean any interrupted `.radical-replace*` parking files in this directory
    // (0 syscalls when no `.radical-replace*` entry is present).
    ConsoleFs fs{false};
    RecoverStats rs = ws::recover_replace_dir(fs, path, out);
    if (rs.restored > 0 || rs.removed > 0) {
        stat_cache_invalidate_tree(path);
        gen = stat_cache_generation();
    }
    stat_cache_seed_listing(gen, path, out, listed);
    return true;
#else
    (void)path;
    if (sce_rc) *sce_rc = 0x80010058;  // ENOSYS
    return false;
#endif
}

struct FindHandle {
    std::vector<DirEntry> matches;
    size_t cursor = 0;
};

radical::platform::Mutex g_find_mu;
std::unordered_map<intptr_t, std::shared_ptr<FindHandle>> g_find_handles;
intptr_t g_next_find_handle = 1;

void put_filetime(WinFileTime& dst, int64_t ft) {
    dst.low = static_cast<uint32_t>(static_cast<uint64_t>(ft) & 0xFFFFFFFFu);
    dst.high = static_cast<uint32_t>(static_cast<uint64_t>(ft) >> 32);
}

void fill_win_find_data(WinFindData* dst, const DirEntry& de) {
    std::memset(dst, 0, sizeof(*dst));
    dst->file_attributes = de.is_dir ? kFileAttrDirectory : kFileAttrNormal;
    put_filetime(dst->creation_time, de.creation_time);
    put_filetime(dst->last_access_time, de.access_time);
    put_filetime(dst->last_write_time, de.write_time);
    uint64_t sz = (!de.is_dir && de.size > 0) ? static_cast<uint64_t>(de.size) : 0ULL;
    dst->file_size_low = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
    dst->file_size_high = static_cast<uint32_t>(sz >> 32);
    std::u16string u16 = utf8_to_utf16(de.name);
    size_t n = u16.size() < 259 ? u16.size() : 259;
    for (size_t i = 0; i < n; ++i) dst->file_name[i] = static_cast<uint16_t>(u16[i]);
    dst->file_name[n] = 0;
}

radical::platform::Mutex g_rng_mu;
uint64_t g_rng_state = 0x9E3779B97F4A7C15ULL;

void fill_random_bytes(uint8_t* out, size_t len) {
    if (!out || len == 0) return;
#ifdef __SWITCH__
    randomGet(out, len);
    return;
#elif defined(__vita__)
    size_t pos = 0;
    bool hw_ok = true;
    while (pos < len) {
        size_t chunk = (len - pos > 64) ? 64 : (len - pos);
        if (sceKernelGetRandomNumber(out + pos, static_cast<SceSize>(chunk)) < 0) {
            hw_ok = false;
            break;
        }
        pos += chunk;
    }
    if (hw_ok) return;
#endif
    std::lock_guard<radical::platform::Mutex> lk(g_rng_mu);
#ifdef __vita__
    g_rng_state ^= static_cast<uint64_t>(sceKernelGetProcessTimeWide()) * 0xBF58476D1CE4E5B9ULL;
#endif
    if (g_rng_state == 0) g_rng_state = 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < len; ++i) {
        g_rng_state ^= g_rng_state << 13;
        g_rng_state ^= g_rng_state >> 7;
        g_rng_state ^= g_rng_state << 17;
        out[i] = static_cast<uint8_t>(g_rng_state >> 24);
    }
}

// Win32 OVERLAPPED layout (32-bit pointer width on PS Vita ARMv7).
struct WinOverlapped {
    uintptr_t internal;
    uintptr_t internal_high;
    uint32_t offset;
    uint32_t offset_high;
    intptr_t event;
};

struct WinFileStandardInfo {
    int64_t allocation_size;
    int64_t end_of_file;
    uint32_t number_of_links;
    uint8_t delete_pending;
    uint8_t directory;
    uint8_t pad[2];
};

// Encode SceUID >= 0 as non-zero positive handle (fd + 1) so handle 0 / -1 remain invalid.
inline intptr_t fd_to_handle(int fd) { return (fd < 0) ? static_cast<intptr_t>(-1) : static_cast<intptr_t>(fd + 1); }
inline int handle_to_fd(intptr_t h) { return (h <= 0) ? -1 : static_cast<int>(h - 1); }

// The fd behind a file handle, or -1 (and the Win32 error set) for an invalid, mutex, or directory handle.
int file_fd(intptr_t h) {
    if (is_dir_handle(h)) {
        set_win_err(kErrInvalidFunction);
        return -1;
    }
    if (in_mutex_handle_range(h)) {
        set_win_err(kErrInvalidHandle);
        return -1;
    }
    int fd = handle_to_fd(h);
    if (fd < 0) set_win_err(kErrInvalidHandle);
    return fd;
}

uint32_t finish_iosb(void* io_status_block, uint32_t status, intptr_t information) {
    if (io_status_block) {
        auto* iosb = static_cast<WinIoStatusBlock*>(io_status_block);
        iosb->status = status;
        iosb->information = information;
    }
    return status;
}

enum class BCryptAlgKind : uint8_t {
    None = 0,
    Hash,
    Aes,
};

struct BCryptAlgHandle {
    BCryptAlgKind kind = BCryptAlgKind::None;
    BCryptHashAlg alg = BCryptHashAlg::None;
    bool hmac = false;
    bool reusable = false;
    BCryptChainMode chain_mode = BCryptChainMode::Cbc;
    uint32_t msg_block_len = 1;
    bool is_pseudo = false;
};

constexpr intptr_t kBCryptAlgHandleBase = 0x7D000000;
constexpr intptr_t kBCryptHashHandleBase = 0x7C000000;
constexpr intptr_t kBCryptKeyHandleBase = 0x7B000000;
constexpr int32_t kBCryptAlgHmacFlag = 0x00000008;
constexpr int32_t kBCryptHashReusableFlag = 0x00000020;

radical::platform::Mutex g_bcrypt_mu;
std::unordered_map<intptr_t, BCryptAlgHandle> g_bcrypt_algs;
std::unordered_map<intptr_t, std::shared_ptr<BCryptHashContext>> g_bcrypt_hashes;
std::unordered_map<intptr_t, std::shared_ptr<BCryptAesKey>> g_bcrypt_keys;
intptr_t g_next_bcrypt_alg = 1;
intptr_t g_next_bcrypt_hash = 1;
intptr_t g_next_bcrypt_key = 1;

bool utf16_iequals_ascii(const void* wstr, const char* ascii) {
    if (!wstr || !ascii) return false;
    const auto* p = static_cast<const uint16_t*>(wstr);
    size_t i = 0;
    while (p[i] != 0 && ascii[i] != 0) {
        uint16_t a = p[i];
        uint16_t b = static_cast<uint8_t>(ascii[i]);
        if (a >= 'a' && a <= 'z') a = uint16_t(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = uint16_t(b - 'a' + 'A');
        if (a != b) return false;
        ++i;
    }
    return p[i] == 0 && ascii[i] == 0;
}

bool utf16_bytes_iequals_ascii(const void* data, size_t byte_len, const char* ascii) {
    if (!data || !ascii || (byte_len & 1u) != 0u) return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t units = byte_len / 2u;
    auto read_u16 = [bytes](size_t idx) -> uint16_t {
        uint16_t v = 0;
        std::memcpy(&v, bytes + idx * 2u, 2u);
        return v;
    };
    while (units > 0u && read_u16(units - 1u) == 0u) --units;
    size_t i = 0;
    while (i < units && ascii[i] != 0) {
        uint16_t a = read_u16(i);
        uint16_t b = static_cast<uint8_t>(ascii[i]);
        if (a >= 'a' && a <= 'z') a = uint16_t(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = uint16_t(b - 'a' + 'A');
        if (a != b) return false;
        ++i;
    }
    return i == units && ascii[i] == 0;
}

bool parse_bcrypt_chain_mode(const void* data, size_t byte_len, BCryptChainMode& out_mode) {
    if (utf16_bytes_iequals_ascii(data, byte_len, "ChainingModeCBC")) {
        out_mode = BCryptChainMode::Cbc;
        return true;
    }
    if (utf16_bytes_iequals_ascii(data, byte_len, "ChainingModeECB")) {
        out_mode = BCryptChainMode::Ecb;
        return true;
    }
    if (utf16_bytes_iequals_ascii(data, byte_len, "ChainingModeCFB")) {
        out_mode = BCryptChainMode::Cfb;
        return true;
    }
    return false;
}

const uint16_t* bcrypt_chain_mode_utf16(BCryptChainMode mode, size_t& out_bytes) {
    static constexpr uint16_t kCbc[] = {'C', 'h', 'a', 'i', 'n', 'i', 'n', 'g', 'M', 'o', 'd', 'e', 'C', 'B', 'C', 0};
    static constexpr uint16_t kEcb[] = {'C', 'h', 'a', 'i', 'n', 'i', 'n', 'g', 'M', 'o', 'd', 'e', 'E', 'C', 'B', 0};
    static constexpr uint16_t kCfb[] = {'C', 'h', 'a', 'i', 'n', 'i', 'n', 'g', 'M', 'o', 'd', 'e', 'C', 'F', 'B', 0};
    out_bytes = sizeof(kCbc);
    switch (mode) {
        case BCryptChainMode::Ecb: return kEcb;
        case BCryptChainMode::Cfb: return kCfb;
        case BCryptChainMode::Cbc:
        default: return kCbc;
    }
}

inline void bcrypt_write_u32(void* dst, uint32_t val) { std::memcpy(dst, &val, 4u); }

bool decode_bcrypt_pseudo_handle(uintptr_t h, BCryptAlgHandle& out) {
    out = {};
    switch (h) {
        case 0x00000021u:  // BCRYPT_MD5_ALG_HANDLE
            out.kind = BCryptAlgKind::Hash;
            out.alg = BCryptHashAlg::Md5;
            out.is_pseudo = true;
            return true;
        case 0x00000031u:  // BCRYPT_SHA1_ALG_HANDLE
            out.kind = BCryptAlgKind::Hash;
            out.alg = BCryptHashAlg::Sha1;
            out.is_pseudo = true;
            return true;
        case 0x00000041u:  // BCRYPT_SHA256_ALG_HANDLE
            out.kind = BCryptAlgKind::Hash;
            out.alg = BCryptHashAlg::Sha256;
            out.is_pseudo = true;
            return true;
        case 0x00000091u:  // BCRYPT_HMAC_MD5_ALG_HANDLE
            out.kind = BCryptAlgKind::Hash;
            out.alg = BCryptHashAlg::Md5;
            out.hmac = true;
            out.is_pseudo = true;
            return true;
        case 0x000000A1u:  // BCRYPT_HMAC_SHA1_ALG_HANDLE
            out.kind = BCryptAlgKind::Hash;
            out.alg = BCryptHashAlg::Sha1;
            out.hmac = true;
            out.is_pseudo = true;
            return true;
        case 0x000000B1u:  // BCRYPT_HMAC_SHA256_ALG_HANDLE
            out.kind = BCryptAlgKind::Hash;
            out.alg = BCryptHashAlg::Sha256;
            out.hmac = true;
            out.is_pseudo = true;
            return true;
        case 0x000001A1u:  // BCRYPT_AES_CBC_ALG_HANDLE
            out.kind = BCryptAlgKind::Aes;
            out.chain_mode = BCryptChainMode::Cbc;
            out.msg_block_len = 1;
            out.is_pseudo = true;
            return true;
        case 0x000001B1u:  // BCRYPT_AES_ECB_ALG_HANDLE
            out.kind = BCryptAlgKind::Aes;
            out.chain_mode = BCryptChainMode::Ecb;
            out.msg_block_len = 1;
            out.is_pseudo = true;
            return true;
        case 0x000001C1u:  // BCRYPT_AES_CFB_ALG_HANDLE
            out.kind = BCryptAlgKind::Aes;
            out.chain_mode = BCryptChainMode::Cfb;
            out.msg_block_len = 1;
            out.is_pseudo = true;
            return true;
        default: return false;
    }
}

bool resolve_bcrypt_alg(uintptr_t handle, BCryptAlgHandle& out) {
    if (decode_bcrypt_pseudo_handle(handle, out)) return true;
    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    auto it = g_bcrypt_algs.find(static_cast<intptr_t>(handle));
    if (it == g_bcrypt_algs.end()) return false;
    out = it->second;
    return true;
}

std::shared_ptr<BCryptHashContext> find_bcrypt_hash(intptr_t handle) {
    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    auto it = g_bcrypt_hashes.find(handle);
    return (it != g_bcrypt_hashes.end()) ? it->second : nullptr;
}

std::shared_ptr<BCryptAesKey> resolve_bcrypt_key(intptr_t handle, BCryptChainMode& out_mode, uint32_t& out_mbl) {
    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    auto it = g_bcrypt_keys.find(handle);
    if (it == g_bcrypt_keys.end()) return nullptr;
    out_mode = it->second->chain_mode;
    out_mbl = it->second->msg_block_len;
    return it->second;
}

}  // namespace

#ifdef RADICAL_WIN32_SHIM_HOST_TEST
// Host unit tests compile this TU on Windows alongside kernel32; wrap the shims in a C++ namespace
// instead of extern "C" so they can be called directly without colliding with kernel32.dll symbols.
namespace radical_vita_shim_host_test {
#else
extern "C" {
#endif

int32_t GetLastError() { return static_cast<int32_t>(g_last_error); }

void SetLastError(int32_t err) {
    g_last_error = static_cast<uint32_t>(err);
    errno = err;
}

int32_t SetThreadErrorMode(uint32_t new_mode, void* old_mode) {
    (void)new_mode;
    if (old_mode) *static_cast<uint32_t*>(old_mode) = 0;
    return 1;
}

intptr_t LocalAlloc(uint32_t flags, uintptr_t bytes) {
    constexpr uint32_t kLmemZeroInit = 0x0040u;
    size_t sz = bytes ? static_cast<size_t>(bytes) : 1u;
    void* p = (flags & kLmemZeroInit) ? std::calloc(1, sz) : std::malloc(sz);
    if (!p) {
        set_win_err(kErrNotEnoughMemory);
        return 0;
    }
    set_win_err(kErrSuccess);
    return reinterpret_cast<intptr_t>(p);
}

intptr_t LocalFree(intptr_t mem) {
    std::free(reinterpret_cast<void*>(mem));
    return 0;
}

// CoreLib's UTF-16 marshaller imports this directly. Match dn2cpp_native_free
// for task memory allocated on dn2cpp's unmanaged C heap.
void CoTaskMemFree(intptr_t mem) {
    std::free(reinterpret_cast<void*>(mem));
}

void* _aligned_malloc(uintptr_t size, uintptr_t alignment) {
    size_t align = static_cast<size_t>(alignment);
    if (align == 0 || (align & (align - 1)) != 0) {
        errno = EINVAL;
        set_win_err(kErrInvalidParam);
        return nullptr;
    }
    size_t sz = size ? static_cast<size_t>(size) : 1u;
#ifdef RADICAL_CONSOLE_IO
    if (align < sizeof(void*)) align = sizeof(void*);
    void* p = memalign(align, sz);
#elif defined(_WIN32)
    void* p = ::_aligned_malloc(sz, align);
#else
    if (align < sizeof(void*)) align = sizeof(void*);
    void* p = nullptr;
    if (posix_memalign(&p, align, sz) != 0) p = nullptr;
#endif
    if (!p) {
        errno = ENOMEM;
        set_win_err(kErrNotEnoughMemory);
        return nullptr;
    }
    set_win_err(kErrSuccess);
    return p;
}

void _aligned_free(void* ptr) {
    if (!ptr) return;
#ifdef __vita__
    std::free(ptr);
#elif defined(_WIN32)
    ::_aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

int32_t CopyFileExW(void* existing_file, void* new_file, intptr_t progress_routine, intptr_t data, void* cancel,
                    int32_t copy_flags) {
    WIN32_PROFILE_SCOPE(prof_cp, "win32io: CopyFileExW");
    (void)progress_routine;
    (void)data;
    std::string src = utf16_path_to_vita_utf8(existing_file);
    std::string dst = utf16_path_to_vita_utf8(new_file);
    if (src.empty() || dst.empty()) {
        set_win_err(kErrPathNotFound);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    constexpr int32_t kCopyFileFailIfExists = 0x1;
    std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
    int in_fd = io::open(src.c_str(), io::ReadOnly, 0);
    if (in_fd < 0) {
        set_win_err(sce_err_to_win32(in_fd));
        return 0;
    }
    int out_flags = io::WriteOnly | io::Create | ((copy_flags & kCopyFileFailIfExists) ? io::Exclusive : io::Truncate);
    stat_cache_invalidate(dst);
    int out_fd = io::open(dst.c_str(), out_flags, 0777);
    if (out_fd < 0) {
        io::close(in_fd);
        uint32_t err = sce_err_to_win32(out_fd);
        if ((copy_flags & kCopyFileFailIfExists) && err == kErrAlreadyExists) err = kErrFileExists;
        set_win_err(err);
        return 0;
    }
    char buf[16384];
    uint32_t err = kErrSuccess;
    for (;;) {
        if (cancel && *static_cast<int32_t*>(cancel) != 0) {
            err = 1235u;  // ERROR_REQUEST_ABORTED
            break;
        }
        int r = io::read(in_fd, buf, sizeof(buf));
        if (r < 0) {
            err = sce_err_to_win32(r);
            break;
        }
        if (r == 0) break;
        int off = 0;
        while (off < r) {
            int w = io::write(out_fd, buf + off, r - off);
            if (w <= 0) {
                err = w < 0 ? sce_err_to_win32(w) : kErrNotSupported;
                break;
            }
            off += w;
        }
        if (err != kErrSuccess) break;
    }
    io::close(out_fd);
    io::close(in_fd);
    if (err != kErrSuccess) {
        io::remove(dst.c_str());
    }
    stat_cache_invalidate(dst);
    set_win_err(err);
    return err == kErrSuccess ? 1 : 0;
#else
    (void)cancel;
    (void)copy_flags;
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t GetComputerNameW(void* buffer, void* size) {
    if (!size) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    static constexpr uint16_t kName[] = {'P', 'S', 'V', 'I', 'T', 'A', 0};
    constexpr uint32_t kLen = 6;
    auto* sz = static_cast<uint32_t*>(size);
    if (!buffer || *sz < kLen + 1) {
        *sz = kLen + 1;
        set_win_err(111u);  // ERROR_BUFFER_OVERFLOW
        return 0;
    }
    std::memcpy(buffer, kName, sizeof(kName));
    *sz = kLen;
    set_win_err(kErrSuccess);
    return 1;
}

intptr_t LoadLibraryExW(void* file_name, intptr_t file, int32_t flags) {
    (void)file_name;
    (void)file;
    (void)flags;
    set_win_err(126u);  // ERROR_MOD_NOT_FOUND
    return 0;
}

uint8_t GetUserNameExW(int32_t name_format, void* name_buffer, void* size) {
    (void)name_format;
    if (!size) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    static constexpr uint16_t kUser[] = {'v', 'i', 't', 'a', 0};
    constexpr uint32_t kLen = 4;
    auto* sz = static_cast<uint32_t*>(size);
    if (!name_buffer || *sz < kLen + 1) {
        *sz = kLen + 1;
        set_win_err(234u);  // ERROR_MORE_DATA
        return 0;
    }
    std::memcpy(name_buffer, kUser, sizeof(kUser));
    *sz = kLen;
    set_win_err(kErrSuccess);
    return 1;
}

uint32_t ConvertInterfaceLuidToIndex(void* interface_luid, void* interface_index) {
    (void)interface_luid;
    if (interface_index) *static_cast<uint32_t*>(interface_index) = 0;
    return kErrNotSupported;
}

uint32_t ConvertInterfaceNameToLuidW(void* interface_name, void* interface_luid) {
    (void)interface_name;
    if (interface_luid) *static_cast<uint64_t*>(interface_luid) = 0;
    return kErrNotSupported;
}

uint32_t RtlNtStatusToDosError(int32_t status) { return nt_status_to_dos_error(static_cast<uint32_t>(status)); }

int32_t FormatMessageW(int32_t flags, intptr_t source, uint32_t message_id, int32_t language_id, void* buffer,
                       int32_t size, intptr_t args) {
    (void)flags;
    (void)source;
    (void)language_id;
    (void)args;
    if (!buffer || size <= 0) return 0;
    char tmp[64];
    int n = std::snprintf(tmp, sizeof(tmp), "IO error %u", static_cast<unsigned>(message_id));
    if (n <= 0) return 0;
    auto* dst = static_cast<uint16_t*>(buffer);
    int copy = (n < size - 1) ? n : (size - 1);
    for (int i = 0; i < copy; ++i) dst[i] = static_cast<uint16_t>(static_cast<unsigned char>(tmp[i]));
    dst[copy] = 0;
    return copy;
}

int32_t QueryPerformanceFrequency(void* freq) {
    if (freq) *static_cast<int64_t*>(freq) = 1000000LL;  // microseconds (sceKernelGetProcessTimeWide)
    return 1;
}

int32_t QueryPerformanceCounter(void* count) {
    if (count) {
#ifdef __SWITCH__
        *static_cast<int64_t*>(count) = static_cast<int64_t>(armTicksToNs(armGetSystemTick()) / 1000);
#elif defined(__vita__)
        *static_cast<int64_t*>(count) = static_cast<int64_t>(sceKernelGetProcessTimeWide());
#else
        *static_cast<int64_t*>(count) = 0;
#endif
    }
    return 1;
}

int32_t QueryUnbiasedInterruptTime(void* time_100ns) {
    if (time_100ns) {
#ifdef __SWITCH__
        *static_cast<uint64_t*>(time_100ns) = armTicksToNs(armGetSystemTick()) / 100;
#elif defined(__vita__)
        *static_cast<uint64_t*>(time_100ns) = static_cast<uint64_t>(sceKernelGetProcessTimeWide()) * 10ULL;
#else
        *static_cast<uint64_t*>(time_100ns) = 0;
#endif
    }
    return 1;
}

#ifndef __SWITCH__
// Vita has no Windows system directory. Use the existing data root for
// Environment.SystemDirectory and Environment.GetFolderPath(System).
uint32_t GetSystemDirectoryW(void* buffer, uint32_t size) {
    static constexpr char16_t path[] = u"ux0:data";
    constexpr uint32_t needed = sizeof(path) / sizeof(path[0]);
    if (!buffer || size < needed) return needed;
    std::memcpy(buffer, path, sizeof(path));
    return needed - 1;
}
#endif

uint32_t GetFullPathNameW(void* file_name, uint32_t buffer_len, void* buffer, intptr_t file_part) {
    if (!file_name) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    const auto* src = static_cast<const uint16_t*>(file_name);
    if (src[0] == '\\' && src[1] == '\\' && src[2] == '?' && src[3] == '\\') src += 4;
    std::u16string raw;
    for (; *src; ++src) raw.push_back((*src == u'\\') ? u'/' : static_cast<char16_t>(*src));

#ifdef __SWITCH__
    // Expand the base first so a relative ".." can pop a cwd component.
    if (!raw.empty() && raw.front() != u'/' && raw.find(u':') == std::u16string::npos) {
        char cwd[PATH_MAX];
        if (!::getcwd(cwd, sizeof(cwd))) {
            set_win_err(kErrPathNotFound);
            return 0;
        }
        raw = ws::utf8_to_utf16(cwd) + u"/" + raw;
    }
#endif
    // Determine the device or slash root before resolving components.
    std::u16string prefix;
    size_t pos = 0;
    size_t colon = raw.find(u':');
    size_t first_slash = raw.find(u'/');
    if (colon != std::u16string::npos && colon > 0 && (first_slash == std::u16string::npos || colon < first_slash)) {
        prefix = raw.substr(0, colon + 1);
        pos = colon + 1;
        if (pos < raw.size() && raw[pos] == u'/') {
            prefix.push_back(u'/');
            ++pos;
        }
    } else if (!raw.empty() && raw[0] == u'/') {
        prefix = u"/";
        pos = 1;
    } else {
#ifdef __SWITCH__
        prefix = u"/";
#else
        prefix = u"app0:/";
#endif
        pos = 0;
    }

    // Resolve '.' and '..' components.
    std::vector<std::u16string> parts;
    const bool trailing_slash = !raw.empty() && raw.back() == u'/';
    while (pos < raw.size()) {
        while (pos < raw.size() && raw[pos] == u'/') ++pos;
        if (pos >= raw.size()) break;
        size_t end = raw.find(u'/', pos);
        if (end == std::u16string::npos) end = raw.size();
        std::u16string seg = raw.substr(pos, end - pos);
        if (seg == u".") {
            // skip
        } else if (seg == u"..") {
            if (!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(std::move(seg));
        }
        pos = end;
    }

    std::u16string norm = prefix;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) norm.push_back(u'/');
        norm += parts[i];
    }
    if (trailing_slash && !parts.empty() && norm.back() != u'/') norm.push_back(u'/');

    const uint32_t len = static_cast<uint32_t>(norm.size());
    if (buffer && buffer_len > len) {
        auto* dst = static_cast<uint16_t*>(buffer);
        for (uint32_t i = 0; i < len; ++i) dst[i] = static_cast<uint16_t>(norm[i]);
        dst[len] = 0;
        if (file_part) {
            auto** out_part = reinterpret_cast<uint16_t**>(file_part);
            if (trailing_slash || parts.empty()) {
                *out_part = nullptr;
            } else {
                size_t last_sep = norm.find_last_of(u"/:");
                *out_part = (last_sep == std::u16string::npos) ? dst : (dst + last_sep + 1);
            }
        }
        set_win_err(kErrSuccess);
        return len;
    }
    return len + 1;
}

uint32_t GetLongPathNameW(void* short_path, void* long_path, uint32_t buffer_len) {
    return GetFullPathNameW(short_path, buffer_len, long_path, 0);
}

intptr_t CreateFileW(void* file_name, int32_t desired_access, int32_t share_mode, void* sec_attrs,
                     int32_t creation_disp, int32_t flags_and_attrs, intptr_t template_file) {
    WIN32_PROFILE_SCOPE(prof_cf, "win32io: CreateFileW");
    (void)share_mode;
    (void)sec_attrs;
    (void)template_file;
    std::string path = utf16_path_to_vita_utf8(file_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound);
        return -1;
    }
#ifdef RADICAL_CONSOLE_IO
    constexpr uint32_t kGenericRead = 0x80000000u;
    constexpr uint32_t kGenericWrite = 0x40000000u;
    constexpr uint32_t kFileReadData = 0x0001u;
    constexpr uint32_t kFileWriteData = 0x0002u;
    constexpr uint32_t kFileAppendData = 0x0004u;
    constexpr uint32_t kFileFlagBackupSemantics = 0x02000000u;
    const uint32_t acc = static_cast<uint32_t>(desired_access);

    // A directory opens only with FILE_FLAG_BACKUP_SEMANTICS (FileSystemEnumerator's root handle);
    // without it sceIoOpen fails on the directory, as CreateFileW does.
    ConsoleFs fs;
    bool is_dir = false;
    if ((static_cast<uint32_t>(flags_and_attrs) & kFileFlagBackupSemantics) && fs.stat(path, &is_dir) >= 0 && is_dir) {
        if (creation_disp == 1 /* CREATE_NEW */) {
            set_win_err(kErrFileExists);
            return -1;
        }
        set_win_err(kErrSuccess);
        return alloc_dir_handle(std::move(path));
    }

    const bool want_r = (acc & (kGenericRead | kFileReadData)) != 0;
    const bool want_w = (acc & (kGenericWrite | kFileWriteData | kFileAppendData)) != 0;
    int flags = 0;
    if (want_r && want_w) flags = io::ReadWrite;
    else if (want_w) flags = io::WriteOnly;
    else flags = io::ReadOnly;

    switch (creation_disp) {
        case 1: /* CREATE_NEW */
            flags |= io::Create | io::Exclusive;
            break;
        case 2: /* CREATE_ALWAYS */
            flags |= io::Create | io::Truncate;
            break;
        case 3: /* OPEN_EXISTING */
            break;
        case 4: /* OPEN_ALWAYS */
            flags |= io::Create;
            break;
        case 5: /* TRUNCATE_EXISTING */
            flags |= io::Truncate;
            break;
        default:
            break;
    }
    if (acc & kFileAppendData) flags |= io::Append;

    const uint64_t seq_before = g_replace_seq.load(std::memory_order_acquire);
    const bool may_create_or_modify = want_w || (flags & (io::Create | io::Truncate)) != 0;
    if (may_create_or_modify) stat_cache_invalidate(path);
    int fd = -1;
    {
        WIN32_PROFILE_SCOPE(prof_open, "win32io: sceIoOpen");
        fd = io::open(path.c_str(), flags, 0777);
    }
    if (fd < 0 && sce_errno(fd) == kSceEnoent &&
        (creation_disp == 3 /* OPEN_EXISTING */ || creation_disp == 5 /* TRUNCATE_EXISTING */)) {
        const uint64_t seq_after = g_replace_seq.load(std::memory_order_acquire);
        const bool replace_raced = ((seq_before & 1u) != 0) || (seq_before != seq_after);
        bool retry = false;
        {
            std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
            const std::string parent = parent_dir(path);
            if (replace_raced || !g_clean_dirs.is_clean(parent)) {
                WIN32_PROFILE_SCOPE(prof_rec, "win32io: CreateFileW.recover");
                ConsoleFs raw_fs{false};
                bool exists_dir = false;
                if (raw_fs.stat(path, &exists_dir) >= 0) {
                    // A concurrent move_file/replace_file finished installing `path` while we waited.
                    retry = true;
                } else {
                    bool dir_clean = false;
                    if (ws::recover_replace_path(raw_fs, path, &dir_clean)) {
                        stat_cache_invalidate(path);
                        retry = true;
                    } else if (dir_clean) {
                        g_clean_dirs.mark_clean(parent);
                    }
                }
            }
        }
        if (retry) {
            fd = io::open(path.c_str(), flags, 0777);
        }
    }
    if (fd < 0) {
        uint32_t err = lookup_error(fs, path, fd);
        if (err == kErrAlreadyExists) err = kErrFileExists;  // CREATE_NEW on an existing file
        set_win_err(err);
        return -1;
    }
    if (may_create_or_modify) stat_cache_invalidate(path);
    if (want_w) {
        std::string dummy_base;
        if (ws::parse_replace_aside(path, dummy_base)) {
            std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
            g_clean_dirs.invalidate(parent_dir(path));
        }
    }
    register_fd_entry(fd, may_create_or_modify, std::move(path));
    set_win_err(kErrSuccess);
    return fd_to_handle(fd);
#else
    (void)desired_access;
    (void)creation_disp;
    (void)flags_and_attrs;
    set_win_err(kErrNotSupported);
    return -1;
#endif
}

int32_t CloseHandle(intptr_t handle) {
    WIN32_PROFILE_SCOPE(prof_cl, "win32io: CloseHandle");
    if (is_dir_handle(handle)) {
        if (!close_dir_handle(handle)) {
            set_win_err(kErrInvalidHandle);
            return 0;
        }
        set_win_err(kErrSuccess);
        return 1;
    }
    if (in_mutex_handle_range(handle)) {
        if (!close_mutex_handle(handle)) {
            set_win_err(kErrInvalidHandle);
            return 0;
        }
        set_win_err(kErrSuccess);
        return 1;
    }
    int fd = handle_to_fd(handle);
    if (fd < 0) {
        set_win_err(kErrInvalidHandle);
        return 0;
    }
    auto entry = get_fd_entry(fd);
    std::lock_guard<radical::platform::Mutex> lk(entry->mu);
#ifdef RADICAL_CONSOLE_IO
    int rc = io::close(fd);
    if (entry->writable && !entry->path.empty()) stat_cache_invalidate(entry->path);
    erase_fd_entry(fd);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc));
        return 0;
    }
#else
    erase_fd_entry(fd);
#endif
    set_win_err(kErrSuccess);
    return 1;
}

int32_t ReadFile(intptr_t handle, void* buffer, int32_t num_bytes, void* bytes_read, void* overlapped) {
    WIN32_PROFILE_SCOPE(prof_rd, "win32io: ReadFile");
    int fd = file_fd(handle);
    if (fd < 0) return 0;
    if (num_bytes < 0 || (num_bytes > 0 && !buffer)) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    auto entry = get_fd_entry(fd);
    std::lock_guard<radical::platform::Mutex> lk(entry->mu);
    int rc = 0;
    if (overlapped) {
        const auto* ov = static_cast<const WinOverlapped*>(overlapped);
        int64_t off = static_cast<int64_t>((static_cast<uint64_t>(ov->offset_high) << 32) | ov->offset);
        if (off < 0) {
            set_win_err(kErrNegativeSeek);
            return 0;
        }
        rc = io::pread(fd, buffer, static_cast<size_t>(num_bytes), off);
    } else {
        rc = io::read(fd, buffer, static_cast<size_t>(num_bytes));
    }
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc));
        return 0;
    }
    if (bytes_read) *static_cast<int32_t*>(bytes_read) = rc;
    set_win_err(kErrSuccess);
    return 1;
#else
    (void)buffer;
    (void)num_bytes;
    (void)bytes_read;
    (void)overlapped;
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t WriteFile(intptr_t handle, void* buffer, int32_t num_bytes, void* bytes_written, void* overlapped) {
    WIN32_PROFILE_SCOPE(prof_wr, "win32io: WriteFile");
    int fd = file_fd(handle);
    if (fd < 0) return 0;
    if (num_bytes < 0 || (num_bytes > 0 && !buffer)) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    auto entry = get_fd_entry(fd);
    std::lock_guard<radical::platform::Mutex> lk(entry->mu);
    if (entry->writable && !entry->path.empty()) stat_cache_invalidate(entry->path);
    int rc = 0;
    if (overlapped) {
        const auto* ov = static_cast<const WinOverlapped*>(overlapped);
        int64_t off = static_cast<int64_t>((static_cast<uint64_t>(ov->offset_high) << 32) | ov->offset);
        if (off < 0) {
            set_win_err(kErrNegativeSeek);
            return 0;
        }
        WIN32_PROFILE_SCOPE(prof_pwr, "win32io: sceIoPwrite");
        rc = io::pwrite(fd, buffer, static_cast<size_t>(num_bytes), off);
    } else {
        WIN32_PROFILE_SCOPE(prof_swr, "win32io: sceIoWrite");
        rc = io::write(fd, buffer, static_cast<size_t>(num_bytes));
    }
    if (entry->writable && !entry->path.empty()) stat_cache_invalidate(entry->path);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc));
        return 0;
    }
    if (bytes_written) *static_cast<int32_t*>(bytes_written) = rc;
    set_win_err(kErrSuccess);
    return 1;
#else
    (void)buffer;
    (void)num_bytes;
    (void)bytes_written;
    (void)overlapped;
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t FlushFileBuffers(intptr_t handle) {
    WIN32_PROFILE_SCOPE(prof_fl, "win32io: FlushFileBuffers");
    int fd = file_fd(handle);
    if (fd < 0) return 0;
#ifdef RADICAL_CONSOLE_IO
    auto entry = get_fd_entry(fd);
    std::lock_guard<radical::platform::Mutex> lk(entry->mu);
    int rc = io::sync(fd);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc));
        return 0;
    }
    set_win_err(kErrSuccess);
    return 1;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t DeleteFileW(void* file_name) {
    WIN32_PROFILE_SCOPE(prof_del, "win32io: DeleteFileW");
    std::string path = utf16_path_to_vita_utf8(file_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
    ConsoleFs fs;
    const bool skip_aside_scan = g_clean_dirs.is_clean(parent_dir(path));
    const bool known_file = stat_cache_is_known_file(path);
    const uint64_t gen = stat_cache_invalidate(path);
    uint32_t err = ws::delete_file(fs, path, skip_aside_scan, known_file);
    if (err == kErrSuccess) stat_cache_commit_kind(gen, path, CachedPathKind::Missing);
    else stat_cache_invalidate(path);
    set_win_err(err);
    return err == kErrSuccess ? 1 : 0;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t GetFileType(intptr_t handle) {
    // Win32 reports FILE_TYPE_DISK for directory handles too.
    if (in_mutex_handle_range(handle) || (!is_dir_handle(handle) && handle_to_fd(handle) < 0)) {
        set_win_err(kErrInvalidHandle);
        return 0;
    }
    set_win_err(kErrSuccess);
    return 1;  // FILE_TYPE_DISK
}

int32_t GetFileInformationByHandleEx(intptr_t handle, int32_t info_class, void* info, uint32_t buf_size) {
    if (!info) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    if (info_class != 1 /* FileStandardInfo */) {
        const bool valid_file_or_dir = !in_mutex_handle_range(handle) && (is_dir_handle(handle) || handle_to_fd(handle) >= 0);
        set_win_err(valid_file_or_dir ? kErrNotSupported : kErrInvalidHandle);
        return 0;
    }
    if (buf_size < sizeof(WinFileStandardInfo)) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    auto* st = static_cast<WinFileStandardInfo*>(info);
    if (is_dir_handle(handle)) {
        std::memset(st, 0, sizeof(*st));
        st->number_of_links = 1;
        st->directory = 1;
        set_win_err(kErrSuccess);
        return 1;
    }
    int fd = file_fd(handle);
    if (fd < 0) return 0;
#ifdef RADICAL_CONSOLE_IO
    auto entry = get_fd_entry(fd);
    std::lock_guard<radical::platform::Mutex> lk(entry->mu);
    io::Stat io_st{};
    int rc = io::fstat(fd, &io_st);
    if (rc < 0) {
        set_win_err(sce_err_to_win32(rc));
        return 0;
    }
    std::memset(st, 0, sizeof(*st));
    st->allocation_size = (io_st.st_size > 0) ? io_st.st_size : 0;
    st->end_of_file = (io_st.st_size > 0) ? io_st.st_size : 0;
    st->number_of_links = 1;
    st->directory = io::is_dir(io_st.st_mode) ? 1 : 0;
    set_win_err(kErrSuccess);
    return 1;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t SetFileInformationByHandle(intptr_t handle, int32_t info_class, void* info, uint32_t buf_size) {
    int fd = file_fd(handle);
    if (fd < 0) return 0;
    if (!info) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    if (info_class == 6 /* FileEndOfFileInfo */) {
        if (buf_size < sizeof(int64_t)) {
            set_win_err(kErrInvalidParam);
            return 0;
        }
        int64_t new_len = *static_cast<const int64_t*>(info);
        if (new_len < 0) {
            set_win_err(kErrInvalidParam);
            return 0;
        }
        auto entry = get_fd_entry(fd);
        std::lock_guard<radical::platform::Mutex> lk(entry->mu);
        if (!entry->path.empty()) stat_cache_invalidate(entry->path);
        int rc = io::truncate(fd, new_len);
        if (!entry->path.empty()) stat_cache_invalidate(entry->path);
        if (rc < 0) {
            set_win_err(sce_err_to_win32(rc));
            return 0;
        }
        set_win_err(kErrSuccess);
        return 1;
    }
#endif
    (void)info_class;
    (void)buf_size;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t NtQueryInformationFile(intptr_t handle, void* io_status, void* file_info, uint32_t length,
                               uint32_t info_class) {
    if (in_mutex_handle_range(handle) || (!is_dir_handle(handle) && handle_to_fd(handle) < 0))
        return static_cast<int32_t>(kStatusInvalidHandle);
    if (io_status) std::memset(io_status, 0, sizeof(WinIoStatusBlock));
    if (info_class == 16 /* FileModeInformation */ && file_info && length >= 4) {
        *static_cast<uint32_t*>(file_info) = 0x20u;  // FILE_SYNCHRONOUS_IO_NONALERT
        if (io_status) static_cast<WinIoStatusBlock*>(io_status)->information = 4;
        return static_cast<int32_t>(kStatusSuccess);
    }
    return static_cast<int32_t>(kStatusNotImplemented);
}

int32_t DeviceIoControl(intptr_t handle, uint32_t code, void* in_buf, uint32_t in_size, void* out_buf,
                        uint32_t out_size, void* bytes_returned, intptr_t overlapped) {
    (void)handle;
    (void)code;
    (void)in_buf;
    (void)in_size;
    (void)out_buf;
    (void)out_size;
    (void)bytes_returned;
    (void)overlapped;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t CreateDirectoryW(void* path_name, void* sec_attrs) {
    (void)sec_attrs;
    std::string path = utf16_path_to_vita_utf8(path_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    if (stat_cache_is_known_dir(path)) {
        set_win_err(kErrAlreadyExists);
        return 0;
    }
    const uint64_t gen = stat_cache_invalidate(path);
    int rc = io::mkdir(path.c_str(), 0777);
    if (rc < 0) {
        ConsoleFs fs;
        set_win_err(lookup_error(fs, path, rc));  // EEXIST -> ERROR_ALREADY_EXISTS, missing parent -> 3
        return 0;
    }
    stat_cache_commit_kind(gen, path, CachedPathKind::Dir);
    {
        std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
        g_clean_dirs.mark_clean(path);
    }
    set_win_err(kErrSuccess);
    return 1;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t RemoveDirectoryW(void* path_name) {
    std::string path = utf16_path_to_vita_utf8(path_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    const uint64_t gen = stat_cache_invalidate_tree(path);
    ConsoleFs fs{false};
    bool is_dir = false;
    int rc = fs.stat(path, &is_dir);
    if (rc >= 0 && !is_dir) {
        set_win_err(kErrDirectory);
        return 0;
    }
    if (rc >= 0) rc = io::rmdir(path.c_str());
    if (rc < 0) {
        set_win_err(lookup_error(fs, path, rc));
        return 0;
    }
    stat_cache_commit_kind(gen, path, CachedPathKind::Missing);
    {
        std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
        g_clean_dirs.invalidate(path);
    }
    set_win_err(kErrSuccess);
    return 1;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t DeleteVolumeMountPointW(void* mount_point) {
    (void)mount_point;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t GetFileAttributesExW(void* file_name, uint32_t info_level, void* file_info) {
    WIN32_PROFILE_SCOPE(prof_attr, "win32io: GetFileAttributesExW");
    if (!file_name || !file_info || info_level != 0 /* GetFileExInfoStandard */) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    std::string path = utf16_path_to_vita_utf8(file_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    auto fill_from_cached = [&](const CachedStat& cs) {
        auto* dst = static_cast<WinFileAttributeData*>(file_info);
        std::memset(dst, 0, sizeof(*dst));
        const bool is_dir = (cs.kind == CachedPathKind::Dir);
        dst->file_attributes = static_cast<int32_t>(is_dir ? kFileAttrDirectory : kFileAttrNormal);
        put_filetime(dst->creation_time, cs.creation_time);
        put_filetime(dst->last_access_time, cs.access_time);
        put_filetime(dst->last_write_time, cs.write_time);
        uint64_t sz = (!is_dir && cs.size > 0) ? static_cast<uint64_t>(cs.size) : 0ULL;
        dst->file_size_low = static_cast<uint32_t>(sz & 0xFFFFFFFFu);
        dst->file_size_high = static_cast<uint32_t>(sz >> 32);
        set_win_err(kErrSuccess);
    };

    const uint64_t seq_before = g_replace_seq.load(std::memory_order_acquire);
    CachedStat cached;
    if (stat_cache_get(path, cached) && cached.has_attrs) {
        if (cached.kind != CachedPathKind::Missing) {
            fill_from_cached(cached);
            return 1;
        }
        const uint64_t seq_after = g_replace_seq.load(std::memory_order_acquire);
        const bool replace_raced = ((seq_before & 1u) != 0) || (seq_before != seq_after);
        bool clean = false;
        if (!replace_raced) {
            std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
            clean = g_clean_dirs.is_clean(parent_dir(path));
        }
        if (clean) {
            ConsoleFs fs;
            set_win_err(lookup_error(fs, path, static_cast<int>(0x80010002u)));
            return 0;
        }
    }

    if (try_seed_parent_dir_for_probe(path) && stat_cache_get(path, cached) && cached.has_attrs) {
        if (cached.kind != CachedPathKind::Missing) {
            fill_from_cached(cached);
            return 1;
        }
        ConsoleFs fs;
        set_win_err(lookup_error(fs, path, static_cast<int>(0x80010002u)));
        return 0;
    }

    const uint64_t stat_gen = stat_cache_generation();
    io::Stat st{};
    int rc = io::stat(path.c_str(), &st);
    if (rc < 0 && sce_errno(rc) == kSceEnoent) {
        const uint64_t seq_after = g_replace_seq.load(std::memory_order_acquire);
        const bool replace_raced = ((seq_before & 1u) != 0) || (seq_before != seq_after);
        std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
        const std::string parent = parent_dir(path);
        if (replace_raced || !g_clean_dirs.is_clean(parent)) {
            WIN32_PROFILE_SCOPE(prof_rec, "win32io: GetFileAttributesExW.recover");
            rc = io::stat(path.c_str(), &st);
            if (rc < 0 && sce_errno(rc) == kSceEnoent) {
                ConsoleFs raw_fs{false};
                bool dir_clean = false;
                if (ws::recover_replace_path(raw_fs, path, &dir_clean)) {
                    stat_cache_invalidate(path);
                    rc = io::stat(path.c_str(), &st);
                } else if (dir_clean) {
                    g_clean_dirs.mark_clean(parent);
                }
            }
        }
    }
    if (rc < 0) {
        if (sce_errno(rc) == kSceEnoent) {
            CachedStat miss;
            miss.kind = CachedPathKind::Missing;
            miss.has_attrs = true;
            stat_cache_put_stat(stat_gen, path, miss);
        }
        ConsoleFs fs;
        set_win_err(lookup_error(fs, path, rc));
        return 0;
    }
    CachedStat fresh = make_cached_stat(st);
    stat_cache_put_stat(stat_gen, path, fresh);
    fill_from_cached(fresh);
    return 1;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t SetFileAttributesW(void* file_name, int32_t file_attributes) {
    (void)file_attributes;
    if (!file_name) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    std::string path = utf16_path_to_vita_utf8(file_name);
    if (path.empty()) {
        set_win_err(kErrPathNotFound);
        return 0;
    }
#ifdef RADICAL_CONSOLE_IO
    io::Stat st{};
    int rc = io::stat(path.c_str(), &st);
    if (rc < 0) {
        ConsoleFs fs;
        set_win_err(lookup_error(fs, path, rc));
        return 0;
    }
    set_win_err(kErrSuccess);
    return 1;
#else
    set_win_err(kErrNotSupported);
    return 0;
#endif
}

int32_t MoveFileExW(void* existing_name, void* new_name, uint32_t flags) {
    WIN32_PROFILE_SCOPE(prof_mv, "win32io: MoveFileExW");
    std::string src = utf16_path_to_vita_utf8(existing_name);
    std::string dst = utf16_path_to_vita_utf8(new_name);
#ifdef RADICAL_CONSOLE_IO
    std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
    ReplaceSeqGuard seq_guard;
    ConsoleFs fs;
    const bool known_src_file = stat_cache_is_known_file(src);
    const bool known_dst_file = stat_cache_is_known_file(dst);
    const bool known_src_dir = stat_cache_is_known_dir(src);
    const uint64_t gen = known_src_dir ? (stat_cache_invalidate_tree(src), stat_cache_invalidate_tree(dst))
                                       : stat_cache_invalidate_two(src, dst);
    bool aside_left = false;
    std::string aside_used;
    uint32_t err = ws::move_file(fs, src, dst, flags, &aside_left, known_src_file, known_dst_file, &aside_used);
    if (aside_left) g_clean_dirs.invalidate(parent_dir(dst));
    if (err == kErrSuccess) {
        std::string dummy_base;
        if (ws::parse_replace_aside(dst, dummy_base)) g_clean_dirs.invalidate(parent_dir(dst));
        if (known_src_file) {
            stat_cache_commit_move_or_replace(gen, src, dst, {}, aside_used);
        } else {
            // May have renamed a directory: invalidate cached subtrees and clean-dir keys.
            stat_cache_invalidate_tree(src);
            stat_cache_invalidate_tree(dst);
            if (!aside_used.empty()) stat_cache_invalidate(aside_used);
            bool is_dir = false;
            if (g_clean_dirs.size() > 0 && g_clean_dirs.is_clean(src) && fs.stat(dst, &is_dir) >= 0 && is_dir) {
                g_clean_dirs.clear();
            }
        }
    } else {
        stat_cache_invalidate_many(src, dst, aside_used);
    }
    set_win_err(err);
    return err == kErrSuccess ? 1 : 0;
#else
    (void)flags;
    set_win_err(src.empty() || dst.empty() ? kErrInvalidParam : kErrNotSupported);
    return 0;
#endif
}

int32_t ReplaceFileW(void* replaced_name, void* replacement_name, void* backup_name, int32_t flags, intptr_t exclude,
                     intptr_t reserved) {
    WIN32_PROFILE_SCOPE(prof_rep, "win32io: ReplaceFileW");
    (void)flags;  // REPLACEFILE_IGNORE_MERGE_ERRORS: there is no metadata to merge
    (void)exclude;
    (void)reserved;
    std::string target = utf16_path_to_vita_utf8(replaced_name);
    std::string repl = utf16_path_to_vita_utf8(replacement_name);
    std::string backup = utf16_path_to_vita_utf8(backup_name);
#ifdef RADICAL_CONSOLE_IO
    std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
    ReplaceSeqGuard seq_guard;
    ConsoleFs fs;
    const bool known_target_file = stat_cache_is_known_file(target);
    const bool known_repl_file = stat_cache_is_known_file(repl);
    const uint64_t gen = stat_cache_invalidate_many(target, repl, backup);
    bool aside_left = false;
    std::string aside_used;
    uint32_t err =
        ws::replace_file(fs, target, repl, backup, &aside_left, known_target_file, known_repl_file, &aside_used);
    if (aside_left) g_clean_dirs.invalidate(parent_dir(target));
    if (err == kErrSuccess) {
        stat_cache_commit_move_or_replace(gen, repl, target, backup, aside_used);
    } else {
        stat_cache_invalidate_many(target, repl, backup, aside_used);
    }
    set_win_err(err);
    return err == kErrSuccess ? 1 : 0;
#else
    set_win_err(target.empty() || repl.empty() ? kErrInvalidParam : kErrNotSupported);
    return 0;
#endif
}

intptr_t FindFirstFileExW(void* file_name, uint32_t info_level, void* find_data, uint32_t search_op,
                          intptr_t search_filter, int32_t additional_flags) {
    WIN32_PROFILE_SCOPE(prof_ff, "win32io: FindFirstFileExW");
    (void)info_level;
    (void)search_op;
    (void)search_filter;
    (void)additional_flags;
    if (!file_name || !find_data) {
        set_win_err(kErrInvalidParam);
        return -1;
    }
    std::string full = utf16_path_to_vita_utf8(file_name);
    if (full.empty()) {
        set_win_err(kErrFileNotFound);
        return -1;
    }
    std::string dir;
    std::string pat;
    split_find_path(full, dir, pat);
    std::vector<DirEntry> all;
    int rc = 0;
    if (!populate_dir_entries(dir, all, &rc)) {
        uint32_t err = sce_err_to_win32(rc);
        set_win_err(err == kErrFileNotFound ? kErrPathNotFound : err);
        return -1;
    }
    auto fh = std::make_shared<FindHandle>();
    for (auto& de : all) {
        if (wildcard_match_ci(pat.c_str(), de.name.c_str())) fh->matches.push_back(std::move(de));
    }
    if (fh->matches.empty()) {
        set_win_err(kErrFileNotFound);
        return -1;
    }
    fill_win_find_data(static_cast<WinFindData*>(find_data), fh->matches[0]);
    fh->cursor = 1;
    intptr_t handle;
    {
        std::lock_guard<radical::platform::Mutex> lk(g_find_mu);
        handle = g_next_find_handle++;
        g_find_handles[handle] = std::move(fh);
    }
    set_win_err(kErrSuccess);
    return handle;
}

int32_t FindNextFileW(intptr_t find_handle, void* find_data) {
    if (!find_data) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    std::shared_ptr<FindHandle> fh;
    {
        std::lock_guard<radical::platform::Mutex> lk(g_find_mu);
        auto it = g_find_handles.find(find_handle);
        if (it != g_find_handles.end()) fh = it->second;
    }
    if (!fh) {
        set_win_err(kErrInvalidHandle);
        return 0;
    }
    if (fh->cursor >= fh->matches.size()) {
        set_win_err(kErrNoMoreFiles);
        return 0;
    }
    fill_win_find_data(static_cast<WinFindData*>(find_data), fh->matches[fh->cursor++]);
    set_win_err(kErrSuccess);
    return 1;
}

int32_t FindClose(intptr_t find_handle) {
    bool erased;
    {
        std::lock_guard<radical::platform::Mutex> lk(g_find_mu);
        erased = g_find_handles.erase(find_handle) != 0;
    }
    set_win_err(erased ? kErrSuccess : kErrInvalidHandle);
    return erased ? 1 : 0;
}

// Opens directories only (FileSystemEnumerator's relative subdirectory handles).
uint32_t NtCreateFile(void* file_handle, uint32_t desired_access, void* object_attributes, void* io_status_block,
                      void* allocation_size, int32_t file_attributes, int32_t share_access, uint32_t create_disposition,
                      uint32_t create_options, void* ea_buffer, uint32_t ea_length) {
    (void)desired_access;
    (void)allocation_size;
    (void)file_attributes;
    (void)share_access;
    (void)ea_buffer;
    (void)ea_length;
    if (!file_handle || !object_attributes) return finish_iosb(io_status_block, kStatusInvalidParam, 0);
    *static_cast<intptr_t*>(file_handle) = -1;
    const auto* oa = static_cast<const WinObjectAttributes*>(object_attributes);
    std::string path;
    if (oa->object_name) {
        const auto* us = static_cast<const WinUnicodeString*>(oa->object_name);
        if (us->buffer && us->length > 0) {
            path = utf16_len_path_to_vita_utf8(reinterpret_cast<const uint16_t*>(us->buffer), us->length / 2);
        }
    }
    if (oa->root_directory) {
        auto base = find_dir_handle(oa->root_directory);
        if (!base) return finish_iosb(io_status_block, kStatusInvalidHandle, 0);
        if (path.empty()) {
            path = base->path;
        } else {
            std::string prefix = base->path;
            if (!prefix.empty() && prefix.back() != '/' && prefix.back() != ':') prefix.push_back('/');
            path = prefix + path;
        }
    }
    if (path.empty()) return finish_iosb(io_status_block, kStatusObjectNameInvalid, 0);
#ifdef RADICAL_CONSOLE_IO
    constexpr uint32_t kFileOpen = 1;
    constexpr uint32_t kFileOpenIf = 3;
    constexpr uint32_t kFileDirectoryFile = 0x00000001u;
    constexpr uint32_t kFileOpened = 1;
    io::Stat st{};
    int stat_rc = io::stat(path.c_str(), &st);
    if (stat_rc < 0) {
        if (sce_errno(stat_rc) != kSceEnoent) {
            return finish_iosb(io_status_block, sce_err_to_win32(stat_rc) == kErrAccessDenied ? kStatusAccessDenied
                                                                                               : kStatusInvalidParam,
                               0);
        }
        ConsoleFs fs;
        bool parent_dir_ok = false;
        std::string parent = parent_dir(path);
        bool parent_exists = !parent.empty() && fs.stat(parent, &parent_dir_ok) >= 0 && parent_dir_ok;
        return finish_iosb(io_status_block, parent_exists ? kStatusObjectNameNotFound : kStatusObjectPathNotFound, 0);
    }
    if (!io::is_dir(st.st_mode)) {
        return finish_iosb(io_status_block,
                           (create_options & kFileDirectoryFile) ? kStatusNotADirectory : kStatusNotSupported, 0);
    }
    if (create_disposition != kFileOpen && create_disposition != kFileOpenIf)
        return finish_iosb(io_status_block, kStatusNotSupported, 0);
    *static_cast<intptr_t*>(file_handle) = alloc_dir_handle(std::move(path));
    return finish_iosb(io_status_block, kStatusSuccess, kFileOpened);
#else
    (void)create_disposition;
    (void)create_options;
    return finish_iosb(io_status_block, kStatusNotSupported, 0);
#endif
}

int32_t NtQueryDirectoryFile(intptr_t file_handle, intptr_t event, intptr_t apc_routine, intptr_t apc_context,
                             void* io_status_block, intptr_t file_info_buf, uint32_t length, uint32_t info_class,
                             uint8_t return_single_entry, void* file_name, uint8_t restart_scan) {
    WIN32_PROFILE_SCOPE(prof_qd, "win32io: NtQueryDirectoryFile");
    (void)event;
    (void)apc_routine;
    (void)apc_context;
    // The FileName filter is a hint: CoreLib re-checks every name, so all entries are returned.
    (void)file_name;
    constexpr uint32_t kFileFullDirectoryInformation = 2;
    auto dh = find_dir_handle(file_handle);
    if (!dh) return static_cast<int32_t>(finish_iosb(io_status_block, kStatusInvalidHandle, 0));
    if (info_class != kFileFullDirectoryInformation || !file_info_buf)
        return static_cast<int32_t>(finish_iosb(io_status_block, kStatusInvalidParam, 0));
    if (restart_scan || !dh->populated) {
        dh->cursor = 0;
        int rc = 0;
        if (!populate_dir_entries(dh->path, dh->entries, &rc)) {
            dh->populated = false;
            uint32_t err = sce_err_to_win32(rc);
            uint32_t status = err == kErrFileNotFound   ? kStatusObjectNameNotFound
                              : err == kErrPathNotFound ? kStatusObjectPathNotFound
                                                        : kStatusAccessDenied;
            return static_cast<int32_t>(finish_iosb(io_status_block, status, 0));
        }
        dh->populated = true;
    }
    uint32_t written = 0;
    uint32_t status = pack_full_dir_info(dh->entries, dh->cursor, reinterpret_cast<uint8_t*>(file_info_buf), length,
                                         return_single_entry != 0, &written);
    return static_cast<int32_t>(finish_iosb(io_status_block, status, static_cast<intptr_t>(written)));
}

int32_t RtlGetVersion(void* os_ver_info) {
    if (!os_ver_info) return static_cast<int32_t>(kStatusInvalidParam);
    auto* v = static_cast<WinRtlOsVersionInfoEx*>(os_ver_info);
    v->major_version = 10;
    v->minor_version = 0;
    v->build_number = 19041;
    v->platform_id = 2;  // VER_PLATFORM_WIN32_NT
    v->csd_version[0] = 0;
    return static_cast<int32_t>(kStatusSuccess);
}

uint32_t BCryptGenRandom(intptr_t algorithm, void* buffer, int32_t count, int32_t flags) {
    (void)algorithm;
    (void)flags;
    if (count < 0 || (count > 0 && !buffer)) return kStatusInvalidParam;
    fill_random_bytes(static_cast<uint8_t*>(buffer), static_cast<size_t>(count));
    return kStatusSuccess;
}

int32_t CoCreateGuid(void* guid) {
    if (!guid) return static_cast<int32_t>(0x80070057u);  // E_INVALIDARG
    auto* b = static_cast<uint8_t*>(guid);
    fill_random_bytes(b, 16);
    b[7] = static_cast<uint8_t>((b[7] & 0x0Fu) | 0x40u);  // version 4 (little-endian Data3 high nibble)
    b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);  // RFC 4122 variant
    return 0;  // S_OK
}

uint32_t BCryptOpenAlgorithmProvider(void* algorithm, void* alg_id, void* impl, int32_t flags) {
    (void)impl;
    if (!algorithm || !alg_id) return kStatusInvalidParam;
    *static_cast<intptr_t*>(algorithm) = 0;

    BCryptAlgHandle entry{};
    if (utf16_iequals_ascii(alg_id, "MD5")) {
        entry.kind = BCryptAlgKind::Hash;
        entry.alg = BCryptHashAlg::Md5;
        entry.hmac = (flags & kBCryptAlgHmacFlag) != 0;
        entry.reusable = (flags & kBCryptHashReusableFlag) != 0;
    } else if (utf16_iequals_ascii(alg_id, "SHA1")) {
        entry.kind = BCryptAlgKind::Hash;
        entry.alg = BCryptHashAlg::Sha1;
        entry.hmac = (flags & kBCryptAlgHmacFlag) != 0;
        entry.reusable = (flags & kBCryptHashReusableFlag) != 0;
    } else if (utf16_iequals_ascii(alg_id, "SHA256")) {
        entry.kind = BCryptAlgKind::Hash;
        entry.alg = BCryptHashAlg::Sha256;
        entry.hmac = (flags & kBCryptAlgHmacFlag) != 0;
        entry.reusable = (flags & kBCryptHashReusableFlag) != 0;
    } else if (utf16_iequals_ascii(alg_id, "AES")) {
        if (flags != 0) return kStatusInvalidParam;
        entry.kind = BCryptAlgKind::Aes;
        entry.chain_mode = BCryptChainMode::Cbc;
        entry.msg_block_len = 1;
    } else {
        return kStatusNotSupported;
    }

    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    const intptr_t h = kBCryptAlgHandleBase + (g_next_bcrypt_alg++);
    g_bcrypt_algs[h] = entry;
    *static_cast<intptr_t*>(algorithm) = h;
    return kStatusSuccess;
}

uint32_t BCryptCloseAlgorithmProvider(intptr_t algorithm, int32_t flags) {
    (void)flags;
    BCryptAlgHandle pseudo{};
    if (decode_bcrypt_pseudo_handle(static_cast<uintptr_t>(algorithm), pseudo)) return kStatusSuccess;
    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    return g_bcrypt_algs.erase(algorithm) ? kStatusSuccess : kStatusInvalidHandle;
}

uint32_t BCryptSetProperty(intptr_t obj, void* prop, void* input, int32_t input_len, int32_t flags) {
    if (!prop || !input || input_len <= 0 || flags != 0) return kStatusInvalidParam;
    BCryptAlgHandle pseudo{};
    if (decode_bcrypt_pseudo_handle(static_cast<uintptr_t>(obj), pseudo)) return kStatusInvalidHandle;

    const bool is_chain_mode = utf16_iequals_ascii(prop, "ChainingMode");
    const bool is_msg_block_len = !is_chain_mode && utf16_iequals_ascii(prop, "MessageBlockLength");

    auto apply_aes_prop = [&](BCryptChainMode& mode_slot, uint32_t& mbl_slot) -> uint32_t {
        if (is_chain_mode) {
            if ((static_cast<uint32_t>(input_len) & 1u) != 0u) return kStatusInvalidParam;
            BCryptChainMode parsed_mode = BCryptChainMode::Cbc;
            if (!parse_bcrypt_chain_mode(input, static_cast<size_t>(input_len), parsed_mode))
                return kStatusNotSupported;
            mode_slot = parsed_mode;
            return kStatusSuccess;
        }
        if (is_msg_block_len) {
            if (input_len < 4) return kStatusInvalidParam;
            uint32_t parsed_mbl = 0;
            std::memcpy(&parsed_mbl, input, 4u);
            if (parsed_mbl < 1u || parsed_mbl > 16u) return kStatusInvalidParam;
            mbl_slot = parsed_mbl;
            return kStatusSuccess;
        }
        return kStatusNotSupported;
    };

    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    if (auto it = g_bcrypt_algs.find(obj); it != g_bcrypt_algs.end()) {
        if (it->second.kind != BCryptAlgKind::Aes) return kStatusNotSupported;
        return apply_aes_prop(it->second.chain_mode, it->second.msg_block_len);
    }
    if (auto it = g_bcrypt_keys.find(obj); it != g_bcrypt_keys.end()) {
        return apply_aes_prop(it->second->chain_mode, it->second->msg_block_len);
    }
    if (g_bcrypt_hashes.find(obj) != g_bcrypt_hashes.end()) return kStatusNotSupported;
    return kStatusInvalidHandle;
}

uint32_t BCryptImportKey(intptr_t algorithm, intptr_t import_key, void* blob_type, void* key_handle,
                         intptr_t key_object, int32_t key_object_len, void* input, int32_t input_len, int32_t flags) {
    (void)key_object;
    (void)key_object_len;
    if (key_handle) *static_cast<intptr_t*>(key_handle) = 0;
    if (!key_handle || !blob_type || !input || input_len < 12 || flags != 0 || import_key != 0)
        return kStatusInvalidParam;

    BCryptAlgHandle alg{};
    if (!resolve_bcrypt_alg(static_cast<uintptr_t>(algorithm), alg)) return kStatusInvalidHandle;
    if (alg.kind != BCryptAlgKind::Aes) return kStatusNotSupported;
    if (!utf16_iequals_ascii(blob_type, "KeyDataBlob")) return kStatusNotSupported;

    const auto* bytes = static_cast<const uint8_t*>(input);
    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t cb_key_data = 0;
    std::memcpy(&magic, bytes + 0, 4u);
    std::memcpy(&version, bytes + 4, 4u);
    std::memcpy(&cb_key_data, bytes + 8, 4u);
    if (magic != kBCryptKeyDataBlobMagic || version != kBCryptKeyDataBlobVersion1) return kStatusInvalidParam;
    if (cb_key_data != 16u && cb_key_data != 24u && cb_key_data != 32u) return kStatusInvalidParam;
    if (12u + cb_key_data > static_cast<uint32_t>(input_len)) return kStatusInvalidParam;

    auto key = std::make_shared<BCryptAesKey>();
    if (!key->init(bytes + 12, cb_key_data, alg.chain_mode, alg.msg_block_len)) return kStatusInvalidParam;

    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    const intptr_t h = kBCryptKeyHandleBase + (g_next_bcrypt_key++);
    g_bcrypt_keys[h] = std::move(key);
    *static_cast<intptr_t*>(key_handle) = h;
    return kStatusSuccess;
}

uint32_t BCryptDestroyKey(intptr_t key) {
    std::shared_ptr<BCryptAesKey> removed;
    {
        std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
        auto it = g_bcrypt_keys.find(key);
        if (it == g_bcrypt_keys.end()) return kStatusInvalidHandle;
        removed = std::move(it->second);
        g_bcrypt_keys.erase(it);
    }
    return kStatusSuccess;
}

uint32_t BCryptEncrypt(intptr_t key, void* input, int32_t input_len, intptr_t padding_info, void* iv, int32_t iv_len,
                       void* output, int32_t output_len, void* result_len, int32_t flags) {
    if (!result_len) return kStatusInvalidParam;
    bcrypt_write_u32(result_len, 0u);
    if (input_len < 0 || iv_len < 0 || output_len < 0) return kStatusInvalidParam;
    if (input_len > 0 && !input) return kStatusInvalidParam;
    if (iv_len > 0 && !iv) return kStatusInvalidParam;
    if (padding_info != 0) return kStatusInvalidParam;
    if ((flags & ~static_cast<int32_t>(kBCryptBlockPadding)) != 0) return kStatusInvalidParam;

    BCryptChainMode mode = BCryptChainMode::Cbc;
    uint32_t mbl = 1u;
    auto k = resolve_bcrypt_key(key, mode, mbl);
    if (!k) return kStatusInvalidHandle;

    const bool use_padding = (flags & static_cast<int32_t>(kBCryptBlockPadding)) != 0;
    const bool needs_iv = (mode == BCryptChainMode::Cbc || mode == BCryptChainMode::Cfb);
    if (needs_iv) {
        if (output != nullptr) {
            if (!iv || iv_len != static_cast<int32_t>(kAesBlockSize)) return kStatusInvalidParam;
        } else if (iv != nullptr && iv_len != static_cast<int32_t>(kAesBlockSize)) {
            return kStatusInvalidParam;
        }
    }

    const uint32_t in_len = static_cast<uint32_t>(input_len);
    uint32_t needed = 0u;
    if (!use_padding) {
        const uint32_t unit = (mode == BCryptChainMode::Cfb) ? mbl : kAesBlockSize;
        if ((in_len % unit) != 0u) return kStatusInvalidBufferSize;
        needed = in_len;
    } else {
        const uint32_t pad = kAesBlockSize - (in_len % kAesBlockSize);
        if (in_len > 0x7FFFFFFFu - pad) return kStatusInvalidParam;
        needed = in_len + pad;
        if (mode == BCryptChainMode::Cfb && (kAesBlockSize % mbl) != 0u) return kStatusInvalidParam;
    }

    if (!output) {
        bcrypt_write_u32(result_len, needed);
        return kStatusSuccess;
    }
    if (static_cast<uint32_t>(output_len) < needed) {
        bcrypt_write_u32(result_len, needed);
        return kStatusBufferTooSmall;
    }
    if (needed == 0u) {
        bcrypt_write_u32(result_len, 0u);
        return kStatusSuccess;
    }

    uint8_t local_iv[16]{};
    if (needs_iv) std::memcpy(local_iv, iv, 16u);

    const auto* in_bytes = static_cast<const uint8_t*>(input);
    auto* out_bytes = static_cast<uint8_t*>(output);
    const uintptr_t in_addr = reinterpret_cast<uintptr_t>(in_bytes);
    const uintptr_t out_addr = reinterpret_cast<uintptr_t>(out_bytes);
    const bool forward_overlap = (in_len > 0u) && (out_addr > in_addr) && (out_addr < in_addr + in_len);

    std::vector<uint8_t> scratch;
    if (forward_overlap) {
        scratch.assign(in_bytes, in_bytes + in_len);
        in_bytes = scratch.data();
    }

    if (!use_padding) {
        k->encrypt_raw(in_bytes, out_bytes, in_len, needs_iv ? local_iv : nullptr, mode, mbl);
    } else {
        const size_t full_bytes = (static_cast<size_t>(in_len) / kAesBlockSize) * kAesBlockSize;
        const size_t rem = static_cast<size_t>(in_len) - full_bytes;
        const uint8_t pad = static_cast<uint8_t>(kAesBlockSize - rem);
        uint8_t last_blk[16];
        if (rem > 0u) std::memcpy(last_blk, in_bytes + full_bytes, rem);
        std::memset(last_blk + rem, pad, pad);
        if (full_bytes > 0u) {
            k->encrypt_raw(in_bytes, out_bytes, full_bytes, needs_iv ? local_iv : nullptr, mode, mbl);
        }
        k->encrypt_raw(last_blk, out_bytes + full_bytes, kAesBlockSize, needs_iv ? local_iv : nullptr, mode, mbl);
        ws::detail::aes_secure_zero(last_blk, sizeof(last_blk));
    }

    if (!scratch.empty()) ws::detail::aes_secure_zero(scratch.data(), scratch.size());
    if (needs_iv) {
        std::memcpy(iv, local_iv, 16u);
        ws::detail::aes_secure_zero(local_iv, sizeof(local_iv));
    }
    bcrypt_write_u32(result_len, needed);
    return kStatusSuccess;
}

uint32_t BCryptDecrypt(intptr_t key, void* input, int32_t input_len, intptr_t padding_info, void* iv, int32_t iv_len,
                       void* output, int32_t output_len, void* result_len, int32_t flags) {
    if (!result_len) return kStatusInvalidParam;
    bcrypt_write_u32(result_len, 0u);
    if (input_len < 0 || iv_len < 0 || output_len < 0) return kStatusInvalidParam;
    if (input_len > 0 && !input) return kStatusInvalidParam;
    if (iv_len > 0 && !iv) return kStatusInvalidParam;
    if (padding_info != 0) return kStatusInvalidParam;
    if ((flags & ~static_cast<int32_t>(kBCryptBlockPadding)) != 0) return kStatusInvalidParam;

    BCryptChainMode mode = BCryptChainMode::Cbc;
    uint32_t mbl = 1u;
    auto k = resolve_bcrypt_key(key, mode, mbl);
    if (!k) return kStatusInvalidHandle;

    const bool use_padding = (flags & static_cast<int32_t>(kBCryptBlockPadding)) != 0;
    const bool needs_iv = (mode == BCryptChainMode::Cbc || mode == BCryptChainMode::Cfb);
    if (needs_iv) {
        if (output != nullptr) {
            if (!iv || iv_len != static_cast<int32_t>(kAesBlockSize)) return kStatusInvalidParam;
        } else if (iv != nullptr && iv_len != static_cast<int32_t>(kAesBlockSize)) {
            return kStatusInvalidParam;
        }
    }

    const uint32_t in_len = static_cast<uint32_t>(input_len);
    if (!use_padding) {
        const uint32_t unit = (mode == BCryptChainMode::Cfb) ? mbl : kAesBlockSize;
        if ((in_len % unit) != 0u) return kStatusInvalidBufferSize;
    } else {
        if (in_len == 0u || (in_len % kAesBlockSize) != 0u) return kStatusInvalidBufferSize;
        if (mode == BCryptChainMode::Cfb && (kAesBlockSize % mbl) != 0u) return kStatusInvalidParam;
    }

    if (!output) {
        bcrypt_write_u32(result_len, in_len);
        return kStatusSuccess;
    }
    if (!use_padding && in_len == 0u) {
        bcrypt_write_u32(result_len, 0u);
        return kStatusSuccess;
    }

    const auto* in_bytes = static_cast<const uint8_t*>(input);
    auto* out_bytes = static_cast<uint8_t*>(output);
    uint8_t local_iv[16]{};
    if (needs_iv) std::memcpy(local_iv, iv, 16u);

    if (!use_padding) {
        if (static_cast<uint32_t>(output_len) < in_len) {
            bcrypt_write_u32(result_len, in_len);
            ws::detail::aes_secure_zero(local_iv, sizeof(local_iv));
            return kStatusBufferTooSmall;
        }
        const uintptr_t in_addr = reinterpret_cast<uintptr_t>(in_bytes);
        const uintptr_t out_addr = reinterpret_cast<uintptr_t>(out_bytes);
        const bool forward_overlap = (out_addr > in_addr) && (out_addr < in_addr + in_len);
        std::vector<uint8_t> scratch;
        if (forward_overlap) {
            scratch.assign(in_bytes, in_bytes + in_len);
            in_bytes = scratch.data();
        }
        k->decrypt_raw(in_bytes, out_bytes, in_len, needs_iv ? local_iv : nullptr, mode, mbl);
        if (!scratch.empty()) ws::detail::aes_secure_zero(scratch.data(), scratch.size());
        if (needs_iv) {
            std::memcpy(iv, local_iv, 16u);
            ws::detail::aes_secure_zero(local_iv, sizeof(local_iv));
        }
        bcrypt_write_u32(result_len, in_len);
        return kStatusSuccess;
    }

    // Padded decrypt: decrypt and constant-time-validate the final 16-byte block first so neither
    // output nor iv is mutated on STATUS_DATA_ERROR or STATUS_BUFFER_TOO_SMALL.
    const size_t prefix_len = static_cast<size_t>(in_len) - kAesBlockSize;
    uint8_t last_iv[16]{};
    if (needs_iv) {
        std::memcpy(last_iv, (prefix_len == 0u) ? local_iv : (in_bytes + prefix_len - kAesBlockSize), 16u);
    }
    uint8_t last_plain[16]{};
    k->decrypt_raw(in_bytes + prefix_len, last_plain, kAesBlockSize, needs_iv ? last_iv : nullptr, mode, mbl);

    uint8_t pad = 0u;
    if (!validate_pkcs7_block(last_plain, pad)) {
        ws::detail::aes_secure_zero(last_plain, sizeof(last_plain));
        ws::detail::aes_secure_zero(last_iv, sizeof(last_iv));
        ws::detail::aes_secure_zero(local_iv, sizeof(local_iv));
        return kStatusDataError;
    }

    const uint32_t unpadded_len = in_len - static_cast<uint32_t>(pad);
    if (static_cast<uint32_t>(output_len) < unpadded_len) {
        bcrypt_write_u32(result_len, unpadded_len);
        ws::detail::aes_secure_zero(last_plain, sizeof(last_plain));
        ws::detail::aes_secure_zero(last_iv, sizeof(last_iv));
        ws::detail::aes_secure_zero(local_iv, sizeof(local_iv));
        return kStatusBufferTooSmall;
    }

    if (prefix_len > 0u) {
        const uintptr_t in_addr = reinterpret_cast<uintptr_t>(in_bytes);
        const uintptr_t out_addr = reinterpret_cast<uintptr_t>(out_bytes);
        const bool forward_overlap = (out_addr > in_addr) && (out_addr < in_addr + prefix_len);
        std::vector<uint8_t> scratch;
        const uint8_t* prefix_in = in_bytes;
        if (forward_overlap) {
            scratch.assign(in_bytes, in_bytes + prefix_len);
            prefix_in = scratch.data();
        }
        k->decrypt_raw(prefix_in, out_bytes, prefix_len, needs_iv ? local_iv : nullptr, mode, mbl);
        if (!scratch.empty()) ws::detail::aes_secure_zero(scratch.data(), scratch.size());
    }
    const size_t tail_plain = kAesBlockSize - static_cast<size_t>(pad);
    if (tail_plain > 0u) std::memcpy(out_bytes + prefix_len, last_plain, tail_plain);
    if (needs_iv) std::memcpy(iv, last_iv, 16u);

    ws::detail::aes_secure_zero(last_plain, sizeof(last_plain));
    ws::detail::aes_secure_zero(last_iv, sizeof(last_iv));
    ws::detail::aes_secure_zero(local_iv, sizeof(local_iv));
    bcrypt_write_u32(result_len, unpadded_len);
    return kStatusSuccess;
}

uint32_t BCryptCreateHash(intptr_t algorithm, void* hash_handle, intptr_t hash_object, int32_t hash_object_len,
                          void* secret, int32_t secret_len, int32_t flags) {
    (void)hash_object;
    (void)hash_object_len;
    if (!hash_handle || secret_len < 0 || (secret_len > 0 && !secret)) return kStatusInvalidParam;
    *static_cast<intptr_t*>(hash_handle) = 0;
    BCryptAlgHandle alg{};
    if (!resolve_bcrypt_alg(static_cast<uintptr_t>(algorithm), alg)) return kStatusInvalidHandle;
    if (alg.kind != BCryptAlgKind::Hash) return kStatusNotSupported;
    const bool is_hmac = alg.hmac || (secret != nullptr && secret_len > 0);
    const bool is_reusable = alg.reusable || ((flags & kBCryptHashReusableFlag) != 0);
    auto ctx = std::make_shared<BCryptHashContext>();
    ctx->init(alg.alg, is_hmac, is_reusable, static_cast<const uint8_t*>(secret), static_cast<size_t>(secret_len));
    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    const intptr_t h = kBCryptHashHandleBase + (g_next_bcrypt_hash++);
    g_bcrypt_hashes[h] = std::move(ctx);
    *static_cast<intptr_t*>(hash_handle) = h;
    return kStatusSuccess;
}

uint32_t BCryptHashData(intptr_t hash_handle, void* input, int32_t input_len, int32_t flags) {
    (void)flags;
    if (input_len < 0 || (input_len > 0 && !input)) return kStatusInvalidParam;
    auto ctx = find_bcrypt_hash(hash_handle);
    if (!ctx) return kStatusInvalidHandle;
    if (ctx->finished) return kStatusInvalidHandle;
    ctx->update(static_cast<const uint8_t*>(input), static_cast<size_t>(input_len));
    return kStatusSuccess;
}

uint32_t BCryptFinishHash(intptr_t hash_handle, void* output, int32_t output_len, int32_t flags) {
    (void)flags;
    if (!output || output_len < 0) return kStatusInvalidParam;
    auto ctx = find_bcrypt_hash(hash_handle);
    if (!ctx) return kStatusInvalidHandle;
    if (ctx->finished) return kStatusInvalidHandle;
    const uint32_t need = bcrypt_digest_len(ctx->alg);
    if (static_cast<uint32_t>(output_len) < need) return kStatusBufferTooSmall;
    ctx->finish(static_cast<uint8_t*>(output));
    return kStatusSuccess;
}

uint32_t BCryptGetProperty(intptr_t obj, void* prop, void* output, int32_t output_len, void* result_len,
                           int32_t flags) {
    (void)flags;
    if (!prop || !result_len || output_len < 0) return kStatusInvalidParam;
    bcrypt_write_u32(result_len, 0u);

    auto write_prop = [&](const void* src, size_t needed) -> uint32_t {
        bcrypt_write_u32(result_len, static_cast<uint32_t>(needed));
        if (!output) return kStatusSuccess;
        if (static_cast<size_t>(output_len) < needed) return kStatusBufferTooSmall;
        std::memcpy(output, src, needed);
        return kStatusSuccess;
    };

    BCryptAlgHandle a{};
    if (resolve_bcrypt_alg(static_cast<uintptr_t>(obj), a)) {
        if (a.kind == BCryptAlgKind::Hash) {
            uint32_t val = 0;
            if (utf16_iequals_ascii(prop, "HashDigestLength")) {
                val = bcrypt_digest_len(a.alg);
            } else if (utf16_iequals_ascii(prop, "HashBlockLength")) {
                val = bcrypt_block_len(a.alg);
            } else if (utf16_iequals_ascii(prop, "ObjectLength")) {
                val = static_cast<uint32_t>(sizeof(BCryptHashContext));
            } else {
                return kStatusNotSupported;
            }
            return write_prop(&val, 4u);
        }
        if (a.kind == BCryptAlgKind::Aes) {
            if (utf16_iequals_ascii(prop, "BlockLength")) {
                const uint32_t val = kAesBlockSize;
                return write_prop(&val, 4u);
            }
            if (utf16_iequals_ascii(prop, "ObjectLength")) {
                const uint32_t val = static_cast<uint32_t>(sizeof(BCryptAesKey));
                return write_prop(&val, 4u);
            }
            if (utf16_iequals_ascii(prop, "MessageBlockLength")) {
                const uint32_t val = a.msg_block_len;
                return write_prop(&val, 4u);
            }
            if (utf16_iequals_ascii(prop, "KeyLengths")) {
                const uint32_t kl[3] = {128u, 256u, 64u};
                return write_prop(kl, sizeof(kl));
            }
            if (utf16_iequals_ascii(prop, "ChainingMode")) {
                size_t bytes = 0;
                const uint16_t* s = bcrypt_chain_mode_utf16(a.chain_mode, bytes);
                return write_prop(s, bytes);
            }
            return kStatusNotSupported;
        }
        return kStatusInvalidHandle;
    }

    if (auto h = find_bcrypt_hash(obj)) {
        uint32_t val = 0;
        if (utf16_iequals_ascii(prop, "HashDigestLength")) {
            val = bcrypt_digest_len(h->alg);
        } else if (utf16_iequals_ascii(prop, "HashBlockLength")) {
            val = bcrypt_block_len(h->alg);
        } else if (utf16_iequals_ascii(prop, "ObjectLength")) {
            val = static_cast<uint32_t>(sizeof(BCryptHashContext));
        } else {
            return kStatusNotSupported;
        }
        return write_prop(&val, 4u);
    }

    BCryptChainMode key_mode = BCryptChainMode::Cbc;
    uint32_t key_mbl = 1u;
    if (auto k = resolve_bcrypt_key(obj, key_mode, key_mbl)) {
        if (utf16_iequals_ascii(prop, "BlockLength")) {
            const uint32_t val = kAesBlockSize;
            return write_prop(&val, 4u);
        }
        if (utf16_iequals_ascii(prop, "ObjectLength")) {
            const uint32_t val = static_cast<uint32_t>(sizeof(BCryptAesKey));
            return write_prop(&val, 4u);
        }
        if (utf16_iequals_ascii(prop, "MessageBlockLength")) {
            return write_prop(&key_mbl, 4u);
        }
        if (utf16_iequals_ascii(prop, "KeyLengths")) {
            const uint32_t kl[3] = {128u, 256u, 64u};
            return write_prop(kl, sizeof(kl));
        }
        if (utf16_iequals_ascii(prop, "ChainingMode")) {
            size_t bytes = 0;
            const uint16_t* s = bcrypt_chain_mode_utf16(key_mode, bytes);
            return write_prop(s, bytes);
        }
        return kStatusNotSupported;
    }

    return kStatusInvalidHandle;
}

uint32_t BCryptDestroyHash(intptr_t hash_handle) {
    std::lock_guard<radical::platform::Mutex> lk(g_bcrypt_mu);
    return g_bcrypt_hashes.erase(hash_handle) ? kStatusSuccess : kStatusInvalidHandle;
}

uint32_t BCryptHash(uintptr_t algorithm, void* secret, int32_t secret_len, void* input, int32_t input_len,
                    void* output, int32_t output_len) {
    if (secret_len < 0 || input_len < 0 || output_len < 0 || !output || (input_len > 0 && !input) ||
        (secret_len > 0 && !secret))
        return kStatusInvalidParam;
    BCryptAlgHandle alg{};
    if (!resolve_bcrypt_alg(algorithm, alg)) return kStatusInvalidHandle;
    if (alg.kind != BCryptAlgKind::Hash) return kStatusNotSupported;
    const uint32_t need = bcrypt_digest_len(alg.alg);
    if (static_cast<uint32_t>(output_len) < need) return kStatusBufferTooSmall;
    BCryptHashContext ctx{};
    const bool is_hmac = alg.hmac || (secret != nullptr && secret_len > 0);
    ctx.init(alg.alg, is_hmac, false, static_cast<const uint8_t*>(secret), static_cast<size_t>(secret_len));
    if (input_len > 0) ctx.update(static_cast<const uint8_t*>(input), static_cast<size_t>(input_len));
    ctx.finish(static_cast<uint8_t*>(output));
    return kStatusSuccess;
}

void* GetCommandLineW() {
#ifdef RADICAL_CONSOLE_IO
    if (radical_dn2cpp_get_command_line_utf16) {
        const uint16_t* cmd = radical_dn2cpp_get_command_line_utf16();
        if (cmd && cmd[0] != 0) return const_cast<uint16_t*>(cmd);
    }
#endif
    static const uint16_t kDefaultCmdLine[] = {'r', 'a', 'd', 'i', 'c', 'a', 'l', 0};
    return const_cast<uint16_t*>(kDefaultCmdLine);
}

uint32_t GetCurrentProcessId() {
#ifdef __vita__
    const SceUID pid = sceKernelGetProcessId();
    return pid > 0 ? static_cast<uint32_t>(pid) : 1u;
#else
    return 1u;
#endif
}

uint32_t GetCurrentThreadId() {
#ifdef __vita__
    const SceUID tid = sceKernelGetThreadId();
    return tid > 0 ? static_cast<uint32_t>(tid) : 1u;
#else
    return 1u;
#endif
}

intptr_t GetCurrentProcess() { return static_cast<intptr_t>(-1); }

intptr_t GetCurrentThread() { return static_cast<intptr_t>(-2); }

int32_t IsDebuggerPresent() { return 0; }

void OutputDebugStringW(void* lpOutputString) { (void)lpOutputString; }

void OutputDebugStringA(void* lpOutputString) { (void)lpOutputString; }

// Non-waitable mutex stub: returns a distinct handle accepted by ReleaseMutex/CloseHandle, without
// cross-process or WaitFor* synchronization.
intptr_t CreateMutexExW(intptr_t mutex_attrs, void* name, uint32_t flags, uint32_t desired_access) {
    (void)mutex_attrs;
    (void)name;
    (void)flags;
    (void)desired_access;
    set_win_err(kErrSuccess);
    return alloc_mutex_handle();
}

int32_t ReleaseMutex(intptr_t handle) {
    if (!is_mutex_handle(handle)) {
        set_win_err(kErrInvalidHandle);
        return 0;
    }
    set_win_err(kErrSuccess);
    return 1;
}

uint32_t ExpandEnvironmentStringsW(void* src, void* dst, uint32_t dst_size) {
    if (!src) {
        set_win_err(kErrInvalidParam);
        return 0;
    }
    const auto* s = static_cast<const uint16_t*>(src);
    uint32_t len = 0;
    while (s[len] != 0) ++len;
    const uint32_t needed = len + 1;
    if (dst && dst_size >= needed) {
        std::memmove(dst, s, static_cast<size_t>(needed) * sizeof(uint16_t));
    } else if (dst && dst_size > 0) {
        static_cast<uint16_t*>(dst)[0] = 0;
    }
    set_win_err(kErrSuccess);
    return needed;
}

uint32_t GetDynamicTimeZoneInformation(void* tz_info) {
    if (!tz_info) {
        set_win_err(kErrInvalidParam);
        return 0xFFFFFFFFu;  // TIME_ZONE_ID_INVALID
    }
    struct WinDynamicTimeZoneInfo {
        int32_t bias;
        uint16_t standard_name[32];
        uint16_t standard_date[8];
        int32_t standard_bias;
        uint16_t daylight_name[32];
        uint16_t daylight_date[8];
        int32_t daylight_bias;
        uint16_t time_zone_key_name[128];
        uint8_t dynamic_daylight_time_disabled;
        uint8_t pad[3];
    };
    static_assert(sizeof(WinDynamicTimeZoneInfo) == 432, "WinDynamicTimeZoneInfo size mismatch");
    auto* tz = static_cast<WinDynamicTimeZoneInfo*>(tz_info);
    std::memset(tz, 0, sizeof(*tz));
    tz->standard_name[0] = 'U';
    tz->standard_name[1] = 'T';
    tz->standard_name[2] = 'C';
    tz->time_zone_key_name[0] = 'U';
    tz->time_zone_key_name[1] = 'T';
    tz->time_zone_key_name[2] = 'C';
    tz->dynamic_daylight_time_disabled = 1;
    set_win_err(kErrSuccess);
    return 0;  // TIME_ZONE_ID_UNKNOWN (UTC, no DST)
}

int32_t RegOpenKeyExW(intptr_t hkey, void* sub_key, int32_t options, int32_t sam, void* result) {
    (void)hkey;
    (void)sub_key;
    (void)options;
    (void)sam;
    if (result) *static_cast<intptr_t*>(result) = 0;
    return static_cast<int32_t>(kErrFileNotFound);
}

int32_t RegEnumKeyExW(intptr_t hkey, int32_t index, void* name, void* name_len, void* reserved, void* cls,
                      void* cls_len, void* last_write) {
    (void)hkey;
    (void)index;
    (void)name;
    (void)name_len;
    (void)reserved;
    (void)cls;
    (void)cls_len;
    (void)last_write;
    return 259;  // ERROR_NO_MORE_ITEMS
}

int32_t RegQueryValueExW(intptr_t hkey, void* value_name, void* reserved, void* type, void* data, void* data_len) {
    (void)hkey;
    (void)value_name;
    (void)reserved;
    (void)type;
    (void)data;
    (void)data_len;
    return static_cast<int32_t>(kErrFileNotFound);
}

int32_t RegCloseKey(intptr_t hkey) {
    (void)hkey;
    return static_cast<int32_t>(kErrSuccess);
}

int32_t CryptAcquireContextW(void* prov, void* container, void* provider, int32_t prov_type, uint32_t flags) {
    (void)container;
    (void)provider;
    (void)prov_type;
    (void)flags;
    if (prov) *static_cast<intptr_t*>(prov) = 0;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t CryptReleaseContext(intptr_t prov, int32_t flags) {
    (void)prov;
    (void)flags;
    set_win_err(kErrSuccess);
    return 1;
}

int32_t CryptGetDefaultProviderW(int32_t prov_type, intptr_t reserved, int32_t flags, void* name, void* name_len) {
    (void)prov_type;
    (void)reserved;
    (void)flags;
    (void)name;
    (void)name_len;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t CryptImportKey(intptr_t prov, void* data, int32_t data_len, intptr_t pub_key, int32_t flags, void* key) {
    (void)prov;
    (void)data;
    (void)data_len;
    (void)pub_key;
    (void)flags;
    if (key) *static_cast<intptr_t*>(key) = 0;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t CryptDestroyKey(intptr_t key) {
    (void)key;
    set_win_err(kErrSuccess);
    return 1;
}

int32_t CryptDestroyHash(intptr_t hash) {
    (void)hash;
    set_win_err(kErrSuccess);
    return 1;
}

int32_t CryptSetKeyParam(intptr_t key, int32_t param, void* data, int32_t flags) {
    (void)key;
    (void)param;
    (void)data;
    (void)flags;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t CryptEncrypt(intptr_t key, intptr_t hash, int32_t final_block, int32_t flags, void* data, void* data_len,
                     int32_t buf_len) {
    (void)key;
    (void)hash;
    (void)final_block;
    (void)flags;
    (void)data;
    (void)data_len;
    (void)buf_len;
    set_win_err(kErrNotSupported);
    return 0;
}

int32_t CryptDecrypt(intptr_t key, intptr_t hash, int32_t final_block, int32_t flags, void* data, void* data_len) {
    (void)key;
    (void)hash;
    (void)final_block;
    (void)flags;
    (void)data;
    (void)data_len;
    set_win_err(kErrNotSupported);
    return 0;
}

// Startup sweep for a save directory tree: recovers missing targets from interrupted
// `.radical-replace*` parking files and removes stale leftovers. Returns total files recovered
// or cleaned.
size_t radical_win32_recover_replace_tree(const char* root) {
    if (!root || !*root) return 0;
#ifdef RADICAL_CONSOLE_IO
    size_t total = 0;
    struct Frame {
        std::string dir;
        int depth;
    };
    std::vector<Frame> stack;
    stack.push_back({root, 0});
    constexpr int kMaxDepth = 8;
    ConsoleFs fs;
    while (!stack.empty()) {
        Frame cur = std::move(stack.back());
        stack.pop_back();
        std::vector<DirEntry> entries;
        RecoverStats rs;
        {
            std::lock_guard<radical::platform::Mutex> lk(g_replace_mu);
            uint64_t gen = stat_cache_generation();
            ws::DirListResult listed = ws::DirListResult::Ok;
            if (!read_dir_entries_raw(cur.dir, entries, nullptr, &listed)) continue;
            ConsoleFs raw_fs{false};
            rs = ws::recover_replace_dir(raw_fs, cur.dir, entries);
            if (rs.restored > 0 || rs.removed > 0) {
                stat_cache_invalidate_tree(cur.dir);
                gen = stat_cache_generation();
            }
            stat_cache_seed_listing(gen, cur.dir, entries, listed);
        }
        total += rs.restored + rs.removed;
        if (cur.depth < kMaxDepth) {
            for (const DirEntry& de : entries) {
                if (de.is_dir) stack.push_back({join_dir_entry(cur.dir, de.name), cur.depth + 1});
            }
        }
    }
    return total;
#else
    return 0;
#endif
}

int radical_vita_stat_cache_get_kind(const char* path) {
    if (!path || !*path) return -1;
    CachedStat cs;
    if (!stat_cache_get(path, cs)) return -1;
    return static_cast<int>(cs.kind);
}

int64_t radical_vita_stat_cache_get_file_size(const char* path) {
    if (!path || !*path) return -1;
    CachedStat cs;
    if (!stat_cache_get(path, cs) || cs.kind != CachedPathKind::File || !cs.has_attrs || cs.size < 0) return -1;
    return cs.size;
}

int radical_vita_stat_cache_probe_parent_dir(const char* path) {
    if (!path || !*path) return -1;
#ifdef __vita__
    std::string p(path);
    if (!try_seed_parent_dir_for_probe(p)) return -1;
    CachedStat cs;
    if (!stat_cache_get(p, cs)) return -1;
    return static_cast<int>(cs.kind);
#else
    return -1;
#endif
}

uint64_t radical_vita_stat_cache_generation() { return stat_cache_generation(); }

void radical_vita_stat_cache_put_stat(uint64_t expected_gen, const char* path, int kind, int64_t size, int64_t ctime_ft,
                                      int64_t atime_ft, int64_t mtime_ft) {
    if (!path || !*path || kind < 0 || kind > 3) return;
    CachedStat cs;
    cs.kind = static_cast<CachedPathKind>(kind);
    cs.size = size;
    cs.creation_time = ctime_ft;
    cs.access_time = atime_ft;
    cs.write_time = mtime_ft;
    cs.has_attrs = true;
    stat_cache_put_stat(expected_gen, path, cs);
}

uint64_t radical_vita_stat_cache_invalidate(const char* path) {
    return stat_cache_invalidate(path ? std::string(path) : std::string());
}

void radical_vita_stat_cache_commit_kind(uint64_t expected_gen, const char* path, int kind) {
    if (!path || !*path || kind < 0 || kind > 3) return;
    stat_cache_commit_kind(expected_gen, path, static_cast<CachedPathKind>(kind));
}

#ifdef RADICAL_WIN32_SHIM_HOST_TEST
}  // namespace radical_vita_shim_host_test
#else
}  // extern "C"
#endif

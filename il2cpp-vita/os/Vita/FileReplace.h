// Radical: crash-safe rename, unlink, and backup recovery logic for the PS Vita (os/Vita/FilePaths.cpp).
// Plain C++ with no Vita headers so it can be unit-tested on PC (tests/vita-il2cpp/device_path_test.cpp).
#pragma once

#include "DevicePath.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace radical_vita {

inline constexpr char kReplaceSuffix[] = ".radical-replace";
inline constexpr char kReplacePrevSuffix[] = ".radical-replace.prev";

struct FileReplaceState {
    std::mutex mu;
    // Incremented at the start and end of every rename and backup recovery under `mu` (odd while
    // in progress, even when idle). Lets recover_replaced tell a normal ENOENT miss apart from one
    // that may have raced a concurrent replacement or another reader's recovery without locking
    // the common miss path.
    std::atomic<uint64_t> seq{0};
    // Monotonic counter for unique directory-identity probe markers, guarded by `mu`.
    uint64_t probe_seq = 0;
};

// Joins a child name onto a directory path, stripping redundant trailing '/' without modifying bare roots.
inline std::string join_child_path(const char* dir, const std::string& child) {
    std::string out(dir);
    const size_t dev_len = device_name_length(out.c_str());
    const size_t min_len = (dev_len > 0 && out[dev_len] == ':') ? (dev_len + 1) : 1;
    while (out.size() > min_len && out.back() == '/') out.pop_back();
    if (!out.empty() && out.back() != '/' && out.back() != ':') out.push_back('/');
    out += child;
    return out;
}

inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

// Returns true if `p` has a trailing '/' after a non-root path component (e.g. "ux0:data/save.dat/").
// Bare roots ("/", "ux0:", "ux0:/") return false.
inline bool has_trailing_slash(const char* p) {
    if (!p || !*p) return false;
    const size_t dev_len = device_name_length(p);
    const char* s = (dev_len > 0 && p[dev_len] == ':') ? (p + dev_len + 1) : p;
    while (*s == '/') s++;
    if (!*s) return false;
    const char* end = s;
    while (*end) end++;
    return end > s && end[-1] == '/';
}

// Normalises a Vita path (after device_path()) for same-entry comparison:
// - recognises a leading Vita device prefix ONLY through device_name_length() ([a-z]+[0-9]+:),
//   so a colon in a relative name ("Save:1/x", "a:b/../c") is never treated as a device;
// - collapses repeated '/' and '.', and resolves non-escaping '..' without dropping '..' above a
//   device root ("ux0:../data/save.dat" keeps "..");
// - preserves a trailing '/' on non-empty paths unless strip_trailing_slash is true (only valid
//   when both paths are already known to be directories), so a regular file with trailing '/'
//   ("ux0:data/save.dat/") never matches the regular file path;
// - optionally folds ASCII case for case-insensitive candidate detection.
// Normalized strings are ONLY for comparison; every real filesystem call uses the original path.
inline std::string normalize_path(const char* p, bool fold_ascii_case, bool strip_trailing_slash = false) {
    if (!p) return {};
    std::string prefix;
    const char* s = p;
    bool posix_root = false;

    const size_t dev_len = device_name_length(s);
    if (dev_len > 0 && s[dev_len] == ':') {
        prefix.assign(s, dev_len + 1);
        s += dev_len + 1;
    } else if (*s == '/') {
        prefix = "/";
        posix_root = true;
    }

    bool trailing_slash = false;
    std::vector<std::string> parts;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) {
            if (!parts.empty()) trailing_slash = true;
            break;
        }
        const char* start = s;
        while (*s && *s != '/') s++;
        const size_t len = static_cast<size_t>(s - start);
        if (len == 1 && start[0] == '.') {
            if (!*s && !parts.empty()) trailing_slash = true;
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!posix_root) {
                parts.emplace_back("..");
            }
            continue;
        }
        std::string comp;
        comp.reserve(len);
        for (size_t i = 0; i < len; i++)
            comp.push_back(fold_ascii_case ? ascii_lower(start[i]) : start[i]);
        parts.push_back(std::move(comp));
    }

    std::string out = prefix;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i > 0) out.push_back('/');
        out += parts[i];
    }
    if (trailing_slash && !strip_trailing_slash && !parts.empty()) {
        out.push_back('/');
    }
    return out;
}

// Compares two Vita paths after normalisation.
inline bool same_path(const char* a, const char* b, bool fold_ascii_case = false,
                      bool strip_trailing_slash = false) {
    if (!a || !b) return false;
    return normalize_path(a, fold_ascii_case, strip_trailing_slash) ==
           normalize_path(b, fold_ascii_case, strip_trailing_slash);
}

inline uint64_t rename_seq(const FileReplaceState& state) {
    return state.seq.load(std::memory_order_acquire);
}

// Replaces `to` with `from` without losing `to` if the second rename fails (FilePaths.cpp).
// Serialized with recover_replaced(), open_create(), and replace_unlink() under state.mu so a
// concurrent open/stat/unlink cannot race between step 1 and step 2. When `world_stopped` is true
// (only on the collecting thread during a GC stop), avoids blocking on a lock a suspended mutator
// may hold by falling back to an uncoordinated rename.
template <class Ops>
int replace_rename(FileReplaceState& state, Ops& ops, const char* from, const char* to,
                   bool world_stopped = false) {
    from = device_path(from);
    to = device_path(to);
    if (!from || !to || !*from || !*to) {
        errno = ENOENT;
        return -1;
    }
    std::unique_lock<std::mutex> lock(state.mu, std::defer_lock);
    if (world_stopped) {
        if (!lock.try_lock()) return ops.rename_raw(from, to);
    } else {
        lock.lock();
    }
    const int entry_errno = errno;

    bool from_is_dir = false;
    errno = ENOENT;
    if (!ops.exists(from, &from_is_dir)) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (!from_is_dir && has_trailing_slash(from)) {
        errno = ENOTDIR;
        return -1;
    }

    bool to_is_dir = false;
    errno = ENOENT;
    const bool to_exists = ops.exists(to, &to_is_dir);
    if (to_exists && !to_is_dir && has_trailing_slash(to)) {
        errno = ENOTDIR;
        return -1;
    }

    // Clear any stale backup for `from` while both `from` and `<from>.radical-replace[.prev]` exist under
    // state.mu (unless `to` is itself that backup), so moving `from` away cannot leave a stale
    // backup behind that a later stat/open would resurrect.
    if (!from_is_dir) {
        const std::string from_backup = std::string(from) + kReplaceSuffix;
        if (!same_path(from_backup.c_str(), to, true) && ops.exists(from_backup.c_str(), nullptr)) {
            ops.remove_raw(from_backup.c_str());
        }
        const std::string from_prev = std::string(from) + kReplacePrevSuffix;
        if (!same_path(from_prev.c_str(), to, true) && ops.exists(from_prev.c_str(), nullptr)) {
            ops.remove_raw(from_prev.c_str());
        }
    }

    // Exact-match short-circuit runs ONLY after ops.exists() has confirmed both `from` and `to`.
    // Never short-circuit when `to` is a directory unless `from` is also a directory.
    const bool both_dirs = from_is_dir && to_is_dir;
    if (to_exists && (!to_is_dir || from_is_dir) && same_path(from, to, false, both_dirs)) {
        errno = entry_errno;
        return 0;
    }

    const bool fold_match = to_exists && same_path(from, to, true, both_dirs);

    if (!to_exists || to_is_dir) {
        // When both `from` and `to` are directories and match only under case folding, decide
        // whether they refer to the same directory (case-insensitive FS) without moving `to` aside
        // (which is not crash-recoverable for directory ops, races concurrent opendir, and
        // misclassifies `from` paths that traverse `to/..`): create a unique temporary marker file
        // inside `from`, check whether it appears under `to`, and remove it. If creating the marker
        // fails (e.g. read-only FS or ENOSPC), fall through to plain rename_raw().
        if (to_exists && to_is_dir && from_is_dir && fold_match) {
            std::string from_marker, to_marker;
            bool marker_created = false;
            for (int attempt = 0; attempt < 8; attempt++) {
                const std::string name = std::string(".radical-dir-probe.") + std::to_string(++state.probe_seq);
                from_marker = join_child_path(from, name);
                if (ops.create_exclusive(from_marker.c_str()) == 0) {
                    to_marker = join_child_path(to, name);
                    marker_created = true;
                    break;
                }
                if (errno != EEXIST) break;
            }
            if (marker_created) {
                const bool same_entry = ops.exists(to_marker.c_str(), nullptr);
                ops.remove_raw(from_marker.c_str());
                if (same_entry) {
                    errno = entry_errno;
                    return 0;
                }
            }
        }
        state.seq.fetch_add(1, std::memory_order_acq_rel);
        const int r = ops.rename_raw(from, to);
        const int saved = errno;
        state.seq.fetch_add(1, std::memory_order_release);
        errno = (r < 0) ? saved : entry_errno;
        return r;
    }

    // Renaming a directory onto an existing regular file must fail with ENOTDIR without moving
    // the file aside.
    if (from_is_dir) {
        errno = ENOTDIR;
        return -1;
    }

    // Guard against `from` being `<to>.radical-replace` so removing/overwriting the backup does
    // not destroy the source file.
    const std::string to_backup = std::string(to) + kReplaceSuffix;
    const std::string to_prev = std::string(to) + kReplacePrevSuffix;
    const bool from_is_to_backup = same_path(from, to_backup.c_str(), true);
    const std::string& backup = from_is_to_backup ? to_prev : to_backup;
    if (ops.exists(backup.c_str(), nullptr)) ops.remove_raw(backup.c_str());  // stale copy
    if (!from_is_to_backup && !same_path(from, to_prev.c_str(), true) && ops.exists(to_prev.c_str(), nullptr)) {
        ops.remove_raw(to_prev.c_str());  // stale orphaned .prev backup
    }

    state.seq.fetch_add(1, std::memory_order_acq_rel);
    if (ops.rename_raw(to, backup.c_str()) < 0) {
        const int saved = errno;
        state.seq.fetch_add(1, std::memory_order_release);
        errno = saved;
        return -1;
    }
    // Case-fold-only match: check whether moving `to` aside made `from` vanish. If so, both names
    // resolved to the same entry (case-insensitive exFAT): restore `backup` -> `to` and return 0
    // (or report the restore error if putting `backup` back fails).
    // Otherwise (case-sensitive FS with two distinct files), proceed with steps 2 and 3.
    if (fold_match && !ops.exists(from, nullptr)) {
        const int rr = ops.rename_raw(backup.c_str(), to);
        const int rr_errno = errno;
        state.seq.fetch_add(1, std::memory_order_release);
        if (rr < 0) {
            errno = rr_errno;
            return -1;
        }
        errno = entry_errno;
        return 0;
    }
    if (ops.rename_raw(from, to) < 0) {
        const int saved = errno;
        ops.rename_raw(backup.c_str(), to);
        state.seq.fetch_add(1, std::memory_order_release);
        errno = saved;
        return -1;
    }
    ops.remove_raw(backup.c_str());
    state.seq.fetch_add(1, std::memory_order_release);
    errno = entry_errno;
    return 0;
}

// Coordinates O_CREAT opens with replace_rename(): recovers any leftover backup when `path` is
// missing, and deletes any stale backup when both `path` and `<path>.radical-replace` exist.
// In a stopped world (collecting thread only), falls back to an uncoordinated open if state.mu
// is already held by a suspended mutator.
template <class Ops, class OpenFn>
int open_create(FileReplaceState& state, Ops& ops, const char* path, OpenFn&& open_raw,
                bool world_stopped = false) {
    path = device_path(path);
    if (!path || !*path) return open_raw(path);
    std::unique_lock<std::mutex> lock(state.mu, std::defer_lock);
    if (world_stopped) {
        if (!lock.try_lock()) return open_raw(path);
    } else {
        lock.lock();
    }
    const int saved_errno = errno;
    const std::string backup = std::string(path) + kReplaceSuffix;
    const std::string prev_backup = std::string(path) + kReplacePrevSuffix;
    if (ops.exists(backup.c_str(), nullptr)) {
        if (!ops.exists(path, nullptr)) {
            state.seq.fetch_add(1, std::memory_order_acq_rel);
            const int rr = ops.rename_raw(backup.c_str(), path);
            const int rr_errno = errno;
            state.seq.fetch_add(1, std::memory_order_release);
            if (rr < 0) {
                errno = rr_errno;
                return -1;
            }
        } else {
            ops.remove_raw(backup.c_str());  // stale backup: destination already exists
        }
    }
    if (ops.exists(prev_backup.c_str(), nullptr)) {
        ops.remove_raw(prev_backup.c_str());  // stale orphaned .prev backup
    }
    errno = saved_errno;
    return open_raw(path);
}

// Coordinates unlink() with replace_rename() under state.mu and removes any stale backup so a
// deleted file cannot come back on a later open/stat.
template <class Ops, class UnlinkFn>
int replace_unlink(FileReplaceState& state, Ops& ops, const char* path, UnlinkFn&& unlink_raw,
                   bool world_stopped = false) {
    path = device_path(path);
    if (!path || !*path) return unlink_raw(path);
    std::unique_lock<std::mutex> lock(state.mu, std::defer_lock);
    if (world_stopped) {
        if (!lock.try_lock()) return unlink_raw(path);
    } else {
        lock.lock();
    }
    const int entry_errno = errno;
    const int r = unlink_raw(path);
    const int unlink_errno = errno;
    const std::string backup = std::string(path) + kReplaceSuffix;
    const std::string prev_backup = std::string(path) + kReplacePrevSuffix;
    if (r == 0) {
        if (ops.exists(backup.c_str(), nullptr)) {
            ops.remove_raw(backup.c_str());
        }
        if (ops.exists(prev_backup.c_str(), nullptr)) {
            ops.remove_raw(prev_backup.c_str());
        }
        errno = entry_errno;
        return 0;
    }
    if (unlink_errno == ENOENT) {
        if (ops.exists(backup.c_str(), nullptr)) {
            // Prior replacement crashed between step 1 and step 2: delete the backup so the unlinked
            // entry is gone and cannot be resurrected later.
            if (ops.remove_raw(backup.c_str()) == 0) {
                if (ops.exists(prev_backup.c_str(), nullptr)) {
                    ops.remove_raw(prev_backup.c_str());
                }
                errno = entry_errno;
                return 0;
            }
        } else if (ops.exists(prev_backup.c_str(), nullptr)) {
            ops.remove_raw(prev_backup.c_str());  // clean stale orphaned .prev backup
        }
    }
    errno = unlink_errno;
    return r;
}

// Called after open/stat/lstat failed with ENOENT. Restores `<path>.radical-replace` if a prior
// replacement was cut off between steps 1 and 2, or deletes the stale backup if both `path` and
// `<path>.radical-replace` exist. Returns true only when the caller should retry (either a backup
// was restored, or a rename/recovery ran concurrently with the failed call). The common miss path
// (no backup and no concurrent rename/recovery) is lock-free; when `world_stopped` is true
// (collecting thread only), any needed mutex acquisition uses try_lock and falls back to false
// without deadlocking on a suspended mutator. Preserves errno when returning false.
template <class Ops>
bool recover_replaced(FileReplaceState& state, Ops& ops, const char* path, uint64_t seq_before,
                      bool world_stopped = false) {
    const int saved_errno = errno;
    if (!path || !*path) {
        errno = saved_errno;
        return false;
    }
    const std::string backup = std::string(path) + kReplaceSuffix;
    if (!ops.exists(backup.c_str(), nullptr)) {
        const uint64_t seq_after = state.seq.load(std::memory_order_acquire);
        const bool in_progress = (seq_after & 1u) != 0;
        const bool changed = (seq_after != seq_before) || ((seq_before & 1u) != 0);
        if (!in_progress) {
            if (changed) return true;
            errno = saved_errno;
            return false;
        }
        std::unique_lock<std::mutex> lock(state.mu, std::defer_lock);
        if (world_stopped) {
            if (!lock.try_lock()) {
                errno = saved_errno;
                return false;
            }
        } else {
            lock.lock();
        }
        return true;
    }

    std::unique_lock<std::mutex> lock(state.mu, std::defer_lock);
    if (world_stopped) {
        if (!lock.try_lock()) {
            errno = saved_errno;
            return false;
        }
    } else {
        lock.lock();
    }
    const uint64_t seq_now = state.seq.load(std::memory_order_acquire);
    const bool concurrent_rename = (seq_now != seq_before) || ((seq_before & 1u) != 0);
    bool restored = false;
    if (ops.exists(backup.c_str(), nullptr)) {
        const std::string prev_backup = std::string(path) + kReplacePrevSuffix;
        if (!ops.exists(path, nullptr)) {
            state.seq.fetch_add(1, std::memory_order_acq_rel);
            const int rr = ops.rename_raw(backup.c_str(), path);
            state.seq.fetch_add(1, std::memory_order_release);
            if (rr == 0) {
                restored = true;
                if (ops.exists(prev_backup.c_str(), nullptr)) {
                    ops.remove_raw(prev_backup.c_str());
                }
            }
        } else {
            ops.remove_raw(backup.c_str());  // stale backup: destination already exists
            if (ops.exists(prev_backup.c_str(), nullptr)) {
                ops.remove_raw(prev_backup.c_str());
            }
        }
    }
    if (restored || concurrent_rename) return true;
    errno = saved_errno;
    return false;
}

}  // namespace radical_vita

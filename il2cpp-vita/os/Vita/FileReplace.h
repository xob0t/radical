// Radical: crash-safe rename and backup recovery logic for the PS Vita (os/Vita/FilePaths.cpp).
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

struct FileReplaceState {
    std::mutex mu;
    // Incremented at the start and end of every rename and backup recovery under `mu` (odd while
    // in progress, even when idle). Lets recover_replaced tell a normal ENOENT miss apart from one
    // that may have raced a concurrent replacement or another reader's recovery without locking
    // the common miss path.
    std::atomic<uint64_t> seq{0};
};

inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

// Normalises a Vita path (after device_path()) for same-entry comparison: splits any leading
// device prefix ("ux0:"), collapses repeated '/', '.', and '..', strips trailing '/', and
// optionally folds ASCII case (Vita's exFAT is case-insensitive).
inline std::string normalize_path(const char* p, bool fold_ascii_case) {
    if (!p) return {};
    std::string prefix;
    const char* s = p;
    bool rooted = false;

    const char* colon = nullptr;
    for (const char* q = s; *q && *q != '/'; q++) {
        if (*q == ':') {
            colon = q;
            break;
        }
    }
    if (colon && colon > s) {
        prefix.reserve(static_cast<size_t>(colon - s + 1));
        for (const char* q = s; q <= colon; q++)
            prefix.push_back(fold_ascii_case ? ascii_lower(*q) : *q);
        s = colon + 1;
        rooted = true;  // ux0:foo and ux0:/foo both start at ux0:'s root
    } else if (*s == '/') {
        prefix = "/";
        rooted = true;
    }

    std::vector<std::string> parts;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char* start = s;
        while (*s && *s != '/') s++;
        const size_t len = static_cast<size_t>(s - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!rooted) {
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
    return out;
}

// Compares two Vita paths after device_path() and path normalisation.
inline bool same_path(const char* a, const char* b, bool fold_ascii_case = false) {
    if (!a || !b) return false;
    return normalize_path(a, fold_ascii_case) == normalize_path(b, fold_ascii_case);
}

inline uint64_t rename_seq(const FileReplaceState& state) {
    return state.seq.load(std::memory_order_acquire);
}

// Replaces `to` with `from` without losing `to` if the second rename fails (FilePaths.cpp).
// Serialized with recover_replaced() and open_create() under state.mu so a concurrent open/stat
// cannot restore the backup or create the destination between step 1 and step 2. When
// `world_stopped` is true (e.g. a GC profiler callback), avoids blocking on a lock a suspended
// mutator may hold by falling back to an uncoordinated rename.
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
    errno = ENOENT;
    if (!ops.exists(from, nullptr)) {
        if (errno == 0) errno = ENOENT;
        return -1;
    }
    if (same_path(from, to, false)) {
        errno = entry_errno;
        return 0;
    }
    bool to_is_dir = false;
    const bool to_exists = ops.exists(to, &to_is_dir);
    if (to_exists && same_path(from, to, true)) {
        // On case-insensitive exFAT, two spellings of the same normalised path resolve to the
        // same directory entry; succeed without moving anything, as POSIX requires.
        errno = entry_errno;
        return 0;
    }
    if (!to_exists || to_is_dir) {
        state.seq.fetch_add(1, std::memory_order_acq_rel);
        const int r = ops.rename_raw(from, to);
        const int saved = errno;
        state.seq.fetch_add(1, std::memory_order_release);
        errno = (r < 0) ? saved : entry_errno;
        return r;
    }
    const std::string backup = std::string(to) + kReplaceSuffix;
    if (ops.exists(backup.c_str(), nullptr)) ops.remove_raw(backup.c_str());  // stale copy
    state.seq.fetch_add(1, std::memory_order_acq_rel);
    if (ops.rename_raw(to, backup.c_str()) < 0) {
        const int saved = errno;
        state.seq.fetch_add(1, std::memory_order_release);
        errno = saved;
        return -1;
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

// Coordinates O_CREAT opens with replace_rename() and recovers any leftover backup before
// creating so O_CREAT|O_EXCL cannot race between steps 1 and 2 and O_CREAT cannot create an
// empty file that hides a recoverable backup. In a stopped world, falls back to an uncoordinated
// open if state.mu is already held by a suspended mutator.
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
    if (ops.exists(backup.c_str(), nullptr) && !ops.exists(path, nullptr)) {
        state.seq.fetch_add(1, std::memory_order_acq_rel);
        ops.rename_raw(backup.c_str(), path);
        state.seq.fetch_add(1, std::memory_order_release);
    }
    errno = saved_errno;
    return open_raw(path);
}

// Called after open/stat/lstat failed with ENOENT. Restores `<path>.radical-replace` if a prior
// replacement was cut off between steps 1 and 2. Returns true only when the caller should retry
// (either a backup was restored, or a rename/recovery ran concurrently with the failed call).
// The common miss path (no backup and no concurrent rename/recovery) is lock-free; when
// `world_stopped` is true, any needed mutex acquisition uses try_lock and falls back to false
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
    if (ops.exists(backup.c_str(), nullptr) && !ops.exists(path, nullptr)) {
        state.seq.fetch_add(1, std::memory_order_acq_rel);
        const int rr = ops.rename_raw(backup.c_str(), path);
        state.seq.fetch_add(1, std::memory_order_release);
        if (rr == 0) restored = true;
    }
    if (restored || concurrent_rename) return true;
    errno = saved_errno;
    return false;
}

}  // namespace radical_vita

// Radical: crash-safe rename and backup recovery logic for the PS Vita (os/Vita/FilePaths.cpp).
// Plain C++ with no Vita headers so it can be unit-tested on PC (tests/vita-il2cpp/device_path_test.cpp).
#pragma once

#include "DevicePath.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <mutex>
#include <string>

namespace radical_vita {

inline constexpr char kReplaceSuffix[] = ".radical-replace";

struct FileReplaceState {
    std::mutex mu;
    // Incremented at the start and end of every rename under `mu` (odd while a rename is in
    // progress, even when idle). Lets recover_replaced tell a normal ENOENT miss apart from one
    // that may have raced a concurrent replacement rename without locking the fast path.
    std::atomic<uint64_t> seq{0};
};

// Compares two Vita paths after device_path(), treating consecutive '/' as one separator.
inline bool same_path(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        const char ch = *a;
        a++;
        b++;
        if (ch == '/') {
            while (*a == '/') a++;
            while (*b == '/') b++;
        }
    }
    return *a == '\0' && *b == '\0';
}

inline uint64_t rename_seq(const FileReplaceState& state) {
    return state.seq.load(std::memory_order_acquire);
}

// Replaces `to` with `from` without losing `to` if the second rename fails (FilePaths.cpp).
// Serialized with recover_replaced() under state.mu so a concurrent open/stat cannot restore the
// backup between step 1 and step 2.
template <class Ops>
int replace_rename(FileReplaceState& state, Ops& ops, const char* from, const char* to) {
    from = device_path(from);
    to = device_path(to);
    if (!from || !to || !*from || !*to) {
        errno = ENOENT;
        return -1;
    }
    std::lock_guard<std::mutex> lock(state.mu);
    bool to_is_dir = false;
    if (!ops.exists(from, nullptr)) {
        errno = ENOENT;
        return -1;
    }
    if (same_path(from, to)) return 0;
    if (!ops.exists(to, &to_is_dir) || to_is_dir) {
        state.seq.fetch_add(1, std::memory_order_acq_rel);
        const int r = ops.rename_raw(from, to);
        const int saved = errno;
        state.seq.fetch_add(1, std::memory_order_release);
        if (r < 0) errno = saved;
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
    return 0;
}

// Called after open/stat/lstat failed with ENOENT. Restores `<path>.radical-replace` if a prior
// replacement was cut off between steps 1 and 2. Returns true only when the caller should retry
// (either a backup was restored, or a rename ran concurrently with the failed call). Preserves
// errno when returning false.
template <class Ops>
bool recover_replaced(FileReplaceState& state, Ops& ops, const char* path, uint64_t seq_before) {
    const int saved_errno = errno;
    if (!path || !*path) {
        errno = saved_errno;
        return false;
    }
    std::lock_guard<std::mutex> lock(state.mu);
    const uint64_t seq_now = state.seq.load(std::memory_order_acquire);
    const bool concurrent_rename = (seq_now != seq_before) || ((seq_before & 1u) != 0);
    const std::string backup = std::string(path) + kReplaceSuffix;
    bool restored = false;
    if (ops.exists(backup.c_str(), nullptr)) {
        if (!ops.exists(path, nullptr) && ops.rename_raw(backup.c_str(), path) == 0) restored = true;
    }
    if (restored || concurrent_rename) return true;
    errno = saved_errno;
    return false;
}

}  // namespace radical_vita

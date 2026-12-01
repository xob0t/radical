// Tests of the pure-C/C++ PS Vita platform helpers:
//   - il2cpp-vita/os/Vita/DevicePath.h (device-path normalization)
//   - il2cpp-vita/os/Vita/FileReplace.h (crash-safe rename, backup recovery, syscall count, concurrency)
//   - il2cpp-vita/os/Vita/AlignedAlloc.h (posix_memalign alignment/error checks)
//   - il2cpp-vita/gc/vita_mem_arena.h (platform_get_mem rounding, overflow, carving, fallback)
// Built on PC (radical_device_path_test); run with `ctest --test-dir build` or directly.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "AlignedAlloc.h"
#include "DevicePath.h"
#include "FileReplace.h"
#include "../../gc/vita_mem_arena.h"
#include "../../gc/vita_world_stop.h"

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    failures++;
}

void check(const char* in, const char* want) {
    const char* got = radical_vita::device_path(in);
    if (std::strcmp(got, want) == 0) return;
    std::printf("FAIL device_path(\"%s\"): \"%s\", want \"%s\"\n", in, got, want);
    failures++;
}

struct FakeEntry {
    std::string data;
    bool is_dir = false;
};

// In-memory filesystem for FileReplace.h tests, with POSIX-like path resolution, call counters,
// and fault/race hooks.
struct FakeFs {
    std::mutex fs_mu;
    std::unordered_map<std::string, FakeEntry> files;
    int exists_calls = 0;
    int rename_calls = 0;
    int remove_calls = 0;
    bool case_insensitive = false;
    bool allow_same_dir_case_rename = false;
    std::string stat_err_path;
    int stat_err_no = 0;
    std::string fail_rename_from;
    int fail_rename_errno = EIO;
    std::function<void(const char*, const char*)> on_after_rename;
    std::vector<std::string> raw_paths;
    bool record_raw_paths = false;

    void reset_counts() {
        std::lock_guard<std::mutex> lk(fs_mu);
        exists_calls = rename_calls = remove_calls = 0;
        raw_paths.clear();
    }

    char fold_char(char c) const {
        return (case_insensitive && c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c;
    }

    std::string fold_key(const std::string& s) const {
        if (!case_insensitive) return s;
        std::string out;
        out.reserve(s.size());
        for (char c : s) out.push_back(fold_char(c));
        return out;
    }

    // Builds the canonical key for `prefix` + `parts`.
    static std::string join_key(const std::string& prefix, const std::vector<std::string>& parts) {
        std::string out = prefix;
        for (size_t i = 0; i < parts.size(); i++) {
            if (i > 0) out.push_back('/');
            out += parts[i];
        }
        return out;
    }

    // Checks whether `dir_key` is an existing directory in `files` (either explicitly stored with
    // is_dir==true, or an implicit parent directory of an existing entry). Sets *err = ENOTDIR if
    // it exists as a regular file, or ENOENT if absent. Caller holds fs_mu.
    bool is_existing_dir_locked(const std::string& dir_key, int* err) const {
        auto it = files.find(dir_key);
        if (it != files.end()) {
            if (it->second.is_dir) return true;
            *err = ENOTDIR;
            return false;
        }
        const std::string pfx = dir_key + "/";
        for (const auto& kv : files) {
            if (kv.first.size() > pfx.size() && kv.first.compare(0, pfx.size(), pfx) == 0) {
                return true;
            }
        }
        *err = ENOENT;
        return false;
    }

    // Resolves `p` component by component like a POSIX/Vita filesystem. Recognises a device prefix
    // only via device_name_length(), rejects ".." above a device root, validates intermediate
    // components before "..", and rejects trailing "/" on a regular file (ENOTDIR).
    // Returns true and sets *out_key on valid resolution; returns false and sets *err_out on error.
    // Caller holds fs_mu.
    bool resolve_locked(const char* p, std::string* out_key, bool* out_trailing_slash, int* err_out) const {
        if (!p || !*p) {
            *err_out = ENOENT;
            return false;
        }
        std::string prefix;
        const char* s = p;
        bool is_device = false;
        bool is_posix_root = false;
        const size_t dev_len = radical_vita::device_name_length(s);
        if (dev_len > 0 && s[dev_len] == ':') {
            prefix.assign(s, dev_len + 1);
            s += dev_len + 1;
            is_device = true;
        } else if (*s == '/') {
            prefix = "/";
            is_posix_root = true;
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
            const size_t len = size_t(s - start);
            if (len == 1 && start[0] == '.') {
                if (!*s && !parts.empty()) trailing_slash = true;
                continue;
            }
            if (len == 2 && start[0] == '.' && start[1] == '.') {
                if (parts.empty()) {
                    if (is_device) {
                        *err_out = ENOENT;
                        return false;
                    }
                    if (!is_posix_root) parts.emplace_back("..");
                    continue;
                }
                if (parts.back() == "..") {
                    parts.emplace_back("..");
                    continue;
                }
                int dir_err = ENOENT;
                const std::string cur = join_key(prefix, parts);
                if (!is_existing_dir_locked(cur, &dir_err)) {
                    *err_out = dir_err;
                    return false;
                }
                parts.pop_back();
                continue;
            }
            // If there is another component after an existing regular file, that's ENOTDIR.
            if (!parts.empty()) {
                const std::string parent = join_key(prefix, parts);
                auto pit = files.find(parent);
                if (pit != files.end() && !pit->second.is_dir) {
                    *err_out = ENOTDIR;
                    return false;
                }
            }
            std::string comp;
            comp.reserve(len);
            for (size_t i = 0; i < len; i++) comp.push_back(fold_char(start[i]));
            parts.push_back(std::move(comp));
        }

        const std::string key = join_key(prefix, parts);
        if (trailing_slash) {
            auto it = files.find(key);
            if (it != files.end() && !it->second.is_dir) {
                *err_out = ENOTDIR;
                return false;
            }
        }
        *out_key = key;
        if (out_trailing_slash) *out_trailing_slash = trailing_slash;
        return true;
    }

    // Convenience helper for test setup (inserting keys into `files`).
    std::string norm(const char* p) const {
        if (!p) return {};
        std::string key;
        int err = 0;
        if (resolve_locked(p, &key, nullptr, &err)) return key;
        return fold_key(p);
    }

    bool exists(const char* path, bool* is_dir) {
        std::lock_guard<std::mutex> lk(fs_mu);
        exists_calls++;
        if (record_raw_paths && path) raw_paths.emplace_back(path);
        if (!stat_err_path.empty() && stat_err_path == path) {
            errno = stat_err_no;
            return false;
        }
        std::string key;
        int err = ENOENT;
        if (!resolve_locked(path, &key, nullptr, &err)) {
            errno = err;
            return false;
        }
        auto it = files.find(key);
        if (it == files.end()) {
            errno = ENOENT;
            return false;
        }
        if (is_dir) *is_dir = it->second.is_dir;
        return true;
    }

    int rename_raw(const char* from, const char* to) {
        std::function<void(const char*, const char*)> cb;
        {
            std::lock_guard<std::mutex> lk(fs_mu);
            rename_calls++;
            if (record_raw_paths) {
                if (from) raw_paths.emplace_back(from);
                if (to) raw_paths.emplace_back(to);
            }
            if (!fail_rename_from.empty() && fail_rename_from == from) {
                errno = fail_rename_errno;
                return -1;
            }
            std::string kfrom, kto;
            bool to_trailing = false;
            int err = ENOENT;
            if (!resolve_locked(from, &kfrom, nullptr, &err)) {
                errno = err;
                return -1;
            }
            if (!resolve_locked(to, &kto, &to_trailing, &err)) {
                errno = err;
                return -1;
            }
            auto it = files.find(kfrom);
            if (it == files.end()) {
                errno = ENOENT;
                return -1;
            }
            if (to_trailing && !it->second.is_dir) {
                errno = ENOTDIR;
                return -1;
            }
            auto dst = files.find(kto);
            if (dst != files.end()) {
                if (allow_same_dir_case_rename && case_insensitive && it->second.is_dir && dst->second.is_dir &&
                    kfrom == kto) {
                    cb = on_after_rename;
                } else {
                    if (!it->second.is_dir && dst->second.is_dir) {
                        errno = EISDIR;
                        return -1;
                    }
                    if (it->second.is_dir && !dst->second.is_dir) {
                        errno = ENOTDIR;
                        return -1;
                    }
                    errno = EEXIST;
                    return -1;
                }
            } else {
                FakeEntry e = std::move(it->second);
                files.erase(it);
                files.emplace(kto, std::move(e));
                cb = on_after_rename;
            }
        }
        if (cb) cb(from, to);
        return 0;
    }

    int remove_raw(const char* path) {
        std::lock_guard<std::mutex> lk(fs_mu);
        remove_calls++;
        if (record_raw_paths && path) raw_paths.emplace_back(path);
        std::string key;
        int err = ENOENT;
        if (!resolve_locked(path, &key, nullptr, &err)) {
            errno = err;
            return -1;
        }
        auto it = files.find(key);
        if (it == files.end()) {
            errno = ENOENT;
            return -1;
        }
        files.erase(it);
        return 0;
    }

    // Simulates __wrap_stat / __wrap_open(O_RDONLY): read without state.mu, recover on ENOENT, retry only if true.
    bool wrapped_read(radical_vita::FileReplaceState& state, const char* raw_path, std::string* out, int* lookups) {
        const char* path = radical_vita::device_path(raw_path);
        const uint64_t seq = radical_vita::rename_seq(state);
        auto try_read = [&]() -> bool {
            (*lookups)++;
            std::lock_guard<std::mutex> lk(fs_mu);
            std::string key;
            int err = ENOENT;
            if (!resolve_locked(path, &key, nullptr, &err)) {
                errno = err;
                return false;
            }
            auto it = files.find(key);
            if (it == files.end()) {
                errno = ENOENT;
                return false;
            }
            if (out) *out = it->second.data;
            return true;
        };
        if (try_read()) return true;
        if (errno == ENOENT && radical_vita::recover_replaced(state, *this, path, seq)) {
            return try_read();
        }
        return false;
    }
};

void test_file_replace() {
    // 1. Normal ENOENT miss: no backup, no concurrent rename -> recover returns false, errno stays ENOENT,
    //    only 1 exists() check (for the backup), and caller does NOT retry (2 total syscalls, not 4).
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        int lookups = 0;
        std::string out;
        bool ok = fs.wrapped_read(state, "ux0:data/missing.dat", &out, &lookups);
        expect(!ok, "normal miss fails");
        expect(errno == ENOENT, "normal miss preserves ENOENT");
        expect(lookups == 1, "normal miss does not retry open/stat");
        expect(fs.exists_calls == 1, "normal miss checks only backup existence (no redundant exists(path))");
        expect(fs.rename_calls == 0, "normal miss performs no rename");
    }

    // 2. Crash recovery: destination missing, backup present -> restores backup and retry succeeds.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat.radical-replace"] = {"old-save", false};
        int lookups = 0;
        std::string out;
        bool ok = fs.wrapped_read(state, "app0:/ux0:data/save.dat", &out, &lookups);
        expect(ok && out == "old-save", "crash recovery restores backup and retry succeeds");
        expect(lookups == 2, "crash recovery retries once");
        expect(fs.files.count("ux0:data/save.dat") == 1, "destination restored on disk");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0, "backup consumed by restore");
    }

    // 3. Stale backup when destination already exists: recover_replaced must not clobber destination
    //    and must delete the stale backup under state.mu.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat"] = {"fresh", false};
        fs.files["ux0:data/save.dat.radical-replace"] = {"stale", false};
        errno = ENOENT;
        const uint64_t seq = radical_vita::rename_seq(state);
        bool retry = radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", seq);
        expect(!retry, "stale backup with existing target returns false");
        expect(errno == ENOENT, "stale backup preserves errno");
        expect(fs.files["ux0:data/save.dat"].data == "fresh", "existing target is not overwritten by stale backup");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0,
               "recover_replaced deletes stale backup when destination exists");
    }

    // 4. rename(x, x) succeeds when x exists (including redundant device prefix / slashes), fails ENOENT when missing.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat"] = {"same", false};
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/save.dat") == 0,
               "rename(x, x) succeeds when x exists");
        expect(fs.files["ux0:data/save.dat"].data == "same", "rename(x, x) preserves file");
        expect(fs.rename_calls == 0, "rename(x, x) performs no underlying rename");
        expect(radical_vita::replace_rename(state, fs, "app0:/ux0:data//save.dat", "ux0:data/save.dat") == 0,
               "rename(x, x) succeeds across device prefix and double slash");
        expect(radical_vita::replace_rename(state, fs, "ux0:data/absent.dat", "ux0:data/absent.dat") == -1 &&
                   errno == ENOENT,
               "rename(x, x) fails with ENOENT when x does not exist");
    }

    // 5. Replacement rename replaces file, removes stale backup, and rolls back on step 2 failure.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/tmp.dat"] = {"new", false};
        fs.files["ux0:data/save.dat"] = {"old", false};
        fs.files["ux0:data/save.dat.radical-replace"] = {"stale", false};
        expect(radical_vita::replace_rename(state, fs, "ux0:data/tmp.dat", "ux0:data/save.dat") == 0,
               "replace_rename succeeds with stale backup");
        expect(fs.files["ux0:data/save.dat"].data == "new", "replace_rename moves new file into place");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0, "replace_rename removes backup");

        // Rollback on step 2 failure.
        fs.files["ux0:data/tmp2.dat"] = {"bad", false};
        fs.fail_rename_from = "ux0:data/tmp2.dat";
        fs.fail_rename_errno = ENOSPC;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/tmp2.dat", "ux0:data/save.dat") == -1 &&
                   errno == ENOSPC,
               "replace_rename returns step 2 errno on failure");
        expect(fs.files["ux0:data/save.dat"].data == "new", "rollback restores original destination");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0, "rollback removes backup");
    }

    // 6. Concurrent open/stat landing between step 1 (to -> backup) and step 2 (from -> to):
    //    mutex prevents recover_replaced from restoring the backup mid-rename, and seq change causes
    //    a retry that observes the new file once rename finishes.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/tmp.dat"] = {"v2", false};
        fs.files["ux0:data/save.dat"] = {"v1", false};

        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool step1_done = false;
        bool reader_saw_enoent = false;

        fs.on_after_rename = [&](const char* from, const char* to) {
            if (std::strcmp(from, "ux0:data/save.dat") == 0 &&
                std::strcmp(to, "ux0:data/save.dat.radical-replace") == 0) {
                {
                    std::lock_guard<std::mutex> lk(sync_mu);
                    step1_done = true;
                }
                sync_cv.notify_all();
                // Wait until the reader has hit ENOENT and is blocked on state.mu inside recover_replaced.
                std::unique_lock<std::mutex> lk(sync_mu);
                sync_cv.wait(lk, [&] { return reader_saw_enoent; });
                // Give the reader thread a brief moment to enter state.mu so the race is genuinely contested.
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };

        int rename_rc = -1;
        std::thread writer([&] {
            rename_rc = radical_vita::replace_rename(state, fs, "ux0:data/tmp.dat", "ux0:data/save.dat");
        });

        // Reader waits for step 1 to remove `to`, then executes the open/stat + recover + retry sequence.
        {
            std::unique_lock<std::mutex> lk(sync_mu);
            sync_cv.wait(lk, [&] { return step1_done; });
        }
        const uint64_t seq = radical_vita::rename_seq(state);
        bool first_hit = false;
        {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            first_hit = fs.files.count("ux0:data/save.dat") != 0;
        }
        expect(!first_hit, "reader observed the window between step 1 and step 2");
        {
            std::lock_guard<std::mutex> lk(sync_mu);
            reader_saw_enoent = true;
        }
        sync_cv.notify_all();

        errno = ENOENT;
        bool should_retry = radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", seq);
        writer.join();

        expect(rename_rc == 0, "concurrent replace_rename completes cleanly without backup interference");
        expect(should_retry, "concurrent reader is told to retry after rename completes");
        expect(fs.files["ux0:data/save.dat"].data == "v2", "destination holds v2 after concurrent read/rename");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0, "no backup left after concurrent rename");
    }

    // 7. Finding 1: two concurrent readers miss an interrupted replacement; the first restores the
    //    backup and the second must also be told to retry instead of returning ENOENT.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat.radical-replace"] = {"recovered", false};
        const uint64_t seq1 = radical_vita::rename_seq(state);
        const uint64_t seq2 = radical_vita::rename_seq(state);
        errno = ENOENT;
        bool retry1 = radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", seq1);
        expect(retry1, "first reader restores backup and retries");
        expect(fs.files.count("ux0:data/save.dat") == 1 && fs.files["ux0:data/save.dat"].data == "recovered",
               "first reader restored destination");
        errno = ENOENT;
        bool retry2 = radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", seq2);
        expect(retry2, "second concurrent reader also retries after first reader recovered backup");
    }

    // 8. Case-variant renames on case-insensitive (exFAT) vs case-sensitive (Vita3K on Linux) FS.
    {
        // 8a. Case-insensitive exFAT: two spellings of the same file preserve the file (step 1 moves
        //     `to` to backup, sees `from` vanished, restores backup -> `to`, returns 0).
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.case_insensitive = true;
        fs.files[fs.norm("ux0:data/sub")] = {"", true};
        fs.files[fs.norm("ux0:data/Save.dat")] = {"exfat-save", false};
        expect(radical_vita::replace_rename(state, fs, "ux0:data/Save.dat", "ux0:data/save.dat") == 0,
               "case-insensitive same-entry rename(Save.dat, save.dat) succeeds");
        expect(fs.files[fs.norm("ux0:data/Save.dat")].data == "exfat-save", "file preserved after case-variant rename");
        expect(fs.files.count(fs.norm("ux0:data/save.dat.radical-replace")) == 0,
               "no backup left after case-insensitive same-entry rename");
        expect(radical_vita::replace_rename(state, fs, "ux0:/data/./sub/../Save.dat", "ux0:data//save.dat") == 0,
               "normalised case-variant same-entry rename succeeds");
        expect(fs.files[fs.norm("ux0:data/Save.dat")].data == "exfat-save",
               "file preserved after normalised case-variant rename");

        // 8b. Case-sensitive FS where destination does not exist: renames entry to new case.
        FakeFs cs_fs;
        cs_fs.case_insensitive = false;
        cs_fs.files["ux0:data/Save.dat"] = {"cs-save", false};
        expect(radical_vita::replace_rename(state, cs_fs, "ux0:data/Save.dat", "ux0:data/save.dat") == 0,
               "case-sensitive case-change rename succeeds");
        expect(cs_fs.rename_calls == 1 && cs_fs.files.count("ux0:data/save.dat") == 1 &&
                   cs_fs.files["ux0:data/save.dat"].data == "cs-save",
               "case-sensitive case-change renames entry to new case");

        // 8c. Finding 1: case-sensitive FS where BOTH Save.dat and save.dat exist as distinct files:
        //     must replace save.dat with Save.dat (NOT silently do nothing!).
        FakeFs cs2;
        cs2.case_insensitive = false;
        cs2.files["ux0:data/Save.dat"] = {"upper-new", false};
        cs2.files["ux0:data/save.dat"] = {"lower-old", false};
        expect(radical_vita::replace_rename(state, cs2, "ux0:data/Save.dat", "ux0:data/save.dat") == 0,
               "case-sensitive two-files rename(Save.dat, save.dat) succeeds");
        expect(cs2.files.count("ux0:data/Save.dat") == 0, "case-sensitive two-files rename consumes Save.dat");
        expect(cs2.files.count("ux0:data/save.dat") == 1 && cs2.files["ux0:data/save.dat"].data == "upper-new",
               "case-sensitive two-files rename replaces save.dat with Save.dat");
        expect(cs2.files.count("ux0:data/save.dat.radical-replace") == 0,
               "case-sensitive two-files rename leaves no backup");

        // 8d. Finding 1: never short-circuit when `to` is a directory unless `from` is that same directory.
        //     Case-sensitive file `Save.dat` onto directory `save.dat` must fail with EISDIR.
        FakeFs cs_dir;
        cs_dir.case_insensitive = false;
        cs_dir.files["ux0:data/Save.dat"] = {"file-data", false};
        cs_dir.files["ux0:data/save.dat"] = {"", true};
        errno = 0;
        expect(radical_vita::replace_rename(state, cs_dir, "ux0:data/Save.dat", "ux0:data/save.dat") == -1 &&
                   errno == EISDIR,
               "case-sensitive file onto case-variant directory fails with EISDIR (no short-circuit)");
        expect(cs_dir.files.count("ux0:data/Save.dat") == 1 && cs_dir.files["ux0:data/save.dat"].is_dir,
               "failed file-onto-dir rename leaves both entries intact");

        //     Case-sensitive two distinct directories `Dir` and `dir` must not short-circuit.
        FakeFs cs_dirs;
        cs_dirs.case_insensitive = false;
        cs_dirs.files["ux0:data/Dir"] = {"", true};
        cs_dirs.files["ux0:data/dir"] = {"", true};
        errno = 0;
        expect(radical_vita::replace_rename(state, cs_dirs, "ux0:data/Dir", "ux0:data/dir") == -1 && errno == EEXIST,
               "case-sensitive distinct directories Dir -> dir do not short-circuit");
        expect(cs_dirs.files.count("ux0:data/Dir") == 1 && cs_dirs.files.count("ux0:data/dir") == 1,
               "both distinct directories remain intact");

        //     Case-sensitive directory `Sub` onto regular file `sub` must fail with ENOTDIR without touching `sub`.
        FakeFs cs_dir2file;
        cs_dir2file.case_insensitive = false;
        cs_dir2file.files["ux0:data/Sub"] = {"", true};
        cs_dir2file.files["ux0:data/sub"] = {"keep-file", false};
        errno = 0;
        expect(radical_vita::replace_rename(state, cs_dir2file, "ux0:data/Sub", "ux0:data/sub") == -1 &&
                   errno == ENOTDIR,
               "case-sensitive directory onto case-variant regular file fails with ENOTDIR");
        expect(cs_dir2file.files["ux0:data/sub"].data == "keep-file" && cs_dir2file.files["ux0:data/Sub"].is_dir,
               "failed dir-onto-file rename leaves both entries intact");

        //     Case-insensitive directory `Dir` -> `dir` is passed straight to rename_raw with no probe.
        FakeFs ci_dir;
        ci_dir.case_insensitive = true;
        ci_dir.allow_same_dir_case_rename = true;
        ci_dir.files[ci_dir.norm("ux0:data/Dir")] = {"", true};
        expect(radical_vita::replace_rename(state, ci_dir, "ux0:data/Dir", "ux0:data/dir") == 0,
               "case-insensitive directory Dir -> dir passes through rename_raw result");
        expect(ci_dir.rename_calls == 1 && ci_dir.files.count(ci_dir.norm("ux0:data/Dir")) == 1 &&
                   ci_dir.files[ci_dir.norm("ux0:data/Dir")].is_dir,
               "case-insensitive directory Dir -> dir makes exactly one raw rename call");
    }

    // 9. Finding 4: O_CREAT opens coordinate with replace_rename() and recover an interrupted backup
    //    before creating.
    {
        // 9a. Interrupted replacement: O_CREAT without O_TRUNC must recover backup instead of creating
        //     an empty file that hides the backup; O_CREAT|O_EXCL must fail with EEXIST.
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat.radical-replace"] = {"recoverable", false};
        std::string opened_data;
        int rc = radical_vita::open_create(state, fs, "app0:/ux0:data/save.dat", [&](const char* p) {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            auto it = fs.files.find(fs.norm(p));
            if (it == fs.files.end()) {
                fs.files[fs.norm(p)] = {"", false};
                opened_data = "";
                return 1;
            }
            opened_data = it->second.data;
            return 1;
        });
        expect(rc == 1 && opened_data == "recoverable",
               "O_CREAT recovers leftover backup before opening instead of creating an empty file");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0, "backup consumed before O_CREAT");

        // O_CREAT|O_EXCL against an interrupted replacement must recover and report EEXIST.
        fs.files.clear();
        fs.files["ux0:data/save.dat.radical-replace"] = {"keep-me", false};
        int excl_rc = radical_vita::open_create(state, fs, "ux0:data/save.dat", [&](const char* p) {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            if (fs.files.count(fs.norm(p))) {
                errno = EEXIST;
                return -1;
            }
            fs.files[fs.norm(p)] = {"clobbered", false};
            return 1;
        });
        expect(excl_rc == -1 && errno == EEXIST, "O_CREAT|O_EXCL fails with EEXIST after recovering backup");
        expect(fs.files["ux0:data/save.dat"].data == "keep-me", "O_CREAT|O_EXCL preserves recovered backup");

        // 9b. Concurrent O_CREAT|O_EXCL while replace_rename is between step 1 and step 2 must wait on
        //     state.mu and then fail with EEXIST instead of creating the destination in the gap.
        fs.files.clear();
        fs.files["ux0:data/tmp.dat"] = {"v2", false};
        fs.files["ux0:data/save.dat"] = {"v1", false};
        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool step1_done = false;
        bool creator_started = false;
        fs.on_after_rename = [&](const char* from, const char* to) {
            if (std::strcmp(from, "ux0:data/save.dat") == 0 &&
                std::strcmp(to, "ux0:data/save.dat.radical-replace") == 0) {
                {
                    std::lock_guard<std::mutex> lk(sync_mu);
                    step1_done = true;
                }
                sync_cv.notify_all();
                std::unique_lock<std::mutex> lk(sync_mu);
                sync_cv.wait(lk, [&] { return creator_started; });
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };
        int rename_rc = -1;
        std::thread writer([&] {
            rename_rc = radical_vita::replace_rename(state, fs, "ux0:data/tmp.dat", "ux0:data/save.dat");
        });
        {
            std::unique_lock<std::mutex> lk(sync_mu);
            sync_cv.wait(lk, [&] { return step1_done; });
        }
        int create_errno = 0;
        std::thread creator([&] {
            {
                std::lock_guard<std::mutex> lk(sync_mu);
                creator_started = true;
            }
            sync_cv.notify_all();
            int r = radical_vita::open_create(state, fs, "ux0:data/save.dat", [&](const char* p) {
                std::lock_guard<std::mutex> lk(fs.fs_mu);
                if (fs.files.count(fs.norm(p))) {
                    errno = EEXIST;
                    return -1;
                }
                fs.files[fs.norm(p)] = {"raced-empty", false};
                return 1;
            });
            create_errno = (r < 0) ? errno : 0;
        });
        writer.join();
        creator.join();
        expect(rename_rc == 0, "replace_rename succeeds despite concurrent O_CREAT|O_EXCL");
        expect(create_errno == EEXIST, "concurrent O_CREAT|O_EXCL sees EEXIST after replace_rename finishes");
        expect(fs.files["ux0:data/save.dat"].data == "v2", "destination holds v2 after concurrent O_CREAT|O_EXCL");
    }

    // 10. Finding 5: stopped-world safety (no deadlock when a suspended mutator holds state.mu).
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        std::unique_lock<std::mutex> held(state.mu);
        const uint64_t seq = radical_vita::rename_seq(state);

        // 10a. Common ENOENT miss path is lock-free even when world_stopped is false.
        auto fut_miss = std::async(std::launch::async, [&] {
            errno = ENOENT;
            return radical_vita::recover_replaced(state, fs, "ux0:data/missing.dat", seq);
        });
        const bool miss_done = fut_miss.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready;
        expect(miss_done, "common ENOENT miss path does not block on state.mu");

        // 10b. Stopped world with a backup present and odd seq (mutator suspended mid-rename):
        //      recover_replaced and open_create must use try_lock and return without deadlocking.
        fs.files["ux0:data/save.dat.radical-replace"] = {"in-flight", false};
        state.seq.fetch_add(1, std::memory_order_acq_rel);
        auto fut_rec = std::async(std::launch::async, [&] {
            errno = ENOENT;
            return radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", seq, /*world_stopped=*/true);
        });
        const bool rec_done = fut_rec.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready;
        expect(rec_done, "stopped-world recover_replaced does not deadlock when state.mu is held");

        auto fut_creat = std::async(std::launch::async, [&] {
            return radical_vita::open_create(
                state, fs, "ux0:data/prof.log", [](const char*) { return 42; }, /*world_stopped=*/true);
        });
        const bool creat_done = fut_creat.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready;
        expect(creat_done, "stopped-world open_create does not deadlock when state.mu is held");

        state.seq.fetch_add(1, std::memory_order_release);
        held.unlock();
        expect(!fut_miss.get(), "common ENOENT miss returns false without lock");
        expect(!fut_rec.get(), "stopped-world contended recover_replaced falls back to false");
        expect(fut_creat.get() == 42, "stopped-world contended open_create falls back to raw open");
    }

    // 11. Finding 6: replace_rename preserves non-ENOENT source lookup errors (e.g. ENOTDIR).
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.stat_err_path = "ux0:data/file.txt/child";
        fs.stat_err_no = ENOTDIR;
        errno = 0;
        int rc = radical_vita::replace_rename(state, fs, "ux0:data/file.txt/child", "ux0:data/dst.dat");
        expect(rc == -1 && errno == ENOTDIR, "replace_rename preserves source ENOTDIR instead of masking as ENOENT");
    }

    // 12. Finding 3: normalize_path() edge cases and short-circuit order (must confirm ops.exists(to)
    //     before short-circuiting, keep original paths for real FS calls, recognise devices only via
    //     device_name_length(), preserve '..' above a device root, and preserve trailing '/' on regular files).
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat"] = {"ok", false};
        fs.files["ux0:data/file.txt"] = {"regular", false};

        // 12a. ux0:../data/save.dat: '..' above device root must not be dropped.
        expect(!radical_vita::same_path("ux0:../data/save.dat", "ux0:data/save.dat", false),
               "same_path does not drop '..' above ux0: device root");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:../data/save.dat") == -1 &&
                   errno == ENOENT,
               "rename(save.dat, ux0:../data/save.dat) fails with ENOENT");

        // 12b. ux0:data/nonexistent/../save.dat: nonexistent intermediate dir must fail ENOENT.
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/nonexistent/../save.dat") == -1 &&
                   errno == ENOENT,
               "rename(save.dat, ux0:data/nonexistent/../save.dat) fails with ENOENT");

        // 12c. ux0:data/file.txt/../save.dat: regular-file intermediate component must fail ENOTDIR.
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/file.txt/../save.dat") == -1 &&
                   errno == ENOTDIR,
               "rename(save.dat, ux0:data/file.txt/../save.dat) fails with ENOTDIR");

        // 12d. ux0:data/save.dat/: trailing slash on a regular file must fail ENOTDIR and not match.
        expect(!radical_vita::same_path("ux0:data/save.dat", "ux0:data/save.dat/", false),
               "same_path does not strip trailing '/' from regular file path");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/save.dat/") == -1 &&
                   errno == ENOTDIR,
               "rename(save.dat, ux0:data/save.dat/) fails with ENOTDIR");

        // 12e. Save:1/x against Save:/1/x: colon in non-device name is not a device prefix.
        expect(!radical_vita::same_path("Save:1/x", "Save:/1/x", false),
               "same_path treats Save:1/x and Save:/1/x as distinct (exact)");
        expect(!radical_vita::same_path("Save:1/x", "Save:/1/x", true),
               "same_path treats Save:1/x and Save:/1/x as distinct (fold)");
        FakeFs colon_fs;
        colon_fs.files["Save:1/x"] = {"from-save1", false};
        colon_fs.files["Save:/1/x"] = {"from-save-slash", false};
        expect(radical_vita::replace_rename(state, colon_fs, "Save:1/x", "Save:/1/x") == 0,
               "rename(Save:1/x, Save:/1/x) replaces distinct target");
        expect(colon_fs.files.count("Save:1/x") == 0 && colon_fs.files["Save:/1/x"].data == "from-save1",
               "Save:/1/x holds Save:1/x contents after rename");

        // 12f. a:b/../c: 'a:' is not a Vita device ([a-z]+[0-9]+:), so 'a:b' is a normal component.
        expect(!radical_vita::same_path("a:b/../c", "a:c", false),
               "same_path does not treat 'a:' as a device prefix in a:b/../c");
        expect(radical_vita::normalize_path("a:b/../c", false) == "c",
               "normalize_path(a:b/../c) resolves to 'c', not 'a:c'");
        FakeFs ab_fs;
        ab_fs.files["c"] = {"val-c", false};
        ab_fs.files["a:c"] = {"val-ac", false};
        errno = 0;
        expect(radical_vita::replace_rename(state, ab_fs, "a:c", "a:b/../c") == -1 && errno == ENOENT,
               "rename(a:c, a:b/../c) fails ENOENT (does not treat 'a:' as device prefix)");
        errno = 0;
        expect(radical_vita::replace_rename(state, ab_fs, "c", "a:b/../c") == -1 && errno == ENOENT,
               "rename(c, a:b/../c) fails ENOENT when directory 'a:b' does not exist");
        ab_fs.files["a:b"] = {"file-ab", false};
        errno = 0;
        expect(radical_vita::replace_rename(state, ab_fs, "c", "a:b/../c") == -1 && errno == ENOTDIR,
               "rename(c, a:b/../c) fails ENOTDIR when 'a:b' is a regular file");

        // 12g. Real FS calls receive original (non-normalised) paths.
        FakeFs raw_fs;
        raw_fs.files["ux0:data/src.dat"] = {"src", false};
        raw_fs.record_raw_paths = true;
        expect(radical_vita::replace_rename(state, raw_fs, "ux0:/data//./src.dat", "ux0:/data//dst.dat") == 0,
               "rename with unnormalised valid paths succeeds");
        bool saw_orig_from = false, saw_orig_to = false;
        for (const auto& p : raw_fs.raw_paths) {
            if (p == "ux0:/data//./src.dat") saw_orig_from = true;
            if (p == "ux0:/data//dst.dat") saw_orig_to = true;
        }
        expect(saw_orig_from && saw_orig_to, "FS ops receive original paths, not normalised ones");
    }

    // 13. Finding 4: stale backup cleanup in open_create and rename-away (plus stat -> ENOENT).
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;

        // 13a. open_create when both `path` and `<path>.radical-replace` exist deletes the stale backup.
        fs.files["ux0:data/save.dat"] = {"current", false};
        fs.files["ux0:data/save.dat.radical-replace"] = {"stale", false};
        int fd = radical_vita::open_create(state, fs, "ux0:data/save.dat", [&](const char* p) {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            return fs.files.count(fs.norm(p)) ? 7 : -1;
        });
        expect(fd == 7, "open_create succeeds with existing file and stale backup");
        expect(fs.files["ux0:data/save.dat"].data == "current", "open_create keeps current file");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0,
               "open_create deletes stale backup when destination exists");

        // 13b. Rename-away with stale backup: moving save.dat -> moved.dat must clear save.dat's
        //      stale backup so a subsequent stat(save.dat) reports ENOENT instead of resurrecting it.
        fs.files.clear();
        fs.files["ux0:data/save.dat"] = {"current", false};
        fs.files["ux0:data/save.dat.radical-replace"] = {"old-stale", false};
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/moved.dat") == 0,
               "rename-away with stale backup succeeds");
        expect(fs.files["ux0:data/moved.dat"].data == "current", "moved.dat has current contents");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0,
               "rename-away removes stale backup of source");
        int lookups = 0;
        std::string read_back;
        errno = 0;
        bool found = fs.wrapped_read(state, "ux0:data/save.dat", &read_back, &lookups);
        expect(!found && errno == ENOENT, "stat after rename-away reports ENOENT (stale backup does not resurrect)");
    }

    // 14. Finding 5: open_create with O_CREAT|O_TRUNC, O_CREAT|O_APPEND, errno preservation on success,
    //     and replace_rename with world_stopped=true.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;

        // 14a. O_CREAT|O_TRUNC on interrupted replacement + stale backup, plus errno preservation.
        fs.files["ux0:data/trunc.dat"] = {"existing", false};
        fs.files["ux0:data/trunc.dat.radical-replace"] = {"stale-old", false};
        errno = EAGAIN;
        int rc = radical_vita::open_create(state, fs, "ux0:data/trunc.dat", [&](const char* p) {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            fs.files[fs.norm(p)] = {"", false};  // O_CREAT|O_TRUNC
            return 3;
        });
        expect(rc == 3 && errno == EAGAIN, "open_create(O_CREAT|O_TRUNC) preserves errno on success");
        expect(fs.files["ux0:data/trunc.dat"].data.empty(), "O_CREAT|O_TRUNC truncates file");
        expect(fs.files.count("ux0:data/trunc.dat.radical-replace") == 0,
               "O_CREAT|O_TRUNC removes stale backup");

        // 14b. O_CREAT|O_APPEND on interrupted replacement recovers backup before appending and preserves errno.
        fs.files.clear();
        fs.files["ux0:data/log.dat.radical-replace"] = {"line1\n", false};
        errno = EINTR;
        rc = radical_vita::open_create(state, fs, "ux0:data/log.dat", [&](const char* p) {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            fs.files[fs.norm(p)].data += "line2\n";  // O_CREAT|O_APPEND
            return 4;
        });
        expect(rc == 4 && errno == EINTR, "open_create(O_CREAT|O_APPEND) preserves errno on success");
        expect(fs.files["ux0:data/log.dat"].data == "line1\nline2\n",
               "O_CREAT|O_APPEND appends to recovered backup instead of losing it");
        expect(fs.files.count("ux0:data/log.dat.radical-replace") == 0, "backup consumed before O_CREAT|O_APPEND");

        // 14c. replace_rename with world_stopped=true: falls back to rename_raw when state.mu is held
        //      (no deadlock), and performs normal safe replacement when uncontended.
        fs.files.clear();
        fs.files["ux0:data/a.dat"] = {"a", false};
        {
            std::unique_lock<std::mutex> held(state.mu);
            auto fut = std::async(std::launch::async, [&] {
                return radical_vita::replace_rename(state, fs, "ux0:data/a.dat", "ux0:data/b.dat",
                                                    /*world_stopped=*/true);
            });
            const bool done = fut.wait_for(std::chrono::milliseconds(200)) == std::future_status::ready;
            expect(done, "stopped-world replace_rename does not deadlock when state.mu is held");
            held.unlock();
            expect(fut.get() == 0 && fs.files["ux0:data/b.dat"].data == "a",
                   "stopped-world contended replace_rename falls back to rename_raw");
        }
        fs.files["ux0:data/c.dat"] = {"c", false};
        expect(radical_vita::replace_rename(state, fs, "ux0:data/c.dat", "ux0:data/b.dat",
                                            /*world_stopped=*/true) == 0 &&
                   fs.files["ux0:data/b.dat"].data == "c" &&
                   fs.files.count("ux0:data/b.dat.radical-replace") == 0,
               "stopped-world uncontended replace_rename performs normal safe replace");
    }

    // 15. Reserved internal backup names: replace_rename refuses any `from` or `to` whose final
    //     component ends in `.radical-replace` or `.radical-replace.prev` with EINVAL.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/save.dat"] = {"current", false};
        fs.files["ux0:data/save.dat.radical-replace"] = {"backup", false};
        fs.files["ux0:data/save.dat.radical-replace.prev"] = {"user-prev", false};

        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat.radical-replace", "ux0:data/save.dat") == -1 &&
                   errno == EINVAL,
               "replace_rename(from .radical-replace) fails with EINVAL");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/save.dat.radical-replace") == -1 &&
                   errno == EINVAL,
               "replace_rename(to .radical-replace) fails with EINVAL");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat.radical-replace.prev", "ux0:data/save.dat") ==
                       -1 &&
                   errno == EINVAL,
               "replace_rename(from .radical-replace.prev) fails with EINVAL");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/save.dat.radical-replace.prev") ==
                       -1 &&
                   errno == EINVAL,
               "replace_rename(to .radical-replace.prev) fails with EINVAL");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "app0:/ux0:data/save.dat.RADICAL-REPLACE/", "ux0:data/save.dat") ==
                       -1 &&
                   errno == EINVAL,
               "replace_rename refuses uppercase and trailing-slash reserved names with EINVAL");
        errno = 0;
        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/save.dat.Radical-Replace.Prev/.") ==
                       -1 &&
                   errno == EINVAL,
               "replace_rename refuses mixed-case .prev with trailing /. with EINVAL");
        expect(fs.rename_calls == 0 && fs.remove_calls == 0 && fs.exists_calls == 0,
               "reserved-name rename rejections perform zero filesystem calls");
        expect(fs.files["ux0:data/save.dat"].data == "current" &&
                   fs.files["ux0:data/save.dat.radical-replace"].data == "backup" &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "user-prev",
               "reserved-name rename rejections leave all files intact");
    }

    // 16. Finding 4: replace_unlink serialises with state.mu and clears stale backups so
    //     unlink + open(O_CREAT) does not resurrect old content.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        auto raw_unlink = [&](const char* p) { return fs.remove_raw(p); };

        // 16a. Both `save.dat` and stale `save.dat.radical-replace` exist: unlink deletes both,
        //      and a subsequent open(O_CREAT) creates an empty file instead of bringing back old content.
        fs.files["ux0:data/save.dat"] = {"v2-current", false};
        fs.files["ux0:data/save.dat.radical-replace"] = {"v1-stale-old", false};
        errno = EAGAIN;
        expect(radical_vita::replace_unlink(state, fs, "app0:/ux0:data/save.dat", raw_unlink) == 0 && errno == EAGAIN,
               "replace_unlink succeeds and preserves errno");
        expect(fs.files.count("ux0:data/save.dat") == 0, "replace_unlink removes target");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0,
               "replace_unlink removes stale backup");
        std::string opened;
        int fd = radical_vita::open_create(state, fs, "ux0:data/save.dat", [&](const char* p) {
            std::lock_guard<std::mutex> lk(fs.fs_mu);
            auto it = fs.files.find(fs.norm(p));
            if (it == fs.files.end()) {
                fs.files[fs.norm(p)] = {"", false};
                opened = "";
                return 1;
            }
            opened = it->second.data;
            return 1;
        });
        expect(fd == 1 && opened.empty(),
               "unlink then open(O_CREAT) creates empty file and does not resurrect stale backup");

        // 16b. Interrupted replacement (only backup exists): replace_unlink deletes the backup so
        //      a later open(O_CREAT) or stat cannot bring it back.
        fs.files.clear();
        fs.files["ux0:data/save.dat.radical-replace"] = {"interrupted-old", false};
        expect(radical_vita::replace_unlink(state, fs, "ux0:data/save.dat", raw_unlink) == 0,
               "replace_unlink removes leftover backup from interrupted replacement");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0,
               "leftover backup deleted by replace_unlink");
        int lookups = 0;
        std::string out;
        errno = 0;
        expect(!fs.wrapped_read(state, "ux0:data/save.dat", &out, &lookups) && errno == ENOENT,
               "stat after unlinking interrupted replacement reports ENOENT");

        // 16c. Concurrent replace_unlink while replace_rename is between step 1 and step 2 waits
        //      on state.mu and then cleanly deletes the newly installed file.
        fs.files.clear();
        fs.files["ux0:data/tmp.dat"] = {"v2", false};
        fs.files["ux0:data/save.dat"] = {"v1", false};
        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool step1_done = false;
        bool unlinker_started = false;
        fs.on_after_rename = [&](const char* from, const char* to) {
            if (std::strcmp(from, "ux0:data/save.dat") == 0 &&
                std::strcmp(to, "ux0:data/save.dat.radical-replace") == 0) {
                {
                    std::lock_guard<std::mutex> lk(sync_mu);
                    step1_done = true;
                }
                sync_cv.notify_all();
                std::unique_lock<std::mutex> lk(sync_mu);
                sync_cv.wait(lk, [&] { return unlinker_started; });
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };
        int ren_rc = -1, unl_rc = -1;
        std::thread writer([&] {
            ren_rc = radical_vita::replace_rename(state, fs, "ux0:data/tmp.dat", "ux0:data/save.dat");
        });
        {
            std::unique_lock<std::mutex> lk(sync_mu);
            sync_cv.wait(lk, [&] { return step1_done; });
        }
        std::thread unlinker([&] {
            {
                std::lock_guard<std::mutex> lk(sync_mu);
                unlinker_started = true;
            }
            sync_cv.notify_all();
            unl_rc = radical_vita::replace_unlink(state, fs, "ux0:data/save.dat", raw_unlink);
        });
        writer.join();
        unlinker.join();
        expect(ren_rc == 0 && unl_rc == 0, "concurrent replace_rename and replace_unlink both succeed");
        expect(fs.files.count("ux0:data/save.dat") == 0 && fs.files.count("ux0:data/save.dat.radical-replace") == 0,
               "concurrent replace_unlink leaves neither target nor backup");
    }

    // 17. Directory case-variant renames: no probe, no marker, no move-aside. Passed straight to
    //     rename_raw(from, to) with its result and errno returned unchanged in exactly one call.
    {
        radical_vita::FileReplaceState state;

        // 17a. Case-insensitive directory Dir/ -> dir/ when the filesystem returns EEXIST:
        //      exactly 1 rename_raw call, returns -1 with EEXIST unchanged, no markers created.
        FakeFs ci_eexist;
        ci_eexist.case_insensitive = true;
        ci_eexist.files[ci_eexist.norm("ux0:data/Dir")] = {"", true};
        errno = 0;
        expect(radical_vita::replace_rename(state, ci_eexist, "ux0:data/Dir/", "ux0:data/dir/") == -1 &&
                   errno == EEXIST,
               "case-insensitive Dir/ -> dir/ returns rename_raw EEXIST unchanged");
        expect(ci_eexist.rename_calls == 1 && ci_eexist.remove_calls == 0 && ci_eexist.files.size() == 1,
               "directory case-variant rename makes exactly one raw rename call and leaves no marker");

        // 17b. Case-insensitive directory Dir -> dir when the filesystem accepts the case rename:
        //      exactly 1 rename_raw call, returns 0, preserves entry_errno.
        FakeFs ci_ok;
        ci_ok.case_insensitive = true;
        ci_ok.allow_same_dir_case_rename = true;
        ci_ok.files[ci_ok.norm("ux0:data/Dir")] = {"", true};
        errno = EAGAIN;
        expect(radical_vita::replace_rename(state, ci_ok, "ux0:data/Dir", "ux0:data/dir") == 0 && errno == EAGAIN,
               "case-insensitive Dir -> dir returns 0 and preserves entry errno when rename_raw succeeds");
        expect(ci_ok.rename_calls == 1 && ci_ok.remove_calls == 0 && ci_ok.files.size() == 1,
               "case-insensitive Dir -> dir makes exactly one raw rename call");

        // 17c. Case-sensitive distinct directories (including `from` traversing `to/..`):
        //      only the single rename_raw(from, to) runs; both directories stay intact.
        FakeFs cs;
        cs.case_insensitive = false;
        cs.files["ux0:data/Dir"] = {"", true};
        cs.files["ux0:data/dir"] = {"", true};
        errno = 0;
        expect(radical_vita::replace_rename(state, cs, "ux0:data/Dir", "ux0:data/dir") == -1 && errno == EEXIST,
               "case-sensitive Dir -> dir fails with EEXIST");
        expect(cs.rename_calls == 1 && cs.remove_calls == 0 && cs.files.size() == 2,
               "case-sensitive Dir -> dir makes exactly one raw rename call");

        FakeFs cs_dotdot;
        cs_dotdot.case_insensitive = false;
        cs_dotdot.files["ux0:data/Dir"] = {"", true};
        cs_dotdot.files["ux0:data/dir"] = {"", true};
        errno = 0;
        expect(radical_vita::replace_rename(state, cs_dotdot, "ux0:data/dir/../Dir", "ux0:data/dir") == -1 &&
                   errno == EEXIST,
               "case-sensitive dir/../Dir -> dir fails with EEXIST");
        expect(cs_dotdot.rename_calls == 1 && cs_dotdot.remove_calls == 0 && cs_dotdot.files.size() == 2,
               "case-sensitive dir/../Dir -> dir makes exactly one raw rename call");

        // 17d. Arbitrary filesystem error (e.g. EROFS) is passed straight back unchanged.
        FakeFs ro;
        ro.case_insensitive = true;
        ro.files[ro.norm("ux0:data/Dir")] = {"", true};
        ro.fail_rename_from = "ux0:data/Dir";
        ro.fail_rename_errno = EROFS;
        errno = 0;
        expect(radical_vita::replace_rename(state, ro, "ux0:data/Dir", "ux0:data/dir") == -1 && errno == EROFS,
               "directory case-variant rename passes rename_raw errno (EROFS) through unchanged");
        expect(ro.rename_calls == 1 && ro.files.size() == 1,
               "EROFS directory case-variant rename invokes rename_raw once");
    }

    // 18. Reserved names in open_create / replace_unlink, and unrelated `.radical-replace.prev`
    //     files are never deleted by any wrapper operation.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        auto raw_unlink = [&](const char* p) { return fs.remove_raw(p); };

        // 18a. open_create and replace_unlink refuse reserved names with EINVAL without touching FS.
        fs.files["ux0:data/save.dat.radical-replace"] = {"keep-bak", false};
        fs.files["ux0:data/save.dat.radical-replace.prev"] = {"keep-prev", false};
        bool open_called = false;
        auto raw_open = [&](const char*) {
            open_called = true;
            return 1;
        };
        errno = 0;
        expect(radical_vita::open_create(state, fs, "ux0:data/save.dat.radical-replace", raw_open) == -1 &&
                   errno == EINVAL,
               "open_create refuses .radical-replace with EINVAL");
        errno = 0;
        expect(radical_vita::open_create(state, fs, "ux0:data/save.dat.radical-replace.prev", raw_open) == -1 &&
                   errno == EINVAL,
               "open_create refuses .radical-replace.prev with EINVAL");
        errno = 0;
        expect(radical_vita::open_create(state, fs, "app0:/ux0:data/save.dat.RADICAL-REPLACE/", raw_open) == -1 &&
                   errno == EINVAL,
               "open_create refuses uppercase/trailing-slash reserved name with EINVAL");
        expect(!open_called, "rejected open_create does not invoke open_raw");

        bool unlink_called = false;
        auto spy_unlink = [&](const char* p) {
            unlink_called = true;
            return fs.remove_raw(p);
        };
        errno = 0;
        expect(radical_vita::replace_unlink(state, fs, "ux0:data/save.dat.radical-replace", spy_unlink) == -1 &&
                   errno == EINVAL,
               "replace_unlink refuses .radical-replace with EINVAL");
        errno = 0;
        expect(radical_vita::replace_unlink(state, fs, "ux0:data/save.dat.radical-replace.prev", spy_unlink) == -1 &&
                   errno == EINVAL,
               "replace_unlink refuses .radical-replace.prev with EINVAL");
        errno = 0;
        expect(radical_vita::replace_unlink(state, fs, "ux0:data/save.dat.Radical-Replace.Prev/", spy_unlink) == -1 &&
                   errno == EINVAL,
               "replace_unlink refuses mixed-case .prev with EINVAL");
        expect(!unlink_called, "rejected replace_unlink does not invoke unlink_raw");
        expect(fs.files["ux0:data/save.dat.radical-replace"].data == "keep-bak" &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "keep-prev",
               "rejected open_create/replace_unlink leave reserved-name files untouched");

        // 18b. An unrelated user file named `<path>.radical-replace.prev` is NEVER deleted by
        //      open_create, replace_rename (target or source), replace_unlink, or recover_replaced.
        fs.files.clear();
        fs.files["ux0:data/save.dat"] = {"v1", false};
        fs.files["ux0:data/new.dat"] = {"v2", false};
        fs.files["ux0:data/save.dat.radical-replace.prev"] = {"unrelated-user-file", false};

        expect(radical_vita::open_create(state, fs, "ux0:data/save.dat", [](const char*) { return 1; }) == 1,
               "open_create succeeds alongside unrelated .prev file");
        expect(fs.files.count("ux0:data/save.dat.radical-replace.prev") == 1 &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "unrelated-user-file",
               "open_create leaves unrelated .prev file untouched");

        expect(radical_vita::replace_rename(state, fs, "ux0:data/new.dat", "ux0:data/save.dat") == 0,
               "replace_rename target succeeds alongside unrelated .prev file");
        expect(fs.files["ux0:data/save.dat"].data == "v2" &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "unrelated-user-file",
               "replace_rename target leaves unrelated .prev file untouched");

        expect(radical_vita::replace_rename(state, fs, "ux0:data/save.dat", "ux0:data/moved.dat") == 0,
               "rename-away source succeeds alongside unrelated .prev file");
        expect(fs.files["ux0:data/moved.dat"].data == "v2" &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "unrelated-user-file",
               "rename-away source leaves unrelated .prev file untouched");

        fs.files["ux0:data/save.dat"] = {"v3", false};
        expect(radical_vita::replace_unlink(state, fs, "ux0:data/save.dat", raw_unlink) == 0,
               "replace_unlink succeeds alongside unrelated .prev file");
        expect(fs.files["ux0:data/save.dat.radical-replace.prev"].data == "unrelated-user-file",
               "replace_unlink leaves unrelated .prev file untouched");

        // Interrupted replacement recovery and stale backup cleanup also leave `.prev` untouched.
        fs.files["ux0:data/save.dat.radical-replace"] = {"restored", false};
        const uint64_t seq = radical_vita::rename_seq(state);
        errno = ENOENT;
        expect(radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", seq),
               "recover_replaced restores backup alongside unrelated .prev file");
        expect(fs.files["ux0:data/save.dat"].data == "restored" &&
                   fs.files.count("ux0:data/save.dat.radical-replace") == 0 &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "unrelated-user-file",
               "recover_replaced restores backup without deleting unrelated .prev file");

        fs.files["ux0:data/save.dat.radical-replace"] = {"stale", false};
        errno = ENOENT;
        expect(!radical_vita::recover_replaced(state, fs, "ux0:data/save.dat", radical_vita::rename_seq(state)),
               "recover_replaced cleans stale backup when target exists");
        expect(fs.files.count("ux0:data/save.dat.radical-replace") == 0 &&
                   fs.files["ux0:data/save.dat.radical-replace.prev"].data == "unrelated-user-file",
               "stale backup cleanup leaves unrelated .prev file untouched");
    }

    // 19. Follow-up item 8: failed restore in open_create() and regular-file case-fold rename must
    //     report the error (not open over a recoverable backup or return 0) and keep state.seq even.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;

        // 19a. open_create() restore failure returns -1 with rename errno, does NOT invoke open_raw,
        //      leaves backup intact, and keeps state.seq even.
        fs.files["ux0:data/save.dat.radical-replace"] = {"precious", false};
        fs.fail_rename_from = "ux0:data/save.dat.radical-replace";
        fs.fail_rename_errno = EIO;
        bool open_called = false;
        errno = 0;
        int rc = radical_vita::open_create(state, fs, "ux0:data/save.dat", [&](const char*) {
            open_called = true;
            return 1;
        });
        expect(rc == -1 && errno == EIO, "open_create returns -1 with restore errno when backup restore fails");
        expect(!open_called, "open_create does not call open_raw over an unrecovered backup");
        expect(fs.files.count("ux0:data/save.dat") == 0 &&
                   fs.files["ux0:data/save.dat.radical-replace"].data == "precious",
               "failed open_create restore preserves backup intact");
        expect((radical_vita::rename_seq(state) & 1u) == 0, "state.seq stays even after failed open_create restore");

        // 19b. Regular-file case-fold restore failure returns -1 with rename errno (not 0), leaves
        //      backup intact, and keeps state.seq even.
        FakeFs ci;
        ci.case_insensitive = true;
        ci.files[ci.norm("ux0:data/Save.dat")] = {"exfat-precious", false};
        ci.fail_rename_from = "ux0:data/save.dat.radical-replace";
        ci.fail_rename_errno = EIO;
        errno = 0;
        int rrc = radical_vita::replace_rename(state, ci, "ux0:data/Save.dat", "ux0:data/save.dat");
        expect(rrc == -1 && errno == EIO,
               "case-fold regular-file restore failure returns -1 with restore errno (not 0)");
        expect(ci.files.count(ci.norm("ux0:data/save.dat.radical-replace")) == 1 &&
                   ci.files[ci.norm("ux0:data/save.dat.radical-replace")].data == "exfat-precious",
               "failed case-fold restore leaves backup recoverable on disk");
        expect((radical_vita::rename_seq(state) & 1u) == 0, "state.seq stays even after failed case-fold restore");
    }
}

namespace {
thread_local int g_fake_tid = 0;
std::atomic<int> g_get_tid_calls{0};
int fake_get_tid() {
    g_get_tid_calls.fetch_add(1, std::memory_order_relaxed);
    return g_fake_tid;
}
}  // namespace

void test_world_stop() {
    // 1. RadicalWorldStop basics: idle fast path skips get_tid(); active returns true ONLY on
    //    the collecting thread; leave clears it back to -1.
    {
        RadicalWorldStop ws = RADICAL_WORLD_STOP_INIT;
        g_get_tid_calls.store(0, std::memory_order_relaxed);
        g_fake_tid = 100;
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 0, "idle world stop returns 0");
        expect(g_get_tid_calls.load(std::memory_order_relaxed) == 0,
               "idle world stop skips get_tid() (single atomic load)");

        radical_world_stop_enter(&ws, 100);
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 1,
               "active world stop returns 1 on collecting thread");
        g_fake_tid = 200;
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 0,
               "active world stop returns 0 on non-collecting thread (native or mutator)");

        radical_world_stop_leave(&ws);
        g_fake_tid = 100;
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 0,
               "cleared world stop returns 0 on collecting thread");
    }

    // 2. Finding 2 scenario A: mutator resumed while another mutator holds state.mu mid-replace.
    //    Collector calls radical_world_stop_leave() BEFORE resuming mutators, so the resumed
    //    mutator sees world_stopped == false and waits on state.mu instead of racing step 1..2.
    {
        RadicalWorldStop ws = RADICAL_WORLD_STOP_INIT;
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/tmp.dat"] = {"v2", false};
        fs.files["ux0:data/save.dat"] = {"v1", false};

        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool step1_done = false;
        bool allow_step2 = false;

        fs.on_after_rename = [&](const char* from, const char* to) {
            if (std::strcmp(from, "ux0:data/save.dat") == 0 &&
                std::strcmp(to, "ux0:data/save.dat.radical-replace") == 0) {
                {
                    std::lock_guard<std::mutex> lk(sync_mu);
                    step1_done = true;
                }
                sync_cv.notify_all();
                std::unique_lock<std::mutex> lk(sync_mu);
                sync_cv.wait(lk, [&] { return allow_step2; });
            }
        };

        int rename_rc = -1;
        std::thread mutator1([&] {
            g_fake_tid = 201;
            rename_rc = radical_vita::replace_rename(
                state, fs, "ux0:data/tmp.dat", "ux0:data/save.dat",
                radical_world_stop_is_stopper(&ws, fake_get_tid) != 0);
        });

        {
            std::unique_lock<std::mutex> lk(sync_mu);
            sync_cv.wait(lk, [&] { return step1_done; });
        }

        // Collector enters stop (tid 100), then leaves stop BEFORE mutator 2 resumes.
        g_fake_tid = 100;
        radical_world_stop_enter(&ws, 100);
        expect(radical_world_stop_is_stopper(&ws, fake_get_tid) == 1, "collector sees stopped=true during stop");
        radical_world_stop_leave(&ws);

        std::atomic<bool> mutator2_entered{false};
        std::atomic<bool> mutator2_done{false};
        int mutator2_errno = 0;
        std::thread mutator2([&] {
            g_fake_tid = 202;
            mutator2_entered.store(true, std::memory_order_release);
            int r = radical_vita::open_create(
                state, fs, "ux0:data/save.dat",
                [&](const char* p) {
                    std::lock_guard<std::mutex> lk(fs.fs_mu);
                    if (fs.files.count(fs.norm(p))) {
                        errno = EEXIST;
                        return -1;
                    }
                    fs.files[fs.norm(p)] = {"raced-corrupt", false};
                    return 1;
                },
                radical_world_stop_is_stopper(&ws, fake_get_tid) != 0);
            mutator2_errno = (r < 0) ? errno : 0;
            mutator2_done.store(true, std::memory_order_release);
        });

        while (!mutator2_entered.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        expect(!mutator2_done.load(std::memory_order_acquire),
               "resumed mutator waits on state.mu while mutator 1 is mid-replace");

        {
            std::lock_guard<std::mutex> lk(sync_mu);
            allow_step2 = true;
        }
        sync_cv.notify_all();
        mutator1.join();
        mutator2.join();

        expect(rename_rc == 0, "mutator 1 replace_rename finishes cleanly");
        expect(mutator2_errno == EEXIST, "resumed mutator sees EEXIST after waiting on state.mu");
        expect(fs.files["ux0:data/save.dat"].data == "v2", "destination holds v2 without race");
    }

    // 3. Finding 2 scenario B: native thread calling open(O_CREAT) DURING an active world stop
    //    while a suspended mutator holds state.mu mid-replace. Native thread is NOT the stopper,
    //    so it waits on state.mu normally instead of bypassing it; meanwhile the collector's own
    //    profiler callback (same tid as stopper) takes the try_lock fallback without deadlocking.
    {
        RadicalWorldStop ws = RADICAL_WORLD_STOP_INIT;
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.files["ux0:data/tmp.dat"] = {"v2", false};
        fs.files["ux0:data/save.dat"] = {"v1", false};

        std::mutex sync_mu;
        std::condition_variable sync_cv;
        bool step1_done = false;
        bool allow_step2 = false;

        fs.on_after_rename = [&](const char* from, const char* to) {
            if (std::strcmp(from, "ux0:data/save.dat") == 0 &&
                std::strcmp(to, "ux0:data/save.dat.radical-replace") == 0) {
                {
                    std::lock_guard<std::mutex> lk(sync_mu);
                    step1_done = true;
                }
                sync_cv.notify_all();
                std::unique_lock<std::mutex> lk(sync_mu);
                sync_cv.wait(lk, [&] { return allow_step2; });
            }
        };

        int rename_rc = -1;
        std::thread mutator([&] {
            g_fake_tid = 201;
            rename_rc = radical_vita::replace_rename(state, fs, "ux0:data/tmp.dat", "ux0:data/save.dat");
        });

        {
            std::unique_lock<std::mutex> lk(sync_mu);
            sync_cv.wait(lk, [&] { return step1_done; });
        }

        // World is now stopped by collector thread 100 while mutator 201 holds state.mu.
        g_fake_tid = 100;
        radical_world_stop_enter(&ws, 100);

        // Native thread (tid 300, e.g. log/preload/audio) calls open(O_CREAT) DURING the stop.
        std::atomic<bool> native_started{false};
        std::atomic<bool> native_done{false};
        int native_errno = 0;
        std::thread native_thr([&] {
            g_fake_tid = 300;
            native_started.store(true, std::memory_order_release);
            int r = radical_vita::open_create(
                state, fs, "ux0:data/save.dat",
                [&](const char* p) {
                    std::lock_guard<std::mutex> lk(fs.fs_mu);
                    if (fs.files.count(fs.norm(p))) {
                        errno = EEXIST;
                        return -1;
                    }
                    fs.files[fs.norm(p)] = {"native-raced", false};
                    return 1;
                },
                radical_world_stop_is_stopper(&ws, fake_get_tid) != 0);
            native_errno = (r < 0) ? errno : 0;
            native_done.store(true, std::memory_order_release);
        });

        while (!native_started.load(std::memory_order_acquire)) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        expect(!native_done.load(std::memory_order_acquire),
               "native thread calling open(O_CREAT) during a stop waits on state.mu instead of bypassing it");

        // Meanwhile, the collector's own callback (tid 100) takes the try_lock fallback immediately.
        int collector_fd = radical_vita::open_create(
            state, fs, "ux0:data/gc_prof.log", [](const char*) { return 99; },
            radical_world_stop_is_stopper(&ws, fake_get_tid) != 0);
        expect(collector_fd == 99,
               "collector thread's own callback takes try_lock fallback during stop without deadlocking");

        // Collector ends stop and resumes mutator; mutator finishes replace, then native thread proceeds.
        radical_world_stop_leave(&ws);
        {
            std::lock_guard<std::mutex> lk(sync_mu);
            allow_step2 = true;
        }
        sync_cv.notify_all();
        mutator.join();
        native_thr.join();

        expect(rename_rc == 0, "suspended mutator completes replace_rename after stop");
        expect(native_errno == EEXIST, "native thread sees EEXIST after mutator finishes replace_rename");
        expect(fs.files["ux0:data/save.dat"].data == "v2",
               "native thread did not clobber destination during stop");
    }
}

void test_mem_arena() {
    // Rounding and overflow checks.
    expect(radical_arena_round_pages(0) == 0, "round_pages(0) == 0");
    expect(radical_arena_round_pages(1) == 4096, "round_pages(1) == 4096");
    expect(radical_arena_round_pages(4096) == 4096, "round_pages(4096) == 4096");
    expect(radical_arena_round_pages(4097) == 8192, "round_pages(4097) == 8192");
    const size_t max_sz = std::numeric_limits<size_t>::max();
    expect(radical_arena_round_pages(max_sz) == 0, "round_pages(SIZE_MAX) overflows to 0");
    expect(radical_arena_round_pages(max_sz - 4094) == 0, "round_pages(SIZE_MAX - 4094) overflows to 0");
    expect(radical_arena_round_pages(max_sz - 4095) == max_sz - 4095,
           "round_pages(SIZE_MAX - 4095) is exact max page-aligned size");

    struct FakeBlockAlloc {
        std::vector<size_t> requests;
        size_t max_block = SIZE_MAX;
        std::vector<std::vector<char>> backing;

        static void* alloc(size_t sz, void* ctx) {
            auto* self = static_cast<FakeBlockAlloc*>(ctx);
            self->requests.push_back(sz);
            if (sz > self->max_block) return nullptr;
            self->backing.emplace_back(sz, '\0');
            return self->backing.back().data();
        }
    };

    RadicalMemArena arena = {nullptr, nullptr};
    FakeBlockAlloc ba;
    size_t rounded = 999;

    // Zero and overflow must return NULL without calling the block allocator.
    expect(radical_arena_alloc(&arena, 0, FakeBlockAlloc::alloc, &ba, &rounded) == nullptr, "alloc(0) returns NULL");
    expect(radical_arena_alloc(&arena, max_sz, FakeBlockAlloc::alloc, &ba, &rounded) == nullptr,
           "alloc(SIZE_MAX) returns NULL");
    expect(ba.requests.empty(), "invalid sizes do not call block allocator");

    // Small requests carve from a single 4 MiB chunk.
    void* p1 = radical_arena_alloc(&arena, 100, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(p1 != nullptr && rounded == 4096, "first small alloc rounds to 4096");
    expect(ba.requests.size() == 1 && ba.requests[0] == RADICAL_ARENA_CHUNK, "carves from 4 MiB chunk");
    void* p2 = radical_arena_alloc(&arena, 8000, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(p2 == static_cast<char*>(p1) + 4096 && rounded == 8192, "second small alloc carves contiguously");
    expect(ba.requests.size() == 1, "second small alloc does not allocate a new chunk");

    // Large request (>= 4 MiB) gets its own block without discarding the current chunk's tail.
    void* big = radical_arena_alloc(&arena, RADICAL_ARENA_CHUNK + 1, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(big != nullptr && rounded == RADICAL_ARENA_CHUNK + 4096, "large alloc rounds up and gets own block");
    expect(ba.requests.size() == 2 && ba.requests[1] == RADICAL_ARENA_CHUNK + 4096, "large alloc requested exact size");

    // Consume most of the 4 MiB chunk so only 16 KiB remains, then simulate 4 MiB OOM while 64 KiB still fits.
    void* fill = radical_arena_alloc(&arena, RADICAL_ARENA_CHUNK - 4096 - 8192 - 16384, FakeBlockAlloc::alloc, &ba,
                                     &rounded);
    expect(fill != nullptr && ba.requests.size() == 2, "tail still usable after large alloc");
    ba.max_block = 128 * 1024;
    void* fb = radical_arena_alloc(&arena, 64 * 1024, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(fb != nullptr && rounded == 64 * 1024, "falls back to exact requested size when 4 MiB chunk fails");
    expect(ba.requests.size() == 4 && ba.requests[2] == RADICAL_ARENA_CHUNK && ba.requests[3] == 64 * 1024,
           "tried 4 MiB chunk then fell back to 64 KiB");
    // Remaining 16 KiB tail in the original chunk is still intact and usable without allocating.
    void* tail = radical_arena_alloc(&arena, 16 * 1024, FakeBlockAlloc::alloc, &ba, &rounded);
    expect(tail != nullptr && ba.requests.size() == 4, "fallback preserves remaining tail of current chunk");

    // Finding 8: guard the no-block case (null next/end or inverted end < next) so pointer
    // subtraction never runs on null or invalid ranges.
    {
        char dummy[8192] = {};
        FakeBlockAlloc ba2;
        RadicalMemArena null_next = {nullptr, dummy + sizeof(dummy)};
        size_t r2 = 0;
        void* q1 = radical_arena_alloc(&null_next, 4096, FakeBlockAlloc::alloc, &ba2, &r2);
        expect(q1 != nullptr && r2 == 4096 && ba2.requests.size() == 1,
               "arena with null next allocates a fresh block instead of subtracting from NULL");

        RadicalMemArena inverted = {dummy + sizeof(dummy), dummy + 4096};
        void* q2 = radical_arena_alloc(&inverted, 4096, FakeBlockAlloc::alloc, &ba2, &r2);
        expect(q2 != nullptr && q2 != dummy + sizeof(dummy) && ba2.requests.size() == 2,
               "arena with end < next allocates a fresh block instead of wrapping unsigned diff");
    }
}

void test_posix_memalign() {
    int alloc_calls = 0;
    bool fail_alloc = false;
    auto fake_alloc = [&](size_t align, size_t sz) -> void* {
        alloc_calls++;
        if (fail_alloc) return nullptr;
        expect(sz >= 1, "alloc_aligned receives non-zero size");
        // Return a fake aligned non-null address (not dereferenced).
        return reinterpret_cast<void*>(align * 16);
    };

    void* const sentinel = reinterpret_cast<void*>(uintptr_t(0xDEADBEEF));
    const size_t bad_aligns[] = {0, 1, 2, 3, 5, 6, 7, sizeof(void*) - 1, sizeof(void*) + 1, 12, 24, 4095, 4097};
    for (size_t a : bad_aligns) {
        if (a == sizeof(void*)) continue;
        void* out = sentinel;
        int rc = radical_vita::posix_memalign_with(&out, a, 64, fake_alloc);
        expect(rc == EINVAL, "invalid alignment returns EINVAL");
        expect(out == sentinel, "invalid alignment leaves *out untouched");
    }
    expect(radical_vita::posix_memalign_with(nullptr, sizeof(void*), 64, fake_alloc) == EINVAL,
           "null out pointer returns EINVAL");
    expect(alloc_calls == 0, "invalid calls never invoke allocator");

    // Valid alignments succeed.
    const size_t good_aligns[] = {sizeof(void*), 16, 64, 4096};
    for (size_t a : good_aligns) {
        void* out = sentinel;
        int rc = radical_vita::posix_memalign_with(&out, a, 0, fake_alloc);
        expect(rc == 0 && out != sentinel && (reinterpret_cast<uintptr_t>(out) % a) == 0,
               "valid alignment succeeds and returns aligned pointer");
    }

    // Allocation failure returns ENOMEM and leaves *out untouched.
    fail_alloc = true;
    void* out = sentinel;
    int rc = radical_vita::posix_memalign_with(&out, 64, 128, fake_alloc);
    expect(rc == ENOMEM && out == sentinel, "OOM returns ENOMEM and leaves *out untouched");
}

}  // namespace

int main() {
    // What Path.GetFullPath makes of a device path (persistentDataPath and the game's own names), and what is meant.
    check("app0:/ux0:data/radical/T2D/Terminator_SaveSettings.dat", "ux0:data/radical/T2D/Terminator_SaveSettings.dat");
    check("app0:/ux0:data/radical/Terminator 2D_ NO FATE/x.dat", "ux0:data/radical/Terminator 2D_ NO FATE/x.dat");
    check("app0:/ux0:radical-data/t2d/Data/StreamingAssets/a", "ux0:radical-data/t2d/Data/StreamingAssets/a");
    check("app0:/app0:/il2cpp_data/Metadata/global-metadata.dat", "app0:/il2cpp_data/Metadata/global-metadata.dat");
    check("app0://savedata0:/a", "savedata0:/a");
    check("/ux0:data/x", "ux0:data/x");
    check("ux0:data/app0:/x", "app0:/x");  // the last device wins, as the last "/" root does in POSIX
    // Paths with one device, or none, are unchanged.
    check("ux0:data/radical/x", "ux0:data/radical/x");
    check("app0:/eboot.bin", "app0:/eboot.bin");
    check("app0:", "app0:");
    check("ux0:", "ux0:");
    check("relative/file.txt", "relative/file.txt");
    check("", "");
    // A colon that isn't after a device name is part of a file name.
    check("ux0:data/a:b", "ux0:data/a:b");
    check("ux0:data/Save:1/x", "ux0:data/Save:1/x");
    check("ux0:data/1ux0:y", "ux0:data/1ux0:y");
    check("ux0:data/ux:y", "ux0:data/ux:y");
    if (radical_vita::device_path(nullptr) != nullptr) {
        std::printf("FAIL device_path(nullptr) isn't null\n");
        failures++;
    }

    test_file_replace();
    test_world_stop();
    test_mem_arena();
    test_posix_memalign();

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("device_path: all checks passed\n");
    return 0;
}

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

// In-memory filesystem for FileReplace.h tests, with call counters and fault/race hooks.
struct FakeFs {
    std::mutex fs_mu;
    std::unordered_map<std::string, FakeEntry> files;
    int exists_calls = 0;
    int rename_calls = 0;
    int remove_calls = 0;
    bool case_insensitive = false;
    std::string stat_err_path;
    int stat_err_no = 0;
    std::string fail_rename_from;
    int fail_rename_errno = EIO;
    std::function<void(const char*, const char*)> on_after_rename;

    void reset_counts() {
        std::lock_guard<std::mutex> lk(fs_mu);
        exists_calls = rename_calls = remove_calls = 0;
    }

    std::string norm(const char* p) const {
        if (!p) return {};
        // Normalize device root ("ux0:/" == "ux0:"), repeated '/', '.', and '..'.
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
        auto fold = [&](char c) -> char {
            return (case_insensitive && c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c;
        };
        if (colon && colon > s) {
            for (const char* q = s; q <= colon; q++) prefix.push_back(fold(*q));
            s = colon + 1;
            rooted = true;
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
            size_t len = size_t(s - start);
            if (len == 1 && start[0] == '.') continue;
            if (len == 2 && start[0] == '.' && start[1] == '.') {
                if (!parts.empty() && parts.back() != "..") parts.pop_back();
                else if (!rooted) parts.emplace_back("..");
                continue;
            }
            std::string comp;
            for (size_t i = 0; i < len; i++) comp.push_back(fold(start[i]));
            parts.push_back(std::move(comp));
        }
        std::string out = prefix;
        for (size_t i = 0; i < parts.size(); i++) {
            if (i > 0) out.push_back('/');
            out += parts[i];
        }
        return out;
    }

    bool exists(const char* path, bool* is_dir) {
        std::lock_guard<std::mutex> lk(fs_mu);
        exists_calls++;
        if (!stat_err_path.empty() && stat_err_path == path) {
            errno = stat_err_no;
            return false;
        }
        auto it = files.find(norm(path));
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
            if (!fail_rename_from.empty() && fail_rename_from == from) {
                errno = fail_rename_errno;
                return -1;
            }
            const std::string kfrom = norm(from);
            const std::string kto = norm(to);
            auto it = files.find(kfrom);
            if (it == files.end()) {
                errno = ENOENT;
                return -1;
            }
            if (files.find(kto) != files.end()) {
                errno = EEXIST;
                return -1;
            }
            FakeEntry e = std::move(it->second);
            files.erase(it);
            files.emplace(kto, std::move(e));
            cb = on_after_rename;
        }
        if (cb) cb(from, to);
        return 0;
    }

    int remove_raw(const char* path) {
        std::lock_guard<std::mutex> lk(fs_mu);
        remove_calls++;
        auto it = files.find(norm(path));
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
            auto it = files.find(norm(path));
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

    // 3. Stale backup when destination already exists: recover_replaced must not clobber destination.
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

    // 8. Finding 3: rename of two spellings resolving to the same entry on case-insensitive exFAT
    //    (e.g. Save.dat vs save.dat, or with ./.. and leading slash after device) must succeed without moving.
    {
        radical_vita::FileReplaceState state;
        FakeFs fs;
        fs.case_insensitive = true;
        fs.files[fs.norm("ux0:data/Save.dat")] = {"exfat-save", false};
        expect(radical_vita::replace_rename(state, fs, "ux0:data/Save.dat", "ux0:data/save.dat") == 0,
               "case-insensitive same-entry rename(Save.dat, save.dat) succeeds");
        expect(fs.rename_calls == 0, "case-insensitive same-entry rename performs no underlying rename");
        expect(fs.files[fs.norm("ux0:data/Save.dat")].data == "exfat-save", "file preserved after case-variant rename");
        expect(radical_vita::replace_rename(state, fs, "ux0:/data/./sub/../Save.dat", "ux0:data//save.dat") == 0,
               "normalised case-variant same-entry rename succeeds");
        expect(fs.rename_calls == 0, "normalised same-entry rename performs no underlying rename");

        // On a case-sensitive FS (e.g. Vita3K on Linux) where destination does not exist, a case-changing
        // rename still executes the underlying rename.
        FakeFs cs_fs;
        cs_fs.case_insensitive = false;
        cs_fs.files["ux0:data/Save.dat"] = {"cs-save", false};
        expect(radical_vita::replace_rename(state, cs_fs, "ux0:data/Save.dat", "ux0:data/save.dat") == 0,
               "case-sensitive case-change rename succeeds");
        expect(cs_fs.rename_calls == 1 && cs_fs.files.count("ux0:data/save.dat") == 1 &&
                   cs_fs.files["ux0:data/save.dat"].data == "cs-save",
               "case-sensitive case-change renames entry to new case");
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
    test_mem_arena();
    test_posix_memalign();

    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("device_path: all checks passed\n");
    return 0;
}

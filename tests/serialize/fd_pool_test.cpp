// FdPool (runtime/serialize/fd_pool.h) and PooledFileSystem (pooled_fs.h): the loader's files keep at most `cap`
// descriptors open, the least recently read idle one closing first; one a read is using never closes; a read waits
// when every descriptor is in use instead of going past the cap; an open that fails with EMFILE gives back an idle
// descriptor and tries again, and the pool stays below that count; descriptors held elsewhere come out of the
// budget; one closed file read from several threads at once opens once.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "serialize/fd_pool.h"
#include "test_assert.h"
#include "serialize/pooled_fs.h"
#include "test_runner.h"

using radical::serialize::FdPool;

namespace {

int g_passed = 0, g_failed = 0;

void expect(bool ok, const char* what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what);
    }
}

constexpr int kMissing = -2;
constexpr int kTooMany = -24;

// A fake file system: descriptors numbered from 100, the open ones in a set, the opens per path counted, and a
// process limit past which an open fails with kTooMany (the pool's descriptors and `outside` ones count).
struct Fake {
    std::mutex m;
    int next = 100;
    std::set<int> open;
    size_t outside = 0;
    size_t limit = 0;  // 0: none
    size_t most = 0;   // most open at once, the pool's and outside ones
    std::map<std::string, int> opens;
    std::set<std::string> missing;
    std::chrono::milliseconds delay{0};

    FdPool pool(size_t cap) {
        return FdPool(
            cap,
            [this](const std::string& p, bool) {
                if (delay.count()) std::this_thread::sleep_for(delay);
                std::lock_guard<std::mutex> lk(m);
                if (missing.count(p)) return kMissing;
                if (limit && open.size() + outside >= limit) return kTooMany;
                opens[p]++;
                open.insert(next);
                most = std::max(most, open.size() + outside);
                return next++;
            },
            [this](int fd) {
                std::lock_guard<std::mutex> lk(m);
                open.erase(fd);
            },
            kTooMany);
    }
    size_t count() {
        std::lock_guard<std::mutex> lk(m);
        return open.size();
    }
};

void read_once(FdPool& pool, FdPool::Slot* s) {
    int fd = pool.acquire(s);
    if (fd >= 0) pool.release(s);
}

FdPool::Slot* add_open(FdPool& pool, const char* path) {
    FdPool::Slot* s = pool.add(path);
    read_once(pool, s);
    return s;
}

void cap_and_lru() {
    Fake fs;
    FdPool pool = fs.pool(2);
    FdPool::Slot* a = add_open(pool, "a");
    FdPool::Slot* b = add_open(pool, "b");
    expect(fs.count() == 2 && pool.open_count() == 2, "two files under a cap of two stay open");
    FdPool::Slot* c = add_open(pool, "c");
    expect(fs.count() == 2 && pool.open_count() == 2, "a third file closes one");
    expect(a->fd < 0 && b->fd >= 0 && c->fd >= 0, "the least recently used one (a) is the one closed");
    read_once(pool, b);  // b is now newer than c
    read_once(pool, a);  // a reopens, c (the least recent) closes
    expect(fs.opens["a"] == 2 && a->fd >= 0 && c->fd < 0 && b->fd >= 0, "a read reopens and closes the LRU");
    FdPool::Stats st = pool.stats();
    expect(st.reopens == 1 && st.opens == 3 && st.evictions == 2, "first opens, reopens and evictions counted apart");
    auto top = pool.opens_by_file(4);
    expect(top.size() == 1 && top[0].first == "a" && top[0].second == 2, "the reopened file is reported");
    pool.remove(b);
    expect(fs.count() == 1 && pool.open_count() == 1, "remove closes the descriptor");
    pool.remove(a);
    pool.remove(c);
    expect(fs.count() == 0 && pool.open_count() == 0, "all closed once removed");
}

void busy_waits() {
    Fake fs;
    FdPool pool = fs.pool(1);
    FdPool::Slot* a = add_open(pool, "a");
    FdPool::Slot* b = add_open(pool, "b");  // closes a
    int fb = pool.acquire(b);               // b in use
    std::atomic<int> fa{-100};
    std::thread t([&] { fa = pool.acquire(a); });
    // Until the thread is waiting in acquire() (the pool counts it), not a fixed sleep: under load the thread may not
    // have reached acquire() in 50 ms, and then it never waits at all.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (pool.stats().waits < 1 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    expect(fa == -100 && pool.open_count() == 1 && fs.open.count(fb) && pool.stats().waits >= 1,
           "a read waits while the only descriptor is in use");
    pool.release(b);
    t.join();
    expect(fa >= 0 && b->fd < 0 && pool.open_count() == 1, "it opens once the descriptor is released, within the cap");
    expect(pool.stats().waits >= 1 && pool.stats().peak == 1, "the wait counted, the cap never passed");
    pool.release(a);
    fs.missing.insert("b");
    int bad = pool.acquire(b);
    expect(bad == kMissing && b->fd < 0 && b->busy == 0, "an open's error comes back, nothing held");
    expect(pool.open_count() == fs.count(), "a failed open leaves no place reserved");
}

void emfile_recovers() {
    Fake fs;
    fs.limit = 4;
    FdPool pool = fs.pool(8);  // the cap is above what the process really has
    std::vector<FdPool::Slot*> s;
    for (int i = 0; i < 6; i++) s.push_back(add_open(pool, ("f" + std::to_string(i)).c_str()));
    for (FdPool::Slot* x : s) expect(x->opens == 1, "every file opened despite the limit");
    FdPool::Stats st = pool.stats();
    expect(st.emfile >= 1 && fs.most <= 4, "EMFILE was met and retried, never past the real limit");
    expect(st.ceiling >= 1 && st.ceiling <= 4, "the pool keeps below what it held at EMFILE");
    const uint64_t emfile = st.emfile;
    for (int round = 0; round < 3; round++)
        for (FdPool::Slot* x : s) read_once(pool, x);
    expect(pool.stats().emfile - emfile <= 2, "after learning the ceiling, reopens rarely meet EMFILE again");
    // Someone else takes every descriptor: the pool gives all of its idle ones and the read fails (bounded).
    fs.outside = 4;
    for (FdPool::Slot* x : s)
        if (x->fd >= 0) {
            pool.remove(x);
            x = nullptr;
        }
    FdPool::Slot* lone = pool.add("lone");
    const uint64_t emfile_before = pool.stats().emfile;
    const auto t0 = std::chrono::steady_clock::now();
    int fd = pool.acquire(lone);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    expect(fd == kTooMany && lone->busy == 0 && pool.open_count() == 0, "no descriptor anywhere: the error comes back");
    // Bounded by count (FdPool's kMaxEmfileAttempts, 64), not by wall time: each retry waits up to 50 ms on a timed
    // condition variable, ~3 s in all, which a loaded machine (parallel ctest, idle priority) can stretch a lot.
    const uint64_t retries = pool.stats().emfile - emfile_before;
    expect(retries >= 1 && retries <= 64, "and the retries are bounded");
    expect(ms < 120000, "and they end (a hang guard, not a timing check)");
}

void external_and_shed() {
    Fake fs;
    FdPool pool = fs.pool(3);
    FdPool::Slot* a = add_open(pool, "a");
    FdPool::Slot* b = add_open(pool, "b");
    FdPool::Slot* c = add_open(pool, "c");
    pool.external_opened();
    expect(pool.open_count() == 2 && a->fd < 0, "a descriptor held elsewhere closes the pool's least recent");
    pool.external_opened();
    expect(pool.open_count() == 1 && b->fd < 0 && c->fd >= 0, "and another");
    read_once(pool, a);
    expect(pool.open_count() == 1 && a->fd >= 0 && c->fd < 0, "the pool stays within what is left");
    pool.external_closed();
    read_once(pool, b);
    expect(pool.open_count() == 2, "a descriptor given back is the pool's again");
    expect(pool.shed() && pool.open_count() == 1, "shed() closes an idle descriptor");
    expect(pool.stats().ceiling == 1, "and the pool keeps to what it has left");
    int fa = pool.acquire(a);
    expect(fa >= 0 && pool.open_count() == 1, "a read within that");
    expect(!pool.shed() && a->fd == fa, "shed() never closes one in use");
    pool.release(a);
    pool.external_closed();
    expect(pool.stats().ceiling == 0, "a descriptor given back lifts it");
}

void threads_open_once() {
    Fake fs;
    FdPool pool = fs.pool(1);
    FdPool::Slot* a = add_open(pool, "a");
    add_open(pool, "b");  // closes a
    fs.delay = std::chrono::milliseconds(50);
    std::atomic<int> ok{0};
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; i++)
        ts.emplace_back([&] {
            int fd = pool.acquire(a);
            if (fd >= 0) {
                ok++;
                pool.release(a);
            }
        });
    for (auto& t : ts) t.join();
    expect(ok == 4 && fs.opens["a"] == 2, "four reads of a closed file from four threads open it once");
}

void threads_many_files() {
    Fake fs;
    fs.limit = 6;
    FdPool pool = fs.pool(4);
    std::vector<FdPool::Slot*> s;
    for (int i = 0; i < 12; i++) s.push_back(pool.add("m" + std::to_string(i)));
    std::atomic<int> bad{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 6; t++)
        ts.emplace_back([&, t] {
            for (int i = 0; i < 300; i++) {
                FdPool::Slot* x = s[size_t((i * 7 + t * 5) % 12)];
                int fd = pool.acquire(x);
                if (fd < 0) {
                    bad++;
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(fs.m);
                    if (!fs.open.count(fd)) bad++;
                }
                pool.release(x);
            }
        });
    for (auto& t : ts) t.join();
    expect(bad == 0, "six threads over twelve files: every read gets a live descriptor");
    expect(pool.stats().peak <= 4 && fs.most <= 4, "never past the cap");
}

// The file system over real files, with a fake process limit (RADICAL_IO_FD_LIMIT's path).
void pooled_file_system() {
    namespace fsys = std::filesystem;
    radical::test::TempDir tmp("radical_fd_pool_test_");
    const fsys::path dir = tmp.path();
    std::vector<std::string> paths;
    for (int i = 0; i < 10; i++) {
        std::string p = (dir / ("f" + std::to_string(i))).string();
        std::FILE* f = std::fopen(p.c_str(), "wb");
        for (int k = 0; k < 1000; k++) std::fputc((i * 31 + k) & 0xff, f);
        std::fclose(f);
        paths.push_back(p);
    }
    std::mutex m;
    std::map<int, std::FILE*> files;
    int next = 0;
    radical::serialize::DescriptorOps ops;
    ops.open = [&](const std::string& p) {
        std::FILE* f = std::fopen(p.c_str(), "rb");
        if (!f) return kMissing;
        std::lock_guard<std::mutex> lk(m);
        files[next] = f;
        return next++;
    };
    ops.close = [&](int fd) {
        std::lock_guard<std::mutex> lk(m);
        std::fclose(files[fd]);
        files.erase(fd);
    };
    ops.size = [&](int fd) -> int64_t {
        std::lock_guard<std::mutex> lk(m);
        std::fseek(files[fd], 0, SEEK_END);
        return std::ftell(files[fd]);
    };
    ops.pread = [&](int fd, void* dst, size_t len, uint64_t off) -> int64_t {
        std::lock_guard<std::mutex> lk(m);
        std::fseek(files[fd], long(off), SEEK_SET);
        return int64_t(std::fread(dst, 1, len, files[fd]));
    };
    ops.not_found = kMissing;
    ops.too_many = kTooMany;
    {
        radical::serialize::PooledFileSystem pfs(6, 3, ops);  // the cap is above the fake limit
        std::vector<std::unique_ptr<radical::serialize::IFile>> open;
        for (const std::string& p : paths) open.push_back(pfs.open(p));
        bool all = true;
        for (auto& f : open) all = all && f && f->size() == 1000;
        expect(all, "ten files open under a fake limit of three");
        expect(pfs.open((dir / "missing").string()) == nullptr, "a missing file is null");
        bool same = true;
        for (int round = 0; round < 3; round++)
            for (int i = 0; i < 10; i++) {
                uint8_t b[4];
                same = same && open[size_t(i)]->read(500, b, 4) && b[0] == uint8_t((i * 31 + 500) & 0xff) &&
                       b[3] == uint8_t((i * 31 + 503) & 0xff);
            }
        expect(same, "every read returns its file's bytes");
        {
            std::lock_guard<std::mutex> lk(m);
            expect(files.size() <= 3, "never more open than the limit");
        }
        const FdPool::Stats st = pfs.pool().stats();
        expect(st.emfile >= 1 && st.reopens >= 20, "the fake limit was met, and files reopened");
        pfs.log_stats("the test");
        open.clear();
        std::lock_guard<std::mutex> lk(m);
        expect(files.empty(), "every descriptor closed with its files");
    }
}

// PC default_file_system() pools descriptors so opening >512 files simultaneously never hits Windows MSVCRT EMFILE.
void default_fs_many_open_files() {
    namespace fsys = std::filesystem;
    constexpr int kNumFiles = 600;
    constexpr size_t kFileSize = 64;
    radical::test::TempDir tmp("radical_default_fs_many_");
    const fsys::path dir = tmp.path();

    std::vector<std::string> paths;
    paths.reserve(kNumFiles);
    for (int i = 0; i < kNumFiles; ++i) {
        std::string p = (dir / ("b_" + std::to_string(i) + ".bundle")).string();
        std::FILE* f = std::fopen(p.c_str(), "wb");
        if (!f) {
            expect(false, "created temp file for default_fs_many_open_files");
            return;
        }
        uint8_t buf[kFileSize];
        for (size_t k = 0; k < kFileSize; ++k) buf[k] = static_cast<uint8_t>((i * 73 + int(k) * 19 + 5) & 0xFF);
        std::fwrite(buf, 1, kFileSize, f);
        std::fclose(f);
        paths.push_back(std::move(p));
    }

    radical::serialize::IFileSystem& dfs = radical::serialize::default_file_system();
    radical::serialize::PooledFileSystem* pfs = radical::serialize::pooled_file_system();
    expect(pfs != nullptr, "default_file_system() initializes PooledFileSystem on PC");

    std::vector<std::unique_ptr<radical::serialize::IFile>> open_files;
    open_files.reserve(kNumFiles);
    bool all_opened = true;
    for (int i = 0; i < kNumFiles; ++i) {
        auto f = dfs.open(paths[size_t(i)]);
        if (!f || f->size() != kFileSize) {
            all_opened = false;
            break;
        }
        open_files.push_back(std::move(f));
    }
    expect(all_opened && open_files.size() == size_t(kNumFiles),
           "600 simultaneous default_file_system() opens succeed past Windows 512-fd limit");
    if (pfs) {
        expect(pfs->pool().open_count() <= pfs->pool().cap(),
               "default_file_system() keeps live descriptors within pool cap");
    }

    // Read back early (evicted & transparently reopened) and late files while all 600 handles stay alive.
    bool all_bytes_ok = true;
    const int order[] = {0, 1, 2, 100, 255, 256, 400, 599, 0, 50, 512, 598};
    for (int idx : order) {
        uint8_t got[kFileSize] = {};
        if (!open_files[size_t(idx)]->read(0, got, kFileSize)) {
            all_bytes_ok = false;
            break;
        }
        for (size_t k = 0; k < kFileSize; ++k) {
            const uint8_t want = static_cast<uint8_t>((idx * 73 + int(k) * 19 + 5) & 0xFF);
            if (got[k] != want) {
                all_bytes_ok = false;
                break;
            }
        }
        if (!all_bytes_ok) break;
    }
    expect(all_bytes_ok, "early (evicted & reopened) and late files return exact bytes");
    if (pfs && pfs->pool().cap() < size_t(kNumFiles)) {
        const FdPool::Stats st = pfs->pool().stats();
        expect(st.evictions > 0 && st.reopens > 0, "default_file_system() evicted and reopened descriptors");
    }

    open_files.clear();
    if (pfs) {
        expect(pfs->pool().open_count() == 0, "closing all 600 handles releases every pooled descriptor");
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::pair<const char*, void (*)()> tests[] = {
        {"cap_and_lru", cap_and_lru},         {"busy_waits", busy_waits},
        {"emfile_recovers", emfile_recovers}, {"external_and_shed", external_and_shed},
        {"threads_open_once", threads_open_once}, {"threads_many_files", threads_many_files},
        {"pooled_file_system", pooled_file_system},
        {"default_fs_many_open_files", default_fs_many_open_files},
    };
    for (const auto& t : tests) {
        std::printf("%s\n", t.first);
        t.second();
    }
    std::printf("fd_pool: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

// FdPool (runtime/serialize/fd_pool.h): the loader's files keep at most `cap` descriptors open, the least recently
// read idle one closing first; one a read is using never closes; an open's error comes back; one closed file read
// from two threads at once opens once.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "serialize/fd_pool.h"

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

// A fake file system: descriptors numbered from 100, the open ones in a set, and the opens per path counted.
struct Fake {
    std::mutex m;
    int next = 100;
    std::set<int> open;
    std::map<std::string, int> opens;
    std::set<std::string> missing;
    std::chrono::milliseconds delay{0};

    FdPool pool(size_t cap) {
        return FdPool(
            cap,
            [this](const std::string& p) {
                if (delay.count()) std::this_thread::sleep_for(delay);
                std::lock_guard<std::mutex> lk(m);
                if (missing.count(p)) return -2;
                opens[p]++;
                open.insert(next);
                return next++;
            },
            [this](int fd) {
                std::lock_guard<std::mutex> lk(m);
                open.erase(fd);
            });
    }
    int first_open(const std::string& p) {
        std::lock_guard<std::mutex> lk(m);
        opens[p]++;
        open.insert(next);
        return next++;
    }
};

void read_once(FdPool& pool, FdPool::Slot* s) {
    int fd = pool.acquire(s);
    if (fd >= 0) pool.release(s);
}

}  // namespace

int main() {
    {
        Fake fs;
        FdPool pool = fs.pool(2);
        FdPool::Slot* a = pool.add("a", fs.first_open("a"));
        FdPool::Slot* b = pool.add("b", fs.first_open("b"));
        expect(fs.open.size() == 2 && pool.open_count() == 2, "two files under a cap of two stay open");
        FdPool::Slot* c = pool.add("c", fs.first_open("c"));
        expect(fs.open.size() == 2 && pool.open_count() == 2, "a third file closes one");
        expect(a->fd < 0 && b->fd >= 0 && c->fd >= 0, "the least recently used one (a) is the one closed");
        read_once(pool, b);  // b is now newer than c
        read_once(pool, a);  // a reopens, c (the least recent) closes
        expect(fs.opens["a"] == 2 && a->fd >= 0 && c->fd < 0 && b->fd >= 0, "a read reopens and closes the LRU");
        expect(pool.reopens() == 1, "one reopen counted");
        expect(fs.open.size() == 2, "never more than the cap while nothing is in use");
        pool.remove(b);
        expect(fs.open.size() == 1 && pool.open_count() == 1, "remove closes the descriptor");
        pool.remove(a);
        pool.remove(c);
        expect(fs.open.empty() && pool.open_count() == 0, "all closed once removed");
    }
    {
        Fake fs;
        FdPool pool = fs.pool(1);
        FdPool::Slot* a = pool.add("a", fs.first_open("a"));
        FdPool::Slot* b = pool.add("b", fs.first_open("b"));  // closes a
        int fb = pool.acquire(b);                              // b in use
        int fa = pool.acquire(a);                              // over the cap: b can't close under its read
        expect(fb >= 0 && fa >= 0 && fs.open.count(fb) && fs.open.count(fa), "a descriptor in use is never closed");
        expect(pool.open_count() == 2, "past the cap while every descriptor is in use");
        pool.release(b);
        pool.release(a);
        FdPool::Slot* c = pool.add("c", fs.first_open("c"));
        expect(pool.open_count() == 1 && c->fd >= 0, "back within the cap once they are idle");
        fs.missing.insert("a");
        int bad = pool.acquire(a);
        expect(bad == -2 && a->fd < 0 && a->busy == 0, "an open's error comes back, nothing held");
        expect(pool.open_count() == fs.open.size(), "a failed open leaves no place reserved");
    }
    {
        Fake fs;
        FdPool pool = fs.pool(1);
        FdPool::Slot* a = pool.add("a", fs.first_open("a"));
        pool.add("b", fs.first_open("b"));  // closes a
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
    std::printf("fd_pool: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

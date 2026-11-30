// Unit tests of the texture pack's preloader (render/texture_pack_preload.h): a page read and
// checked on the worker; damaged, missing and unreadable pages never handed out; RGBA 4444
// expanded in place; the main thread waiting for a page the worker is reading, and taking a queued
// one off the queue; the cap; a newer trigger's pages read first and replacing an older trigger's;
// cancelling under budget pressure, keeping the page being loaded; stale pages dropped; stopping
// with work queued; and a stress run of enqueues, takes and cancels against the worker.
//
// And the fixes of radical#30's review: publishing a page allocates nothing (every C++ allocation on
// the worker fails while it publishes), and an allocation that fails on the worker while a draw
// waits is a cache miss that wakes it; the cap counts heap bytes (expanded texels, and pages handed
// out until their lease goes), with a pool of buffers; a draw that claims a page whose read was
// cancelled gets that read's result; and queuing and handing out allocate nothing.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "core/sha256.h"
#include "render/texture_pack_file.h"
#include "render/texture_pack_preload.h"

using namespace radical;
using namespace radical::render::texture_pack;

// Every C++ allocation goes through here, so a test can make them fail: on one thread (the
// worker's id, recorded by the publish hook), on this thread, or on the worker while it publishes.
namespace {
std::atomic<bool> g_fail_worker{false};
std::atomic<bool> g_fail_main{false};
std::atomic<std::thread::id> g_worker_id{};
std::thread::id g_main_id;
thread_local bool t_publishing_fails = false;
std::atomic<int> g_failed_news{0};

bool should_fail() {
    if (t_publishing_fails) return true;
    if (g_fail_worker.load() && std::this_thread::get_id() == g_worker_id.load()) return true;
    if (g_fail_main.load() && std::this_thread::get_id() == g_main_id) return true;
    return false;
}
}  // namespace

// GCC sees free() on what a (replaced) operator new returned; both are malloc/free here.
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
void* operator new(std::size_t n) {
    if (should_fail()) {
        g_failed_news++;
        throw std::bad_alloc();
    }
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    (ok ? g_passed : g_failed)++;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

// Polls until f() or 5 s pass.
bool eventually(const std::function<bool()>& f) {
    for (int i = 0; i < 500; i++) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return f();
}

std::vector<uint8_t> page_bytes(int i, size_t n) {
    std::vector<uint8_t> b(n);
    for (size_t k = 0; k < n; k++) b[k] = uint8_t(k * 31 + size_t(i) * 7 + (k >> 8));
    return b;
}

std::vector<uint8_t> taken(const Prepared& p) { return std::vector<uint8_t>(p.data(), p.data() + p.size()); }

// The publish hook: records the worker's id, and with `g_fail_publish` every allocation on the
// worker fails while it publishes.
std::atomic<bool> g_fail_publish{false};
void publish_hook(bool before) {
    g_worker_id = std::this_thread::get_id();
    t_publishing_fails = before && g_fail_publish.load();
}

#ifdef _WIN32
std::string g_dir;
constexpr int kPages = 48;

void write_page(const std::string& name, const std::vector<uint8_t>& b) {
    std::FILE* f = std::fopen((g_dir + "\\" + name).c_str(), "wb");
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
}

// The pack's pages as the preloader reads them: page i is p<i>.bin, n bytes.
std::vector<PreloadPage> table(size_t n) {
    std::vector<PreloadPage> t(kPages);
    for (int i = 0; i < kPages; i++) {
        t[size_t(i)].file = "p" + std::to_string(i) + ".bin";
        t[size_t(i)].bytes = uint32_t(n);
        std::vector<uint8_t> b = page_bytes(i, n);
        sha256(b.data(), b.size(), t[size_t(i)].sha256);
    }
    return t;
}
#endif

}  // namespace

int main() {
    g_main_id = std::this_thread::get_id();
#ifdef _WIN32
    char tmp[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    g_dir = std::string(tmp) + "radical-preload-test-" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(g_dir.c_str(), nullptr);
    constexpr size_t kPage = 64 * 1024;
    for (int i = 0; i < kPages; i++) write_page("p" + std::to_string(i) + ".bin", page_bytes(i, kPage));
    PackFolder folder;
    std::string why;
    expect(folder.open(g_dir, why), "opens the folder");

    {
        std::vector<PreloadPage> t = table(kPage);
        t[1].sha256[0] ^= 1;          // a page whose digest doesn't match
        t[2].file = "missing.bin";    // a missing page
        t[3].bytes = uint32_t(kPage + 2);  // a page of another size
        t[5].bytes = uint32_t(9 * kPage);  // bigger than the cap
        Preloader pl(folder, t, 8 * kPage);
        expect(pl.start(), "starts the worker");
        expect(pl.enqueue(0, 0), "queues a page");
        expect(!pl.enqueue(0, 0), "doesn't queue a page twice");
        expect(eventually([&] { return pl.counters().prepared == 1; }), "the worker reads and checks it");
        Prepared out;
        expect(pl.take(0, out) == Preloader::Take::Prepared && taken(out) == page_bytes(0, kPage), "hands out its checked bytes");
        expect(pl.counters().leased == kPage && pl.counters().held == kPage, "... which stay counted while leased");
        out.reset();
        expect(pl.counters().leased == 0 && pl.counters().held == pl.counters().pooled, "and go back to the pool after");
        expect(pl.take(0, out) == Preloader::Take::Absent, "... once");
        expect(!pl.pending(0), "and nothing is pending after");

        // Damage is never handed out; the main thread reads it itself and sees why.
        expect(pl.enqueue(1, 0), "queues a page whose digest doesn't match");
        expect(pl.enqueue(2, 0), "queues a missing page");
        expect(pl.enqueue(3, 0), "queues a page of another size");
        expect(eventually([&] { return pl.counters().failed == 3; }), "the worker's three reads fail");
        expect(pl.take(1, out) == Preloader::Take::Absent && pl.take(2, out) == Preloader::Take::Absent &&
                   pl.take(3, out) == Preloader::Take::Absent,
               "none of them is handed out");
        inject_read_alloc_failures(1);
        expect(pl.enqueue(4, 0), "queues a page whose buffer can't be allocated");
        expect(eventually([&] { return pl.counters().failed == 4; }) && pl.take(4, out) == Preloader::Take::Absent,
               "no memory on the worker: not handed out (the main thread tries it)");
        expect(pl.counters().held == pl.counters().pooled, "nothing but the pool held after failures");
        expect(!pl.enqueue(5, 0), "doesn't queue a page bigger than the cap");
    }
    // RGBA 4444 expanded on the worker, in place.
    {
        const uint8_t in[4] = {0x21, 0x43, 0x0f, 0xf0};
        uint8_t out[8];
        expand_rgba4444(in, 2, out);
        const uint8_t want[8] = {17, 34, 51, 68, 255, 0, 0, 255};
        expect(std::memcmp(out, want, 8) == 0, "RGBA 4444 nibbles become n * 17");
        std::vector<uint8_t> raw = page_bytes(6, kPage), want2(kPage * 2), inplace(kPage * 2);
        expand_rgba4444(raw.data(), kPage / 2, want2.data());
        std::memcpy(inplace.data(), raw.data(), kPage);
        expand_rgba4444_in_place(inplace.data(), kPage / 2);
        expect(inplace == want2, "expanding in place gives the same texels");
        std::vector<PreloadPage> t = table(kPage);
        t[6].expand_rgba4444 = true;
        t[7].expand_rgba4444 = true;
        // The cap counts the expanded texels: 2 pages of 64 KiB files fit 4 x 64 KiB, not 4.
        Preloader pl(folder, t, 4 * kPage);
        pl.start();
        pl.enqueue(6, 0);
        Prepared got;
        expect(eventually([&] { return pl.counters().prepared == 1; }) && pl.take(6, got) == Preloader::Take::Prepared &&
                   got.size() == kPage * 2,
               "a page expanded on the worker");
        expect(taken(got) == want2, "... to the texels the main thread would make");
        expect(pl.counters().peak_held == 2 * kPage, "its one buffer, the texels' size, is what the cap counted (" +
                                                         std::to_string(pl.counters().peak_held) + " bytes)");
        std::vector<PreloadPage> big = table(kPage);
        big[8].expand_rgba4444 = true;
        Preloader small(folder, big, kPage + kPage / 2);
        small.start();
        expect(!small.enqueue(8, 0) && small.enqueue(9, 0), "a page whose expanded texels are bigger than the cap isn't queued");
    }
    // The main thread waits for a page being read, and takes a queued one off the queue.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.set_test_delay_ms(300);
        pl.start();
        pl.enqueue(7, 0);
        pl.enqueue(8, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the worker is on page 7
        Prepared out;
        double waited = 0;
        expect(pl.take(8, out) == Preloader::Take::Absent && pl.counters().taken_over == 1,
               "a queued page needed now is taken off the queue (the main thread reads it)");
        const Preloader::Take t = pl.take(7, out, &waited);
        expect(t == Preloader::Take::Waited && taken(out) == page_bytes(7, kPage) && waited > 0.05,
               "a page the worker is reading is waited for (" + std::to_string(int(waited * 1000)) + " ms)");
        expect(pl.counters().waited == 1 && !pl.pending(8), "counted, and page 8 isn't read by the worker");
    }
    // A draw that claims a page being read gets its result even when budget pressure cancelled the read.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.set_test_delay_ms(300);
        pl.start();
        pl.enqueue(10, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the worker is on page 10
        pl.cancel_all();
        Prepared out;
        expect(pl.take(10, out) == Preloader::Take::Waited && taken(out) == page_bytes(10, kPage),
               "a draw waiting for a page whose read was cancelled gets that read's bytes");
        expect(pl.counters().reclaimed == 1 && pl.counters().wasted == 0, "claimed back, not wasted");
        // Cancelled again while the draw waits: still its result.
        pl.enqueue(11, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::thread canceller([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            pl.cancel_all();  // from another thread only in this test: the draw is waiting
        });
        const Preloader::Take t = pl.take(11, out);
        canceller.join();
        expect(t == Preloader::Take::Waited && taken(out) == page_bytes(11, kPage),
               "... and when the cancel comes while the draw waits");
    }
    // The cap: at most cap bytes held at once, pages handed out included until their lease goes.
    {
        Preloader pl(folder, table(kPage), 2 * kPage);
        pl.start();
        for (int i = 12; i < 15; i++) pl.enqueue(i, 0);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "two pages fit the cap");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(pl.counters().prepared == 2 && pl.counters().held == 2 * kPage && pl.pending(14), "the third waits for room");
        Prepared out;
        pl.take(12, out);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(pl.counters().prepared == 2 && pl.counters().leased == kPage, "a page handed out holds its room until its upload is done");
        out.reset();
        expect(eventually([&] { return pl.counters().prepared == 3; }), "then the third is read");
        expect(pl.counters().pool_reuses == 1, "into the buffer that came back (the pool)");
        expect(pl.counters().peak_held <= 2 * kPage, "never more than the cap held");
    }
    // The pool: freed at budget pressure and after a while unused.
    {
        Preloader pl(folder, table(kPage), 4 * kPage);
        pl.start();
        pl.tick(10, 60, 30);
        pl.enqueue(15, 0);
        pl.enqueue(16, 0);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "two prepared");
        Prepared a, b;
        pl.take(15, a);
        pl.take(16, b);
        a.reset();
        b.reset();
        expect(pl.counters().pooled == 2 * kPage && pl.counters().held == 2 * kPage, "their buffers are pooled, and counted");
        pl.tick(40, 60, 30);
        expect(pl.counters().pooled == 2 * kPage, "kept 30 frames");
        pl.tick(41, 60, 30);
        expect(pl.counters().pooled == 0 && pl.counters().held == 0, "freed after 31");
        pl.enqueue(17, 0);
        expect(eventually([&] { return pl.counters().prepared == 3; }), "another prepared");
        pl.take(17, a);
        a.reset();
        expect(pl.counters().pooled == kPage, "pooled");
        pl.cancel_all();
        expect(pl.counters().pooled == 0 && pl.counters().held == 0 && !pl.has_work(), "budget pressure frees the pool");
    }
    // A newer trigger's pages go first, and replace pages prepared for older triggers.
    {
        Preloader pl(folder, table(kPage), 2 * kPage);
        pl.start();
        pl.enqueue(27, 1);
        pl.enqueue(28, 1);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "trigger 1's two pages fill the cap");
        pl.enqueue(29, 1);
        pl.enqueue(30, 2);
        pl.enqueue(31, 2);
        expect(eventually([&] { return pl.counters().prepared == 4; }), "trigger 2's pages are read first");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(pl.counters().replaced == 2 && !pl.pending(27) && !pl.pending(28),
               "replacing trigger 1's prepared pages, oldest first");
        expect(pl.pending(29) && pl.pending(30) && pl.pending(31) && pl.counters().prepared == 4,
               "trigger 1's queued page waits behind them (trigger 2's own pages don't replace each other)");
        Prepared out;
        expect(pl.take(30, out) == Preloader::Take::Prepared, "trigger 2's pages are handed out");
        out.reset();
        expect(pl.take(31, out) == Preloader::Take::Prepared, "...");
        out.reset();
        expect(eventually([&] { return pl.counters().prepared == 5; }) && pl.take(29, out) == Preloader::Take::Prepared,
               "then trigger 1's last page is read");
    }
    // Budget pressure keeps the page being loaded.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.start();
        pl.enqueue(32, 0);
        pl.enqueue(33, 0);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "two prepared");
        pl.cancel_all(33);
        Prepared out;
        expect(!pl.pending(32) && pl.take(33, out) == Preloader::Take::Prepared, "cancel_all keeps the page being loaded");
    }
    // Budget pressure cancels what is queued and drops what is prepared.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.start();
        pl.enqueue(34, 0);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "one prepared");
        pl.set_test_delay_ms(200);
        for (int i = 35; i < 38; i++) pl.enqueue(i, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the worker is on page 35
        pl.cancel_all();
        expect(pl.counters().cancelled == 2, "the queued pages are cancelled");
        std::vector<int> pending;
        expect(eventually([&] { pl.pending_pages(pending); return pl.counters().wasted == 2 && pending.empty(); }),
               "the prepared page and the one being read are dropped as wasted");
        Prepared out;
        pl.cancel_all();  // the buffer of the read that finished went to the pool
        expect(pl.take(35, out) == Preloader::Take::Absent && pl.counters().held == 0, "nothing is handed out or held");
    }
    // Stale pages go at a frame boundary.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.start();
        pl.tick(100, 60, 1000);
        pl.enqueue(18, 0);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "a page prepared at frame 100");
        pl.tick(160, 60, 1000);
        expect(pl.pending(18), "kept 60 frames");
        pl.tick(161, 60, 1000);
        expect(!pl.pending(18) && pl.counters().wasted == 1 && pl.counters().held == 0, "dropped after 61");
    }
    // Publishing allocates nothing: with every C++ allocation on the worker failing while it
    // publishes, the page is still published and handed out (before, inserting it into a map could
    // throw outside any handler, and that was std::terminate). And a draw waiting for a page whose
    // buffer can't be allocated on the worker is woken with a miss, its reservation released.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.set_test_publish_hook(publish_hook);
        pl.start();
        g_fail_publish = true;
        const int before = g_failed_news.load();
        pl.enqueue(19, 0);
        Prepared out;
        expect(eventually([&] { return pl.counters().prepared == 1; }) && pl.take(19, out) == Preloader::Take::Prepared &&
                   taken(out) == page_bytes(19, kPage),
               "a page published while every allocation on the worker fails is handed out");
        g_fail_publish = false;
        expect(g_failed_news.load() == before, "publishing tried no allocation");
        out.reset();
        pl.cancel_all();  // no pooled buffer: the next read allocates
        pl.set_test_delay_ms(200);
        pl.enqueue(20, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the worker is on page 20
        g_fail_worker = true;
        const auto t0 = std::chrono::steady_clock::now();
        const Preloader::Take t = pl.take(20, out);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        g_fail_worker = false;
        expect(t == Preloader::Take::Absent && ms < 2000 && g_failed_news.load() > before,
               "a draw waiting for a page whose buffer can't be allocated on the worker is woken with a miss (" +
                   std::to_string(int(ms)) + " ms)");
        expect(pl.counters().failed == 1 && pl.counters().held == 0 && !pl.pending(20), "its reservation is released");
        pl.set_test_delay_ms(0);
        expect(pl.enqueue(20, 0) && eventually([&] { return pl.counters().prepared == 2; }), "and the worker goes on");
    }
    // Queuing, the pending list and handing out allocate nothing on the main thread.
    {
        Preloader pl(folder, table(kPage), 8 * kPage);
        pl.start();
        std::vector<int> pending;
        pending.reserve(kPages + 1);
        g_fail_main = true;
        const int before = g_failed_news.load();
        bool all = true;
        for (int i = 0; i < kPages; i++) all = pl.enqueue(i, uint64_t(i % 5)) && all;
        pl.pending_pages(pending);
        g_fail_main = false;
        expect(all && pending.size() == size_t(kPages) && g_failed_news.load() == before,
               "every page queued and listed with allocation failing on the main thread");
        expect(eventually([&] { return pl.counters().prepared >= 8; }), "the worker fills the cap");
        g_fail_main = true;
        Prepared out;
        int handed = 0;
        for (int i = 0; i < kPages; i++)
            if (pl.take(i, out) != Preloader::Take::Absent) handed++;
        out.reset();
        g_fail_main = false;
        expect(handed >= 8 && g_failed_news.load() == before, "pages handed out with allocation failing (" +
                                                                    std::to_string(handed) + " of them)");
    }
    // Stopping with work queued and a page being read.
    {
        auto pl = std::make_unique<Preloader>(folder, table(kPage), 8 * kPage);
        pl->set_test_delay_ms(100);
        pl->start();
        for (int i = 20; i < 25; i++) pl->enqueue(i, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const auto t0 = std::chrono::steady_clock::now();
        pl->stop();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        expect(ms < 1000 && pl->counters().cancelled == 4 && pl->counters().held == 0,
               "stop cancels the queue, lets the read finish and joins (" + std::to_string(int(ms)) + " ms)");
        expect(!pl->enqueue(25, 0), "a stopped preloader queues nothing");
        pl.reset();
        Preloader never(folder, table(kPage), kPage);
        expect(!never.enqueue(26, 0), "an unstarted preloader queues nothing");
    }
    // Stress: random enqueues, takes, cancels and ticks against the worker; every handed-out page
    // must be its own bytes, and the books must balance.
    {
        Preloader pl(folder, table(kPage), 6 * kPage);
        pl.start();
        std::mt19937 rng(5);
        int bad = 0, handed = 0;
        Prepared held;  // a lease kept across steps, as an upload in progress
        // 3,000 steps, and on until 20 pages were handed out (the worker's reads can be slow on a
        // busy machine), for at most 20 s.
        const auto t_end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (int it = 0; it < 3000 || (handed < 20 && std::chrono::steady_clock::now() < t_end); it++) {
            const int page = 26 + int(rng() % 14);
            switch (rng() % 9) {
                case 0: case 1: case 2: pl.enqueue(page, uint64_t(it / 50)); break;
                case 3: case 4: {
                    Prepared out;
                    const Preloader::Take t = pl.take(page, out);
                    if (t != Preloader::Take::Absent) {
                        handed++;
                        if (taken(out) != page_bytes(page, kPage)) bad++;
                        if (rng() % 3 == 0) held = std::move(out);
                    }
                    break;
                }
                case 5: if (rng() % 16 == 0) pl.cancel_all(); break;
                case 6: pl.tick(uint64_t(it / 10), 5, 3); break;
                case 7: held.reset(); break;
                default: std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200)); break;
            }
        }
        held.reset();
        pl.cancel_all();
        std::vector<int> pending;
        expect(eventually([&] { pl.pending_pages(pending); return pending.empty(); }), "the stress run settles");
        pl.cancel_all();  // a read that finished after the first cancel went to the pool
        const Preloader::Counters c = pl.counters();
        expect(bad == 0 && handed > 0, "stress: " + std::to_string(handed) + " pages handed out, every one its own bytes");
        expect(c.held == 0 && c.leased == 0 && c.pooled == 0 && c.peak_held <= 6 * kPage,
               "stress: nothing held at the end, the cap kept (peak " + std::to_string(c.peak_held) + ")");
        expect(c.queued == c.taken + c.wasted + c.failed + c.cancelled + c.taken_over && c.prepared >= c.taken && c.failed == 0,
               "stress: every queued page was prepared, taken over or cancelled (" + std::to_string(c.queued) + " queued, " +
                   std::to_string(c.prepared) + " prepared, " + std::to_string(c.taken) + " taken, " +
                   std::to_string(c.taken_over) + " taken over, " + std::to_string(c.cancelled) + " cancelled, " +
                   std::to_string(c.wasted) + " wasted, " + std::to_string(c.pool_reuses) + " pool reuses)");
    }
    folder.close();
    for (int i = 0; i < kPages; i++) DeleteFileA((g_dir + "\\p" + std::to_string(i) + ".bin").c_str());
    RemoveDirectoryA(g_dir.c_str());
#endif
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

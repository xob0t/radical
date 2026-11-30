// Unit tests of the texture pack's preloader (render/texture_pack_preload.h): a page read and
// checked on the worker; damaged, missing and unreadable pages never handed out; RGBA 4444
// expanded; the main thread waiting for a page the worker is reading, and taking a queued one off
// the queue; the cap; a newer trigger's pages read first and replacing an older trigger's;
// cancelling under budget pressure, keeping the page being loaded; stale pages dropped; stopping
// with work queued; and a stress run of enqueues, takes and cancels against the worker.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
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

#ifdef _WIN32
std::string g_dir;

void write_page(const std::string& name, const std::vector<uint8_t>& b) {
    std::FILE* f = std::fopen((g_dir + "\\" + name).c_str(), "wb");
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
}

PreloadJob job(int i, size_t n, bool damage = false, uint64_t serial = 0) {
    PreloadJob j;
    j.page = i;
    j.serial = serial;
    j.file = "p" + std::to_string(i) + ".bin";
    j.bytes = uint32_t(n);
    std::vector<uint8_t> b = page_bytes(i, n);
    if (damage) b[0] ^= 1;
    sha256(b.data(), b.size(), j.sha256);
    return j;
}
#endif

}  // namespace

int main() {
#ifdef _WIN32
    char tmp[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    g_dir = std::string(tmp) + "radical-preload-test-" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(g_dir.c_str(), nullptr);
    constexpr size_t kPage = 64 * 1024;
    for (int i = 0; i < 40; i++) write_page("p" + std::to_string(i) + ".bin", page_bytes(i, kPage));
    PackFolder folder;
    std::string why;
    expect(folder.open(g_dir, why), "opens the folder");

    {
        Preloader pl(folder, 8 * kPage);
        expect(pl.start(), "starts the worker");
        expect(pl.enqueue(job(0, kPage)), "queues a page");
        expect(!pl.enqueue(job(0, kPage)), "doesn't queue a page twice");
        expect(eventually([&] { return pl.counters().prepared == 1; }), "the worker reads and checks it");
        std::vector<uint8_t> out;
        expect(pl.take(0, out) == Preloader::Take::Prepared && out == page_bytes(0, kPage), "hands out its checked bytes");
        expect(pl.take(0, out) == Preloader::Take::Absent, "... once");
        expect(!pl.pending(0) && pl.counters().held == 0, "and holds nothing after");

        // Damage is never handed out; the main thread reads it itself and sees why.
        expect(pl.enqueue(job(1, kPage, true)), "queues a page whose digest doesn't match");
        PreloadJob missing = job(2, kPage);
        missing.file = "missing.bin";
        expect(pl.enqueue(missing), "queues a missing page");
        PreloadJob size = job(3, kPage);
        size.bytes = uint32_t(kPage + 2);
        expect(pl.enqueue(size), "queues a page of another size");
        expect(eventually([&] { return pl.counters().failed == 3; }), "the worker's three reads fail");
        expect(pl.take(1, out) == Preloader::Take::Absent && pl.take(2, out) == Preloader::Take::Absent &&
                   pl.take(3, out) == Preloader::Take::Absent,
               "none of them is handed out");
        inject_read_alloc_failures(1);
        expect(pl.enqueue(job(4, kPage)), "queues a page whose buffer can't be allocated");
        expect(eventually([&] { return pl.counters().failed == 4; }) && pl.take(4, out) == Preloader::Take::Absent,
               "no memory on the worker: not handed out (the main thread tries it)");
        expect(pl.counters().held == 0, "nothing held after failures");

        PreloadJob big = job(5, kPage);
        big.bytes = uint32_t(9 * kPage);
        expect(!pl.enqueue(big), "doesn't queue a page bigger than the cap");
    }
    // RGBA 4444 expanded on the worker.
    {
        const uint8_t in[4] = {0x21, 0x43, 0x0f, 0xf0};
        uint8_t out[8];
        expand_rgba4444(in, 2, out);
        const uint8_t want[8] = {17, 34, 51, 68, 255, 0, 0, 255};
        expect(std::memcmp(out, want, 8) == 0, "RGBA 4444 nibbles become n * 17");
        Preloader pl(folder, 8 * kPage);
        pl.start();
        PreloadJob j = job(6, kPage);
        j.expand_rgba4444 = true;
        pl.enqueue(j);
        std::vector<uint8_t> got;
        expect(eventually([&] { return pl.counters().prepared == 1; }) && pl.take(6, got) == Preloader::Take::Prepared &&
                   got.size() == kPage * 2,
               "a page expanded on the worker");
        std::vector<uint8_t> want2(kPage * 2), raw = page_bytes(6, kPage);
        expand_rgba4444(raw.data(), kPage / 2, want2.data());
        expect(got == want2, "... to the texels the main thread would make");
    }
    // The main thread waits for a page being read, and takes a queued one off the queue.
    {
        Preloader pl(folder, 8 * kPage);
        pl.set_test_delay_ms(300);
        pl.start();
        pl.enqueue(job(7, kPage));
        pl.enqueue(job(8, kPage));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // the worker is on page 7
        std::vector<uint8_t> out;
        double waited = 0;
        expect(pl.take(8, out) == Preloader::Take::Absent && pl.counters().taken_over == 1,
               "a queued page needed now is taken off the queue (the main thread reads it)");
        const Preloader::Take t = pl.take(7, out, &waited);
        expect(t == Preloader::Take::Waited && out == page_bytes(7, kPage) && waited > 0.05,
               "a page the worker is reading is waited for (" + std::to_string(int(waited * 1000)) + " ms)");
        expect(pl.counters().waited == 1 && !pl.pending(8), "counted, and page 8 isn't read by the worker");
    }
    // The cap: at most cap bytes prepared at once; taking one makes room for the next.
    {
        Preloader pl(folder, 2 * kPage);
        pl.start();
        for (int i = 10; i < 13; i++) pl.enqueue(job(i, kPage));
        expect(eventually([&] { return pl.counters().prepared == 2; }), "two pages fit the cap");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(pl.counters().prepared == 2 && pl.counters().held == 2 * kPage && pl.pending(12),
               "the third waits for room");
        std::vector<uint8_t> out;
        pl.take(10, out);
        expect(eventually([&] { return pl.counters().prepared == 3; }), "taking one makes room for the third");
        expect(pl.counters().peak_held <= 2 * kPage, "never more than the cap held");
    }
    // A newer trigger's pages go first, and replace pages prepared for older triggers.
    {
        Preloader pl(folder, 2 * kPage);
        pl.start();
        pl.enqueue(job(27, kPage, false, 1));
        pl.enqueue(job(28, kPage, false, 1));
        expect(eventually([&] { return pl.counters().prepared == 2; }), "trigger 1's two pages fill the cap");
        pl.enqueue(job(29, kPage, false, 1));
        pl.enqueue(job(30, kPage, false, 2));
        pl.enqueue(job(31, kPage, false, 2));
        expect(eventually([&] { return pl.counters().prepared == 4; }), "trigger 2's pages are read first");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(pl.counters().replaced == 2 && !pl.pending(27) && !pl.pending(28),
               "replacing trigger 1's prepared pages, oldest first");
        expect(pl.pending(29) && pl.pending(30) && pl.pending(31) && pl.counters().prepared == 4,
               "trigger 1's queued page waits behind them (trigger 2's own pages don't replace each other)");
        std::vector<uint8_t> out;
        expect(pl.take(30, out) == Preloader::Take::Prepared && pl.take(31, out) == Preloader::Take::Prepared,
               "trigger 2's pages are handed out");
        expect(eventually([&] { return pl.counters().prepared == 5; }) && pl.take(29, out) == Preloader::Take::Prepared,
               "then trigger 1's last page is read");
    }
    // Budget pressure keeps the page being loaded.
    {
        Preloader pl(folder, 8 * kPage);
        pl.start();
        pl.enqueue(job(32, kPage));
        pl.enqueue(job(33, kPage));
        expect(eventually([&] { return pl.counters().prepared == 2; }), "two prepared");
        pl.cancel_all(33);
        std::vector<uint8_t> out;
        expect(!pl.pending(32) && pl.take(33, out) == Preloader::Take::Prepared, "cancel_all keeps the page being loaded");
    }
    // Budget pressure cancels what is queued and drops what is prepared.
    {
        Preloader pl(folder, 8 * kPage);
        pl.start();
        pl.enqueue(job(14, kPage));
        expect(eventually([&] { return pl.counters().prepared == 1; }), "one prepared");
        pl.set_test_delay_ms(200);
        for (int i = 15; i < 18; i++) pl.enqueue(job(i, kPage));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the worker is on page 15
        pl.cancel_all();
        expect(pl.counters().cancelled == 2, "the queued pages are cancelled");
        expect(eventually([&] { return pl.counters().wasted == 2; }) && pl.pending_pages().empty(),
               "the prepared page and the one being read are dropped as wasted");
        std::vector<uint8_t> out;
        expect(pl.take(15, out) == Preloader::Take::Absent && pl.counters().held == 0, "nothing is handed out or held");
    }
    // Stale pages go at a frame boundary.
    {
        Preloader pl(folder, 8 * kPage);
        pl.start();
        pl.tick(100, 60);
        pl.enqueue(job(18, kPage));
        expect(eventually([&] { return pl.counters().prepared == 1; }), "a page prepared at frame 100");
        pl.tick(160, 60);
        expect(pl.pending(18), "kept 60 frames");
        pl.tick(161, 60);
        expect(!pl.pending(18) && pl.counters().wasted == 1 && pl.counters().held == 0, "dropped after 61");
    }
    // Stopping with work queued and a page being read.
    {
        auto pl = std::make_unique<Preloader>(folder, 8 * kPage);
        pl->set_test_delay_ms(100);
        pl->start();
        for (int i = 20; i < 25; i++) pl->enqueue(job(i, kPage));
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const auto t0 = std::chrono::steady_clock::now();
        pl->stop();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        expect(ms < 1000 && pl->counters().cancelled == 4 && pl->counters().held == 0,
               "stop cancels the queue, lets the read finish and joins (" + std::to_string(int(ms)) + " ms)");
        expect(!pl->enqueue(job(25, kPage)), "a stopped preloader queues nothing");
        pl.reset();
        Preloader never(folder, kPage);
        expect(!never.enqueue(job(26, kPage)), "an unstarted preloader queues nothing");
    }
    // Stress: random enqueues, takes, cancels and ticks against the worker; every handed-out page
    // must be its own bytes, and the books must balance.
    {
        Preloader pl(folder, 6 * kPage);
        pl.start();
        std::mt19937 rng(5);
        int bad = 0, handed = 0;
        for (int it = 0; it < 3000; it++) {
            const int page = 26 + int(rng() % 14);
            switch (rng() % 8) {
                case 0: case 1: case 2: pl.enqueue(job(page, kPage)); break;
                case 3: case 4: {
                    std::vector<uint8_t> out;
                    const Preloader::Take t = pl.take(page, out);
                    if (t != Preloader::Take::Absent) {
                        handed++;
                        if (out != page_bytes(page, kPage)) bad++;
                    }
                    break;
                }
                case 5: if (rng() % 16 == 0) pl.cancel_all(); break;
                case 6: pl.tick(uint64_t(it / 10), 5); break;
                default: std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200)); break;
            }
        }
        pl.cancel_all();
        expect(eventually([&] { return pl.pending_pages().empty(); }), "the stress run settles");
        const Preloader::Counters c = pl.counters();
        expect(bad == 0 && handed > 0, "stress: " + std::to_string(handed) + " pages handed out, every one its own bytes");
        expect(c.held == 0 && c.peak_held <= 6 * kPage, "stress: nothing held at the end, the cap kept");
        expect(c.queued == c.taken + c.wasted + c.failed + c.cancelled + c.taken_over && c.prepared >= c.taken && c.failed == 0,
               "stress: every queued page was prepared, taken over or cancelled (" + std::to_string(c.queued) + " queued, " +
                   std::to_string(c.prepared) + " prepared, " + std::to_string(c.taken) + " taken, " +
                   std::to_string(c.taken_over) + " taken over, " + std::to_string(c.cancelled) + " cancelled, " +
                   std::to_string(c.wasted) + " wasted)");
    }
    folder.close();
    for (int i = 0; i < 40; i++) DeleteFileA((g_dir + "\\p" + std::to_string(i) + ".bin").c_str());
    RemoveDirectoryA(g_dir.c_str());
#endif
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

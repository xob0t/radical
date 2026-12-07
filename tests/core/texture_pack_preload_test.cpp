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
//
// And LZ4 pages: blocks decoded within their buffers (input and output end at
// pages no access is allowed to, so a read or write past either faults), cut short, too long,
// hand-made bad blocks and 20,000 randomly damaged ones; read_page refusing a damaged file by its
// SHA-256 before decoding, a truncated one by its size, and blocks that decode to another size than
// the manifest's; and the cap counting the compressed bytes until they are decoded.
//
// And containers: pages read at their offsets in one file opened once, in
// another order than their indices, uncompressed and LZ4; a damaged byte refused by that page's
// SHA-256 alone; a range past the end refused; the worker reading from the container; and the gate:
// while the main thread reads (begin_main_io) the worker starts no piece of a read, and goes on
// once it ends; with yielding off it reads regardless. And the race of radical#39's review: a worker
// that passed the gate and was preempted before its read reached the device (held in the test's I/O
// hook) has its call in flight; begin_main_io waits for that call alone and returns before the
// worker's next piece, which waits at the gate until end_main_io; with yielding off it doesn't wait.
#include <atomic>
#include <chrono>
#include <climits>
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

#include <lz4.h>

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

// A read hook that holds the worker after popping a page and before calling read_page(), so tests
// can deterministically exercise in-flight take()/cancel_all()/begin_main_read()/stop() without
// relying on sleep durations.
std::atomic<int> g_read_page{-1};
std::atomic<bool> g_read_block{false};
void read_hold_hook(int page) {
    g_read_page.store(page, std::memory_order_release);
    while (g_read_block.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

// The publish hook: records the worker's id, and with `g_fail_publish` every allocation on the
// worker fails while it publishes.
std::atomic<bool> g_fail_publish{false};
void publish_hook(bool before) {
    g_worker_id = std::this_thread::get_id();
    t_publishing_fails = before && g_fail_publish.load();
}

// A publish hook that holds the worker after a successful read and before it publishes, so a test
// can cancel and then adopt the in-flight page before publish runs.
std::atomic<bool> g_adopt_before_publish{false};
std::atomic<bool> g_adopt_resume_worker{false};
void adopt_hold_hook(bool before) {
    if (!before) return;
    g_adopt_before_publish = true;
    while (!g_adopt_resume_worker.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

#ifdef _WIN32
std::string g_dir;
constexpr int kPages = 48;

void write_container(const std::string& name, const std::vector<uint8_t>& b) {
    std::FILE* f = std::fopen((g_dir + "\\" + name).c_str(), "wb");
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
}

int open_test_container(PackFolder& folder, const std::string& name, const std::vector<uint8_t>& bytes) {
    write_container(name, bytes);
    std::string why;
    const int c = folder.open_container(name, bytes.size(), why);
    expect(c >= 0, "opens " + name + (c < 0 ? ": " + why : ""));
    return c;
}

std::vector<PreloadPage> sized_pages(PackFolder& folder, const std::string& name, int first, const std::vector<size_t>& sizes) {
    std::vector<uint8_t> box;
    std::vector<PreloadPage> pages(sizes.size());
    for (size_t i = 0; i < sizes.size(); i++) {
        const std::vector<uint8_t> bytes = page_bytes(first + int(i), sizes[i]);
        PreloadPage& pg = pages[i];
        pg.offset = box.size();
        pg.bytes = pg.stored = uint32_t(bytes.size());
        sha256(bytes.data(), bytes.size(), pg.sha256);
        box.insert(box.end(), bytes.begin(), bytes.end());
    }
    const int c = open_test_container(folder, name, box);
    for (auto& pg : pages) pg.container = c;
    return pages;
}

// --- LZ4 pages ---------------------------------------------------------------------------------

// A compressible page: runs of transparent padding with noisy rows between, as a torus page has.
std::vector<uint8_t> padded_bytes(int i, size_t n) {
    std::vector<uint8_t> b(n, 0);
    for (size_t k = 0; k < n; k++)
        if ((k / 512 + size_t(i)) % 3 == 0) b[k] = uint8_t(k * 131 + size_t(i) * 17 + (k >> 9));
    return b;
}

std::vector<uint8_t> lz4_compress(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> out(size_t(LZ4_compressBound(int(raw.size()))));
    const int n = LZ4_compress_default(reinterpret_cast<const char*>(raw.data()), reinterpret_cast<char*>(out.data()),
                                       int(raw.size()), int(out.size()));
    out.resize(size_t(n > 0 ? n : 0));
    return out;
}

// `n` bytes whose end is the end of a readable and writable region followed by a page no access is
// allowed to: a read or write one byte past it faults, and the test dies.
struct Guarded {
    uint8_t* base = nullptr;
    size_t span = 0;
    explicit Guarded(size_t n) {
        const size_t pg = 4096;
        span = (n + pg - 1) / pg * pg + pg;  // at least one usable page
        base = static_cast<uint8_t*>(VirtualAlloc(nullptr, span + pg, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        DWORD old;
        VirtualProtect(base + span, pg, PAGE_NOACCESS, &old);
    }
    ~Guarded() { VirtualFree(base, 0, MEM_RELEASE); }
    uint8_t* end_at(size_t n) const { return base + span - n; }
    Guarded(const Guarded&) = delete;
    Guarded& operator=(const Guarded&) = delete;
};

// Decodes `in` from a buffer ending at a no-access page into one of `out_size` bytes ending at
// another, with 64 guard bytes before the output: true if it decoded exactly, and `out` gets the
// bytes. A read past the input or a write past the output faults; a write before it shows.
bool guarded_decode(const std::vector<uint8_t>& in, size_t out_size, std::vector<uint8_t>* out = nullptr, bool* guard_ok = nullptr) {
    Guarded gi(in.size()), go(out_size + 64);
    uint8_t* src = gi.end_at(in.size());
    if (!in.empty()) std::memcpy(src, in.data(), in.size());
    uint8_t* dst = go.end_at(out_size);
    std::memset(dst - 64, 0xA5, 64 + out_size);
    const bool ok = lz4_decode_exact(src, in.size(), dst, out_size);
    bool guard = true;
    for (int k = 1; k <= 64; k++) guard &= dst[-k] == 0xA5;
    if (guard_ok) *guard_ok = guard;
    if (out) out->assign(dst, dst + out_size);
    return ok;
}

void lz4_cases(PackFolder& folder) {
    // Round trips, from 1 byte to 1 MiB, of noise and of padding.
    {
        bool all = true;
        for (size_t n : {size_t(1), size_t(5), size_t(12), size_t(13), size_t(64), size_t(4096), size_t(65536), size_t(1) << 20})
            for (int kind = 0; kind < 2; kind++) {
                const std::vector<uint8_t> raw = kind ? padded_bytes(3, n) : page_bytes(3, n);
                std::vector<uint8_t> got;
                bool guard = false;
                const bool ok = guarded_decode(lz4_compress(raw), n, &got, &guard);
                if (!ok || got != raw || !guard) {
                    all = false;
                    std::printf("  round trip of %zu bytes (%s) failed\n", n, kind ? "padding" : "noise");
                }
            }
        expect(all, "LZ4: blocks of 1 byte to 1 MiB decode to their bytes, within their buffers");
    }
    const std::vector<uint8_t> raw = padded_bytes(1, 16384), block = lz4_compress(raw);
    {
        bool guard = false;
        expect(!guarded_decode(block, raw.size() - 1, nullptr, &guard) && guard,
               "LZ4: a block that decodes to more than the page's size fails, writing nothing past it");
        expect(!guarded_decode(block, raw.size() + 1, nullptr, &guard) && guard, "LZ4: one that decodes to less fails");
        expect(!guarded_decode(block, 0) && !guarded_decode({}, raw.size()), "LZ4: empty blocks and empty outputs fail");
        bool all = true;
        for (size_t n = 0; n < block.size(); n++) {
            std::vector<uint8_t> cut(block.begin(), block.begin() + std::ptrdiff_t(n));
            if (guarded_decode(cut, raw.size(), nullptr, &guard) || !guard) all = false;
        }
        expect(all, "LZ4: the block cut to each of its " + std::to_string(block.size()) + " shorter lengths fails, reading nothing past it");
        std::vector<uint8_t> longer = block;
        longer.push_back(0);
        expect(!guarded_decode(longer, raw.size()), "LZ4: a byte after the block fails");
        // Hand-made blocks: [token][literals][offset][...], then 5 literals at the end.
        const std::vector<uint8_t> before_start = {0x10, 'a', 0x05, 0x00, 0x50, 'b', 'c', 'd', 'e', 'f'};
        expect(!guarded_decode(before_start, 10, nullptr, &guard) && guard,
               "LZ4: a match 5 bytes back after 1 byte of output (before the buffer) fails");
        const std::vector<uint8_t> past_input = {0xF0, 0xFF, 0xFF, 0x10, 'a', 'b'};
        expect(!guarded_decode(past_input, 600, nullptr, &guard) && guard, "LZ4: literals longer than the block fail");
        std::vector<uint8_t> long_match = {0x1F, 'a', 0x01, 0x00};
        for (int k = 0; k < 64; k++) long_match.push_back(0xFF);
        long_match.push_back(0x00);
        for (char c : {'P', 'b', 'c', 'd', 'e', 'f'}) long_match.push_back(uint8_t(c));
        expect(!guarded_decode(long_match, 100, nullptr, &guard) && guard,
               "LZ4: a match run of 16,000 bytes into a 100-byte page fails, writing nothing past it");
        uint8_t dummy[4] = {};
        expect(!lz4_decode_exact(dummy, size_t(INT_MAX) + 1, dummy, 4) && !lz4_decode_exact(dummy, 4, dummy, size_t(INT_MAX) + 1),
               "LZ4: sizes over INT_MAX are refused before decoding");
    }
    // Random damage: whatever the bytes, nothing is read or written out of bounds, and a block that
    // decodes is exactly the page's size.
    {
        std::mt19937 rng(1234);
        int decoded = 0, faults = 0;
        const std::vector<uint8_t> small = padded_bytes(2, 2048), sblock = lz4_compress(small);
        Guarded gi(sblock.size() + 64), go(small.size() + 64);
        for (int it = 0; it < 20000; it++) {
            std::vector<uint8_t> b = sblock;
            const int edits = 1 + int(rng() % 4);
            for (int e = 0; e < edits; e++) {
                switch (rng() % 3) {
                    case 0: b[rng() % b.size()] ^= uint8_t(1 + rng() % 255); break;
                    case 1: b[rng() % b.size()] = uint8_t(rng()); break;
                    default: b.resize(1 + rng() % (b.size() + 32), uint8_t(rng())); break;
                }
            }
            uint8_t* src = gi.end_at(b.size());
            std::memcpy(src, b.data(), b.size());
            uint8_t* dst = go.end_at(small.size());
            std::memset(dst - 64, 0xA5, 64);
            if (lz4_decode_exact(src, b.size(), dst, small.size())) decoded++;
            for (int k = 1; k <= 64; k++) faults += dst[-k] != 0xA5;
        }
        expect(faults == 0, "LZ4: 20,000 damaged blocks read and wrote nothing out of bounds (" + std::to_string(decoded) +
                                " still decoded to exactly the page's size)");
    }

    // read_page checks the stored range before decoding an LZ4 page.
    auto lz4_page = [&](int container, const std::vector<uint8_t>& file, uint32_t bytes) {
        PreloadPage p;
        p.container = container;
        p.bytes = bytes;
        p.stored = uint32_t(file.size());
        p.lz4 = true;
        sha256(file.data(), file.size(), p.sha256);
        return p;
    };
    const int z0 = open_test_container(folder, "z0.bin", block);
    {
        std::vector<uint8_t> texels, packed;
        std::string why;
        PageTimes t;
        ReadResult rr;
        PreloadPage p = lz4_page(z0, block, uint32_t(raw.size()));
        rr = read_page(folder, p, texels, packed, why, t);
        expect(rr == ReadResult::Ok && texels == raw && packed.size() == block.size(),
               "read_page: an LZ4 page (" + std::to_string(block.size()) + " bytes for " + std::to_string(raw.size()) +
                   ") gives the page's texels" + (why.empty() ? "" : " (" + why + ")"));
        expect(t.read > 0 && t.hash > 0 && t.decode > 0, "read_page: its read, hash and decode are timed");
        p.expand_rgba4444 = true;
        std::vector<uint8_t> want(raw.size() * 2);
        expand_rgba4444(raw.data(), raw.size() / 2, want.data());
        rr = read_page(folder, p, texels, packed, why, t);
        expect(rr == ReadResult::Ok && texels == want,
               "read_page: an LZ4 RGBA 4444 page is decoded, then expanded");
        PreloadPage plain;
        plain.bytes = plain.stored = 64 * 1024;
        const std::vector<uint8_t> p0 = page_bytes(0, 64 * 1024);
        sha256(p0.data(), p0.size(), plain.sha256);
        rr = read_page(folder, plain, texels, packed, why, t);
        expect(rr == ReadResult::Ok && texels == p0 && t.decode < 0.01,
               "read_page: an uncompressed page is read into the texels' buffer as before");

        std::vector<uint8_t> flipped = block;
        flipped[flipped.size() / 2] ^= 0x10;
        PreloadPage q = p;
        q.container = open_test_container(folder, "z1.bin", flipped);
        rr = read_page(folder, q, texels, packed, why, t);
        expect(rr == ReadResult::Invalid && why.find("SHA-256") != std::string::npos &&
                   t.decode == 0,
               "read_page: a damaged LZ4 page fails its SHA-256 before it is decoded (" + why + ")");
        std::vector<uint8_t> cut(block.begin(), block.end() - 7);
        const int z2 = open_test_container(folder, "z2.bin", cut);
        q.container = z2;
        rr = read_page(folder, q, texels, packed, why, t);
        expect(rr == ReadResult::Invalid && t.hash == 0,
               "read_page: an LZ4 range past the container is refused before it is hashed (" + why + ")");
        // Its digest declared, so only the decode can find it: the manifest's own sizes are wrong.
        PreloadPage cut_page = lz4_page(z2, cut, uint32_t(raw.size()));
        rr = read_page(folder, cut_page, texels, packed, why, t);
        expect(rr == ReadResult::Invalid,
               "read_page: a truncated block whose digest matches fails to decode (" + why + ")");
        PreloadPage big = lz4_page(z0, block, uint32_t(raw.size() + 2));
        rr = read_page(folder, big, texels, packed, why, t);
        expect(rr == ReadResult::Invalid && why.find("decodes to") != std::string::npos,
               "read_page: a page declared bigger than its block decodes to is refused (" + why + ")");
        PreloadPage small_page = lz4_page(z0, block, uint32_t(raw.size() - 2));
        rr = read_page(folder, small_page, texels, packed, why, t);
        expect(rr == ReadResult::Invalid,
               "read_page: a page declared smaller than its block decodes to is refused (" + why + ")");
        PreloadPage wrong_stored = p;
        wrong_stored.expand_rgba4444 = false;
        wrong_stored.stored = uint32_t(block.size() + 1);
        rr = read_page(folder, wrong_stored, texels, packed, why, t);
        expect(rr == ReadResult::Invalid,
               "read_page: a stored size past the container is refused (" + why + ")");
        const std::vector<uint8_t> bad_block = {0x10, 'a', 0x05, 0x00, 0x50, 'b', 'c', 'd', 'e', 'f'};
        const int z3 = open_test_container(folder, "z3.bin", bad_block);
        rr = read_page(folder, lz4_page(z3, bad_block, 10), texels, packed, why, t);
        expect(rr == ReadResult::Invalid,
               "read_page: a malformed block whose digest matches is refused (" + why + ")");
        inject_read_alloc_failures(1);
        const ReadResult nm = read_page(folder, lz4_page(z0, block, uint32_t(raw.size())), texels, packed, why, t);
        inject_read_alloc_failures(0);
        expect(nm == ReadResult::NoMemory, "read_page: no memory for the compressed bytes is NoMemory, not damage");
    }
    // The preloader with LZ4 pages: the cap counts the compressed bytes until they are decoded.
    {
        std::vector<PreloadPage> t(4);
        t[0] = lz4_page(z0, block, uint32_t(raw.size()));
        t[1] = lz4_page(z0, block, uint32_t(raw.size() + 2));  // decodes to another size
        t[2] = t[0];
        t[2].sha256[0] ^= 1;
        t[3] = t[0];
        Preloader pl(folder, t, raw.size() + block.size() + 16);
        pl.start();
        expect(pl.enqueue(0, 0) && eventually([&] { return pl.counters().prepared == 1; }), "an LZ4 page is prepared");
        Prepared out;
        expect(pl.take(0, out) == Preloader::Take::Prepared && taken(out) == raw && out.times().decode > 0,
               "... decoded on the worker, its decode timed");
        const Preloader::Counters c = pl.counters();
        expect(c.peak_held == raw.size() + block.size() && c.held == raw.size(),
               "the cap counted the texels and the compressed bytes while it was read (" + std::to_string(c.peak_held) +
                   "), the texels alone after (" + std::to_string(c.held) + ")");
        out.reset();
        expect(pl.enqueue(1, 0) && pl.enqueue(2, 0) && eventually([&] { return pl.counters().failed == 2; }) &&
                   pl.take(1, out) == Preloader::Take::Absent && pl.take(2, out) == Preloader::Take::Absent,
               "a block that decodes to another size and a damaged one fail on the worker and aren't handed out");
        Preloader tight(folder, t, raw.size() + block.size() - 1);
        tight.start();
        expect(!tight.enqueue(3, 0), "a page whose texels fit the cap but not with its compressed bytes isn't queued");
        // A pooled buffer takes a page's texels; its compressed bytes are charged beside it.
        std::vector<PreloadPage> two(3, t[0]);
        Preloader pooled(folder, two, 2 * raw.size() + block.size());
        pooled.start();
        pooled.enqueue(0, 1);
        expect(eventually([&] { return pooled.counters().prepared == 1; }), "pool: page 0 prepared");
        pooled.take(0, out);
        out.reset();  // its buffer goes to the pool
        pooled.enqueue(1, 2);
        pooled.enqueue(2, 3);
        expect(eventually([&] { return pooled.counters().prepared == 3; }), "pool: two more LZ4 pages prepared");
        const Preloader::Counters pc = pooled.counters();
        expect(pc.peak_held <= pooled.cap() && pc.pool_reuses == 1,
               "pool: one read reused the pooled buffer, and at most " + std::to_string(pc.peak_held) + " of " +
                   std::to_string(pooled.cap()) + " bytes were held");
    }
    // A pooled buffer of another size than the page's texels isn't reused: it goes when room is needed,
    // and the page is read into a new one of its size (radical#39: a bigger one that left no room for the
    // compressed bytes was put back and the worker waited, with nothing to wake it but the pool's timeout).
    {
        const std::vector<uint8_t> raw2 = padded_bytes(5, 40000), block2 = lz4_compress(raw2);
        const int z4 = open_test_container(folder, "z4.bin", block2);
        std::vector<PreloadPage> t(2);
        t[0].bytes = t[0].stored = 64 * 1024;
        const std::vector<uint8_t> p0 = page_bytes(0, 64 * 1024);
        sha256(p0.data(), p0.size(), t[0].sha256);
        t[1] = lz4_page(z4, block2, uint32_t(raw2.size()));  // 40,000 bytes of texels: 64 KiB is within twice
        Preloader pl(folder, t, 64 * 1024 + block2.size() - 1);
        pl.start();
        Prepared out;
        expect(pl.enqueue(0, 1) && eventually([&] { return pl.counters().prepared == 1; }) &&
                   pl.take(0, out) == Preloader::Take::Prepared,
               "resize: a 64 KiB page prepared and taken");
        out.reset();
        expect(pl.counters().pooled == 64 * 1024, "resize: its buffer is pooled");
        expect(pl.enqueue(1, 2) && eventually([&] { return pl.counters().prepared == 2; }),
               "resize: an LZ4 page whose texels the pooled buffer holds, but not with its compressed bytes beside it, "
               "is prepared");
        const Preloader::Counters c = pl.counters();
        expect(c.pool_reuses == 0 && c.peak_held <= pl.cap() && pl.take(1, out) == Preloader::Take::Prepared &&
                   taken(out) == raw2 && out.size() == raw2.size(),
               "resize: into a new buffer of its size, the pooled one freed, within the cap (" +
                   std::to_string(c.peak_held) + " of " + std::to_string(pl.cap()) + ")");
        out.reset();
    }
    // One budget for both threads' reads: a main-thread read is charged to the cap and comes first.
    {
        const size_t kp = 16384;  // raw's size
        std::vector<PreloadPage> t(4, lz4_page(z0, block, uint32_t(raw.size())));
        const size_t one = kp + block.size();  // a read's charge while it is read
        Preloader pl(folder, t, 2 * kp + block.size());
        pl.start();
        pl.enqueue(0, 1);
        pl.enqueue(1, 1);
        expect(eventually([&] { return pl.counters().prepared == 2; }) && pl.counters().held == 2 * kp,
               "main read: two prepared pages fill the cap");
        pl.begin_main_read(one);
        Preloader::Counters c = pl.counters();
        expect(c.main_dropped == 1 && c.main_yields == 1 && c.held + c.main_held <= pl.cap() && pl.pending(1) &&
                   !pl.pending(0),
               "main read: the oldest prepared page is dropped to make room for it, and only that one (" +
                   std::to_string(c.held + c.main_held) + " of " + std::to_string(pl.cap()) + ")");
        pl.enqueue(2, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        c = pl.counters();
        expect(c.prepared == 2 && pl.pending(2) && c.peak_with_main <= pl.cap(),
               "main read: the worker starts no read that doesn't fit beside it, and drops nothing for it");
        pl.end_main_read();
        expect(eventually([&] { return pl.counters().prepared == 3; }), "main read: then the worker goes on");
        Prepared out;
        pl.take(1, out);
        out.reset();
        pl.take(2, out);
        out.reset();
        pl.cancel_all();
        // A read in progress is waited for, and dropped if the main read still has no room.
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl.set_test_read_hook(read_hold_hook);
        pl.enqueue(3, 3);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 3; }),
               "main read: worker popped page 3");
        std::thread release_main([&] {
            eventually([&] { return pl.counters().main_held == 2 * kp; });
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            g_read_block.store(false, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        pl.begin_main_read(2 * kp);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        release_main.join();
        pl.set_test_read_hook(nullptr);
        c = pl.counters();
        expect(c.main_drains == 1 && c.held == 0 && !pl.pending(3) && c.prepared == 4,
               "main read: a read in progress is waited for (" + std::to_string(int(ms)) +
                   " ms) and dropped, so the two never hold more than the cap together");
        pl.end_main_read();
        // A main read bigger than the cap goes ahead alone.
        pl.enqueue(3, 4);
        expect(eventually([&] { return pl.counters().prepared == 5; }), "main read: page 3 prepared again");
        pl.begin_main_read(4 * kp);
        c = pl.counters();
        expect(c.held == 0 && c.main_held == 4 * kp && !pl.pending(3),
               "main read: one bigger than the cap goes ahead with nothing of the loader's held");
        pl.end_main_read();
        c = pl.counters();
        expect(c.main_reads == 3 && c.main_held == 0 && c.peak_with_main == 4 * kp,
               "main read: three charged, none held after, the most held with the loader's the big one alone");
    }
}
#endif

}  // namespace

#ifdef _WIN32
// The I/O hook: counts the worker's calls through its gate, and while g_io_block is set holds the
// worker inside one, as if it were preempted between the gate and the device.
std::atomic<int> g_io_calls{0};
std::atomic<bool> g_io_block{false};
std::atomic<bool> g_io_inside{false};
void io_hook() {
    g_io_calls++;
    if (!g_io_block.load()) return;
    g_io_inside = true;
    while (g_io_block.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    g_io_inside = false;
}

// The main thread starts reading while the worker is inside a call.
void gate_race_cases() {
    // One page of three pieces, in a container.
    const size_t kBig = 3 * kReadChunk;
    const std::vector<uint8_t> big = page_bytes(7, kBig);
    write_container("race.bin", big);
    PackFolder folder;
    std::string why;
    expect(folder.open(g_dir, why) && folder.open_container("race.bin", big.size(), why) == 0, "race: the container opens");
    std::vector<PreloadPage> t(1);
    t[0].container = 0;
    t[0].bytes = t[0].stored = uint32_t(kBig);
    sha256(big.data(), big.size(), t[0].sha256);
    {
        Preloader pl(folder, t, 2 * kBig);
        pl.set_test_io_hook(io_hook);
        g_io_calls = 0;
        g_io_block = true;
        pl.start();
        pl.enqueue(0, 0);
        expect(eventually([&] { return g_io_inside.load(); }), "race: the worker is inside its first call, past the gate");
        std::atomic<bool> started{false};
        std::atomic<bool> begun{false};
        std::thread main([&] {
            started.store(true, std::memory_order_release);
            pl.begin_main_io();
            begun = true;
        });
        expect(eventually([&] { return started.load(std::memory_order_acquire); }), "race: main thread entered begin_main_io");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        expect(!begun.load(), "race: begin_main_io waits for the call the worker has in flight");
        g_io_block = false;
        main.join();
        expect(begun.load() && g_io_calls.load() == 1, "race: ... and returns once that one call is done, before any other");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        Preloader::Counters k = pl.counters();
        expect(g_io_calls.load() == 1 && k.prepared == 0 && !pl.idle(),
               "race: while the main thread reads, the worker's next piece waits at the gate (" +
                   std::to_string(g_io_calls.load()) + " calls)");
        expect(k.main_io_waited == 1 && k.main_io_wait_seconds > 0.05 && k.main_io_wait_seconds < 10,
               "race: counted: 1 main read waited " + std::to_string(k.main_io_wait_seconds) + " s for the worker's call");
        pl.end_main_io();
        expect(eventually([&] { return pl.counters().prepared == 1; }) && g_io_calls.load() == 3,
               "race: then the worker reads its other two pieces and the page is prepared");
        k = pl.counters();
        expect(k.worker_gated == 1 && k.worker_gated_seconds > 0.05,
               "race: counted: its second piece held back " + std::to_string(k.worker_gated_seconds) + " s");
        Prepared out;
        expect(pl.take(0, out) == Preloader::Take::Prepared && out.size() == kBig &&
                   std::memcmp(out.data(), big.data(), kBig) == 0,
               "race: ... its own bytes");
        out.reset();

        // Yielding off: the main thread doesn't wait for the worker's call.
        pl.set_yield(false);
        g_io_calls = 0;
        g_io_block = true;
        pl.enqueue(0, 0);
        expect(eventually([&] { return g_io_inside.load(); }), "race: yielding off, the worker is inside a call");
        pl.begin_main_io();
        expect(g_io_inside.load(), "race: ... and begin_main_io returns while it is");
        g_io_block = false;
        expect(eventually([&] { return pl.counters().prepared == 2; }), "race: ... and the worker reads on regardless");
        pl.end_main_io();
        expect(pl.counters().main_io_waited == 1, "race: only the first main read waited");

        // Stopping while the worker is inside a call, the main thread reading: no deadlock.
        pl.set_yield(true);
        g_io_block = true;
        pl.take(0, out);
        out.reset();
        pl.enqueue(0, 0);
        expect(eventually([&] { return g_io_inside.load(); }), "race: the worker is inside a call again");
        std::thread release([] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            g_io_block = false;
        });
        pl.begin_main_io();
        pl.stop();
        release.join();
        expect(!g_io_inside.load(), "race: stopping after the call ends joins the worker");
    }
    folder.close();
    DeleteFileA((g_dir + "\\race.bin").c_str());
}

void container_cases() {
    constexpr size_t kPage = 64 * 1024;
    // Four uncompressed pages and an LZ4 one in one file, laid out 3, 2, 1, 0, then the LZ4 page.
    std::vector<PreloadPage> t(5);
    std::vector<uint8_t> box;
    for (int i = 3; i >= 0; i--) {
        PreloadPage& pg = t[size_t(i)];
        const std::vector<uint8_t> b = page_bytes(i, kPage);
        pg.container = 0;
        pg.offset = box.size();
        pg.bytes = pg.stored = uint32_t(kPage);
        sha256(b.data(), b.size(), pg.sha256);
        box.insert(box.end(), b.begin(), b.end());
    }
    const std::vector<uint8_t> raw = padded_bytes(4, kPage), block = lz4_compress(raw);
    PreloadPage& z = t[4];
    z.container = 0;
    z.offset = box.size();
    z.bytes = uint32_t(raw.size());
    z.stored = uint32_t(block.size());
    z.lz4 = true;
    sha256(block.data(), block.size(), z.sha256);
    box.insert(box.end(), block.begin(), block.end());
    write_container("box.bin", box);
    std::vector<uint8_t> bad = box;
    bad[size_t(t[2].offset) + 100] ^= 1;  // page 2's bytes
    write_container("box-bad.bin", bad);

    PackFolder folder;
    std::string why;
    folder.open(g_dir, why);
    const int c = folder.open_container("box.bin", box.size(), why);
    const int d = folder.open_container("box-bad.bin", bad.size(), why);
    expect(c == 0 && d == 1, "opens two containers");
    std::vector<uint8_t> texels, packed;
    PageTimes times;
    bool all = true;
    for (int i = 0; i < 4; i++)
        all = all && read_page(folder, t[size_t(i)], texels, packed, why, times) == ReadResult::Ok && texels == page_bytes(i, kPage);
    expect(all, "read_page: each page at its offset in the container, in another order than their indices");
    expect(read_page(folder, z, texels, packed, why, times) == ReadResult::Ok && texels == raw && times.decode > 0,
           "read_page: an LZ4 page in the container, decoded");
    std::vector<PreloadPage> damaged = t;
    for (PreloadPage& pg : damaged) pg.container = 1;
    bool refused = read_page(folder, damaged[2], texels, packed, why, times) == ReadResult::Invalid && why.find("SHA-256") != std::string::npos;
    expect(refused, "read_page: a flipped byte in a container fails its page's SHA-256 (" + why + ")");
    expect(read_page(folder, damaged[1], texels, packed, why, times) == ReadResult::Ok && texels == page_bytes(1, kPage) &&
               read_page(folder, damaged[3], texels, packed, why, times) == ReadResult::Ok,
           "... and only that page: its neighbours on both sides read");
    PreloadPage past = t[4];
    past.offset = box.size() - 10;
    refused = read_page(folder, past, texels, packed, why, times) == ReadResult::Invalid && texels.empty() &&
              why.find("past") != std::string::npos;
    expect(refused, "read_page: a range past the container's end is refused (" + why + ")");
    PreloadPage none = t[0];
    none.container = 2;
    expect(read_page(folder, none, texels, packed, why, times) == ReadResult::Invalid, "read_page: a container that isn't open is refused");

    // The worker reads from the container too.
    {
        Preloader pl(folder, t, 8 * kPage);
        pl.start();
        for (int i = 0; i < 5; i++) pl.enqueue(i, 0);
        expect(eventually([&] { return pl.counters().prepared == 5; }), "the worker reads five pages from the container");
        bool own = true;
        for (int i = 0; i < 5; i++) {
            Prepared out;
            own = own && pl.take(i, out) == Preloader::Take::Prepared && taken(out) == (i < 4 ? page_bytes(i, kPage) : raw);
        }
        expect(own, "... each its own bytes");
    }
    // The gate: while the main thread reads, the worker starts no piece of a read.
    {
        Preloader pl(folder, t, 8 * kPage);
        pl.start();
        pl.begin_main_io();
        pl.enqueue(0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        expect(pl.counters().prepared == 0 && !pl.idle(), "while the main thread reads, the worker holds its read");
        pl.end_main_io();
        expect(eventually([&] { return pl.counters().prepared == 1; }), "... and reads once the main read ends");
        const Preloader::Counters k = pl.counters();
        expect(k.worker_gated == 1 && k.worker_gated_seconds > 0.05 && k.main_io == 1,
               "... counted: 1 piece held back for " + std::to_string(k.worker_gated_seconds) + " s");
        pl.set_yield(false);
        pl.begin_main_io();
        pl.enqueue(1, 0);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "with yielding off, the worker reads while the main thread does");
        pl.end_main_io();
        pl.set_yield(true);
        pl.begin_main_io();
        pl.enqueue(2, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pl.stop();  // a worker held at the gate stops
        expect(pl.counters().prepared == 2, "stopping lets go of a worker held at the gate");
    }
    folder.close();
    DeleteFileA((g_dir + "\\box.bin").c_str());
    DeleteFileA((g_dir + "\\box-bad.bin").c_str());
}
#endif

int main() {
    g_main_id = std::this_thread::get_id();
#ifdef _WIN32
    char tmp[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    g_dir = std::string(tmp) + "radical-preload-test-" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(g_dir.c_str(), nullptr);
    constexpr size_t kPage = 64 * 1024;
    PackFolder folder;
    std::string why;
    expect(folder.open(g_dir, why), "opens the folder");
    const auto fixture = sized_pages(folder, "pages.bin", 0, std::vector<size_t>(kPages, kPage));

    {
        std::vector<PreloadPage> t = fixture;
        t[1].sha256[0] ^= 1;          // a page whose digest doesn't match
        t[2].container = -1;        // a missing container
        t[3].offset = (kPages - 1) * kPage + 1;  // past the end
        t[5].bytes = t[5].stored = uint32_t(9 * kPage);  // bigger than the cap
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
        expect(pl.enqueue(2, 0), "queues a page in a missing container");
        expect(pl.enqueue(3, 0), "queues a range past the container");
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
        std::vector<PreloadPage> t = fixture;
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
        std::vector<PreloadPage> big = fixture;
        big[8].expand_rgba4444 = true;
        Preloader small(folder, big, kPage + kPage / 2);
        small.start();
        expect(!small.enqueue(8, 0) && small.enqueue(9, 0), "a page whose expanded texels are bigger than the cap isn't queued");
    }
    // The main thread waits for a page being read, and takes a queued one off the queue.
    {
        Preloader pl(folder, fixture, 8 * kPage);
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl.set_test_read_hook(read_hold_hook);
        pl.start();
        pl.enqueue(7, 0);
        pl.enqueue(8, 0);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 7; }),
               "the worker popped page 7 while page 8 stays queued");
        Prepared out;
        double waited = 0;
        expect(pl.take(8, out) == Preloader::Take::Absent && pl.counters().taken_over == 1,
               "a queued page needed now is taken off the queue (the main thread reads it)");
        std::thread releaser([&] {
            eventually([&] { return pl.test_claimed() == 7; });
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            g_read_block.store(false, std::memory_order_release);
        });
        const Preloader::Take t = pl.take(7, out, &waited);
        releaser.join();
        pl.set_test_read_hook(nullptr);
        expect(t == Preloader::Take::Waited && taken(out) == page_bytes(7, kPage) && waited > 0,
               "a page the worker is reading is waited for (" + std::to_string(int(waited * 1000)) + " ms)");
        expect(pl.counters().waited == 1 && !pl.pending(8), "counted, and page 8 isn't read by the worker");
    }
    // A draw that claims a page being read gets its result even when budget pressure cancelled the read.
    {
        Preloader pl(folder, fixture, 8 * kPage);
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl.set_test_read_hook(read_hold_hook);
        pl.start();
        pl.enqueue(10, 0);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 10; }),
               "worker popped page 10 before cancel");
        pl.cancel_all();
        Prepared out;
        std::thread releaser10([&] {
            eventually([&] { return pl.test_claimed() == 10; });
            g_read_block.store(false, std::memory_order_release);
        });
        const Preloader::Take t10 = pl.take(10, out);
        releaser10.join();
        expect(t10 == Preloader::Take::Waited && taken(out) == page_bytes(10, kPage),
               "a draw waiting for a page whose read was cancelled gets that read's bytes");
        expect(pl.counters().reclaimed == 1 && pl.counters().wasted == 0, "claimed back, not wasted");
        // Cancelled again while the draw waits: still its result.
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl.enqueue(11, 0);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 11; }),
               "worker popped page 11");
        std::thread canceller([&] {
            eventually([&] { return pl.test_claimed() == 11; });
            pl.cancel_all();  // from another thread only in this test: the draw is waiting
            g_read_block.store(false, std::memory_order_release);
        });
        const Preloader::Take t = pl.take(11, out);
        canceller.join();
        pl.set_test_read_hook(nullptr);
        expect(t == Preloader::Take::Waited && taken(out) == page_bytes(11, kPage),
               "... and when the cancel comes while the draw waits");
    }
    // The cap: at most cap bytes held at once, pages handed out included until their lease goes.
    {
        Preloader pl(folder, fixture, 2 * kPage);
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
        Preloader pl(folder, fixture, 4 * kPage);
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
        Preloader pl(folder, fixture, 2 * kPage);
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
        Preloader pl(folder, fixture, 8 * kPage);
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
        Preloader pl(folder, fixture, 8 * kPage);
        pl.start();
        pl.enqueue(34, 0);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "one prepared");
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl.set_test_read_hook(read_hold_hook);
        for (int i = 35; i < 38; i++) pl.enqueue(i, 0);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 35; }),
               "worker popped page 35 while 36 and 37 remain queued");
        pl.cancel_all();
        expect(pl.counters().cancelled == 2, "the queued pages are cancelled");
        g_read_block.store(false, std::memory_order_release);
        std::vector<int> pending;
        expect(eventually([&] { pl.pending_pages(pending); return pl.counters().wasted == 2 && pending.empty(); }),
               "the prepared page and the one being read are dropped as wasted");
        pl.set_test_read_hook(nullptr);
        Prepared out;
        pl.cancel_all();  // the buffer of the read that finished went to the pool
        expect(pl.take(35, out) == Preloader::Take::Absent && pl.counters().held == 0, "nothing is handed out or held");
    }
    // Stale pages go at a frame boundary.
    {
        Preloader pl(folder, fixture, 8 * kPage);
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
        Preloader pl(folder, fixture, 8 * kPage);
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
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl.set_test_read_hook(read_hold_hook);
        pl.enqueue(20, 0);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 20; }),
               "worker popped page 20 before allocation");
        g_fail_worker = true;
        std::thread releaser20([&] {
            eventually([&] { return pl.test_claimed() == 20; });
            g_read_block.store(false, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        const Preloader::Take t = pl.take(20, out);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        releaser20.join();
        g_fail_worker = false;
        pl.set_test_read_hook(nullptr);
        expect(t == Preloader::Take::Absent && ms < 5000 && g_failed_news.load() > before,
               "a draw waiting for a page whose buffer can't be allocated on the worker is woken with a miss (" +
                   std::to_string(int(ms)) + " ms)");
        expect(pl.counters().failed == 1 && pl.counters().held == 0 && !pl.pending(20), "its reservation is released");
        expect(pl.enqueue(20, 0) && eventually([&] { return pl.counters().prepared == 2; }), "and the worker goes on");
    }
    // Queuing, the pending list and handing out allocate nothing on the main thread.
    {
        Preloader pl(folder, fixture, 8 * kPage);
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
    // radical#43's review. Prepared pages are dropped in band order: what the game expects later (serials below
    // kUpperBand) before what it draws now, then the oldest made. Before, the oldest went whatever its band: an
    // urgent page made before a guess was dropped for the next page and the guess kept.
    {
        const uint64_t up = Preloader::kUpperBand;
        Preloader pl(folder, fixture, 2 * kPage);
        pl.start();
        pl.enqueue(38, up + 1);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "bands: a page for now prepared first");
        pl.enqueue(39, 5);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "bands: a page for later prepared after it");
        pl.enqueue(40, up + 2);
        expect(eventually([&] { return pl.counters().prepared == 3; }), "bands: a newer trigger's page needs room");
        expect(pl.pending(38) && !pl.pending(39) && pl.pending(40) && pl.counters().replaced == 1,
               "bands: the page for later is dropped for it, not the older page for now");
        // A page for later finds no room among pages for now: it waits, and drops none of them.
        pl.enqueue(41, 6);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        expect(pl.pending(38) && pl.pending(40) && pl.pending(41) && pl.counters().prepared == 3 && pl.counters().replaced == 1,
               "bands: a newer page for later doesn't drop pages for now");
    }
    {
        // A main-thread read drops in the same order.
        const uint64_t up = Preloader::kUpperBand;
        Preloader pl(folder, fixture, 2 * kPage);
        pl.start();
        pl.enqueue(42, up + 1);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "bands: main read: a page for now prepared");
        pl.enqueue(43, 1);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "bands: main read: a page for later prepared after it");
        pl.begin_main_read(kPage);
        expect(pl.pending(42) && !pl.pending(43) && pl.counters().main_dropped == 1,
               "bands: a main-thread read drops the page for later, not the older page for now");
        pl.end_main_read();
    }
    // claim: a newer trigger takes over a page pending for an older one; moved up when queued, given the newer
    // serial when being read or prepared; never taken from a newer trigger.
    {
        const uint64_t up = Preloader::kUpperBand;
        Preloader pl(folder, fixture, 8 * kPage);
        pl.start();
        pl.set_test_paused(true);
        uint64_t serial = 0;
        expect(pl.claim(44, 3, true) == Preloader::Enqueued::Queued && pl.pending(44, &serial) && serial == 3,
               "claim: an idle page is queued");
        expect(pl.claim(44, up + 1, false) == Preloader::Enqueued::No, "claim: without take_over a pending page isn't");
        expect(pl.claim(44, 2, true) == Preloader::Enqueued::No && pl.pending(44, &serial) && serial == 3,
               "claim: an older trigger takes nothing over");
        expect(pl.claim(44, up + 1, true) == Preloader::Enqueued::Promoted && pl.pending(44, &serial) && serial == up + 1 &&
                   pl.counters().promoted == 1 && pl.counters().queued == 1,
               "claim: a queued page is moved up to a newer trigger, counted as promoted, not queued again");
        pl.enqueue(45, 4);
        pl.set_test_paused(false);
        expect(eventually([&] { return pl.counters().prepared == 2; }), "claim: both read");
        expect(pl.claim(45, up + 2, true) == Preloader::Enqueued::Adopted && pl.pending(45, &serial) && serial == up + 2 &&
                   pl.counters().adopted == 1,
               "claim: a prepared page for later becomes the newer trigger's (its band)");
        std::vector<int> upper;
        pl.pending_pages(upper, up);
        expect(upper.size() == 2, "claim: both are in the upper band's pending pages now");
    }
    // The cap counts a prepared page at its texels' bytes, as a trigger's lead does: a pooled buffer of another size
    // isn't lent. With a 32 KiB cap, after a 32 KiB page's buffer was pooled, a trigger of two 16 KiB pages fits it
    // exactly. Before, the first took the pooled 32 KiB buffer (up to twice its size was lent) and was charged 32 KiB;
    // the second found no room, and none to make (its own trigger's page), until a draw took the first.
    {
        const size_t k16 = 16 * 1024, k32 = 32 * 1024;
        const auto t = sized_pages(folder, "headroom.bin", 60, {k32, k16, k16});
        Preloader pl(folder, t, k32);
        pl.start();
        Prepared out;
        expect(pl.enqueue(0, 1) && eventually([&] { return pl.counters().prepared == 1; }) &&
                   pl.take(0, out) == Preloader::Take::Prepared,
               "32 KiB cap: a 32 KiB page prepared and taken");
        out.reset();
        expect(pl.counters().pooled == k32, "32 KiB cap: its buffer is pooled");
        pl.enqueue(1, 2);
        pl.enqueue(2, 2);
        const bool both = eventually([&] { return pl.counters().prepared == 3; });
        const Preloader::Counters c = pl.counters();
        expect(both && c.held == 2 * k16 && c.pool_reuses == 0 && c.peak_held <= k32,
               "32 KiB cap: one trigger's two 16 KiB pages are both prepared, each charged 16 KiB (" + std::to_string(c.held) +
                   " held, " + std::to_string(c.peak_held) + " at most)");
        expect(pl.take(1, out) == Preloader::Take::Prepared && taken(out) == page_bytes(61, k16) && out.size() == k16,
               "32 KiB cap: in a buffer of its own size");
        out.reset();
        pl.stop();
    }
    // Finding 3: room_for must NOT free pooled buffers or drop older triggers' prepared pages when
    // enough room still cannot be made. Because room_for runs as the condition-variable wait
    // predicate, mutating before returning false destroyed valid pages on every wakeup.
    {
        const size_t k8 = 8 * 1024, k16 = 16 * 1024, k24 = 24 * 1024, k32 = 32 * 1024, kCap = 48 * 1024;
        const auto t = sized_pages(folder, "room.bin", 70, {k16, k24, k8, k32});
        Preloader pl(folder, t, kCap);
        pl.start();
        // Page 0 (16 KiB, serial 1) prepared; Page 1 (24 KiB, serial 2) prepared;
        // Page 2 (8 KiB) prepared, taken and returned so its 8 KiB buffer sits in the pool.
        pl.enqueue(0, 1);
        pl.enqueue(1, 2);
        pl.enqueue(2, 2);
        expect(eventually([&] { return pl.counters().prepared == 3; }), "room_for: three initial pages prepared");
        Prepared out;
        expect(pl.take(2, out) == Preloader::Take::Prepared, "room_for: 8 KiB page taken");
        out.reset();
        expect(pl.counters().pooled == k8 && pl.counters().held == kCap, "room_for: 8 KiB buffer pooled, cap full (48 KiB)");
        // Now enqueue Page 3 (32 KiB) for trigger 2: Page 1 (24 KiB, serial 2) cannot be dropped for
        // trigger 2, so even freeing the 8 KiB pool + dropping Page 0 (16 KiB) leaves 24 + 32 > 48!
        expect(pl.enqueue(3, 2), "room_for: 32 KiB page queued for trigger 2");
        // Trigger extra wakeups to be sure repeated wait-predicate evaluations don't evict either.
        pl.begin_main_read(0);
        pl.end_main_read();
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        const Preloader::Counters c = pl.counters();
        expect(pl.pending(0) && pl.pending(1) && c.pooled == k8 && c.replaced == 0 && c.wasted == 0 && c.prepared == 3,
               "room_for: returns false without freeing pooled buffers or dropping older triggers' pages (" +
                   std::to_string(c.pooled) + " pooled, " + std::to_string(c.replaced) + " replaced, " +
                   std::to_string(c.wasted) + " wasted)");
        // Once Page 1 is taken and returned, room CAN be made (pool 8 + pool 24 + drop 16? No, 8 + 24 = 32 >= 32!)
        expect(pl.take(1, out) == Preloader::Take::Prepared, "room_for: trigger 2's 24 KiB page taken");
        out.reset();
        expect(eventually([&] { return pl.counters().prepared == 4; }) && pl.pending(0),
               "room_for: once the 24 KiB buffer is free, 32 KiB fits by freeing the pool while keeping Page 0");
        pl.stop();
    }
    // Finding 4: Batch claims a whole group under one lock and notifies once at the end, so the
    // worker cannot wake between two pages of a group and evict a shared page whose serial hasn't
    // been raised yet.
    {
        Preloader pl(folder, fixture, kPage);  // room for 1 page at a time
        pl.start();
        // Page 2 is already prepared under an older trigger (serial 1).
        pl.enqueue(2, 1);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "batch claim: shared page 2 prepared under serial 1");
        // Group {1, 2} claimed for serial 2 in one Batch: even with a pause between page 1 and page 2,
        // the worker cannot wake and drop page 2 before page 2's serial becomes 2.
        Preloader::Enqueued e1, e2;
        {
            Preloader::Batch batch(pl);
            e1 = batch.claim(1, 2, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            e2 = batch.claim(2, 2, true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        uint64_t s2 = 0;
        const Preloader::Counters c = pl.counters();
        expect(e1 == Preloader::Enqueued::Queued && e2 == Preloader::Enqueued::Adopted && pl.pending(2, &s2) && s2 == 2 &&
                   c.replaced == 0 && c.wasted == 0,
               "batch claim: shared page 2 is adopted to serial 2 without being evicted by the worker (" +
                   std::to_string(c.replaced) + " replaced, " + std::to_string(c.adopted) + " adopted)");
        Prepared out;
        expect(pl.take(2, out) == Preloader::Take::Prepared && taken(out) == page_bytes(2, kPage),
               "batch claim: shared page 2 is still ready to hand out");
        out.reset();
        expect(eventually([&] { return pl.counters().prepared == 2; }) && pl.take(1, out) == Preloader::Take::Prepared,
               "batch claim: page 1 is then prepared once page 2 is taken");
        out.reset();
        pl.stop();
    }
    // Review Finding 2: Batch::claim adopting a cancelled in-flight read must clear drop_working_
    // so the worker publishes the page instead of discarding it as wasted.
    {
        g_adopt_before_publish = false;
        g_adopt_resume_worker = false;
        Preloader pl(folder, fixture, 2 * kPage);
        pl.set_test_publish_hook(adopt_hold_hook);
        expect(pl.start() && pl.enqueue(0, 1), "adopt cancelled: worker starts reading page 0");
        expect(eventually([&] { return g_adopt_before_publish.load(); }),
               "adopt cancelled: worker paused after read, before publish");
        pl.cancel_all();
        Preloader::Enqueued status;
        {
            Preloader::Batch batch(pl);
            status = batch.claim(0, Preloader::kUpperBand + 2, true);
        }
        expect(status == Preloader::Enqueued::Adopted, "adopt cancelled: claim reports Adopted");
        g_adopt_resume_worker = true;
        expect(eventually([&] { return pl.idle(); }), "adopt cancelled: worker finishes publishing");
        const Preloader::Counters c = pl.counters();
        Prepared out;
        const Preloader::Take result = pl.take(0, out);
        expect(c.adopted == 1 && c.wasted == 0 && c.prepared == 1 && c.failed == 0 &&
                   result == Preloader::Take::Prepared && taken(out) == page_bytes(0, kPage),
               "adopt cancelled: adopted page is published and handed out (not wasted)");
        out.reset();
        pl.stop();
    }
    // Round 3 Finding 1: a cancelled in-flight read must be treated as unowned by pending() and
    // pending_pages(), and adoptable by claim() / enqueue() whatever its stale serial.
    // Reviewer's scenario: draw groups G1 = {A, B} and G2 = {C, B}. Drawing A queues B for G1
    // (upper-band serial); worker starts reading B; cancel_all(D) keeps another page D, leaving B
    // working with drop_working_ = true; drawing C schedules G2 = {C, B} (mirrors schedule_groups).
    // B must NOT appear pending or consume headroom, must be adopted by G2, and must be published
    // rather than discarded as wasted.
    {
        const uint64_t kSerialNow = Preloader::kUpperBand;
        constexpr int kPageB = 1, kPageD = 3;
        g_adopt_before_publish = false;
        g_adopt_resume_worker = false;
        Preloader pl(folder, fixture, 4 * kPage);
        pl.set_test_publish_hook(adopt_hold_hook);
        expect(pl.start() && pl.claim(kPageB, kSerialNow + 1, true) == Preloader::Enqueued::Queued,
               "cancelled working (G1->G2): drawing A schedules B for G1");
        expect(eventually([&] { return g_adopt_before_publish.load(); }),
               "cancelled working (G1->G2): worker paused reading B before publish");
        pl.cancel_all(kPageD);
        // Drawing C now schedules G2 = {C, B}, following schedule_groups()'s exact checks.
        std::vector<int> upper_before, all_before, upper_after;
        uint64_t was = 999;
        bool was_pending = true;
        Preloader::Enqueued status = Preloader::Enqueued::No;
        {
            Preloader::Batch batch(pl);
            batch.pending_pages(upper_before, kSerialNow);
            batch.pending_pages(all_before, 0);
            was_pending = batch.pending(kPageB, &was);
            if (!(was_pending && was >= kSerialNow)) status = batch.claim(kPageB, kSerialNow + 2, true);
            batch.pending_pages(upper_after, kSerialNow);
        }
        expect(!was_pending && upper_before.empty() && all_before.empty(),
               "cancelled working (G1->G2): doomed in-flight B is not pending and consumes no headroom");
        expect(status == Preloader::Enqueued::Adopted && upper_after.size() == 1 && upper_after[0] == kPageB,
               "cancelled working (G1->G2): scheduling G2 adopts B and restores it to upper-band pending_pages");
        g_adopt_resume_worker = true;
        expect(eventually([&] { return pl.idle(); }), "cancelled working (G1->G2): worker finishes");
        const Preloader::Counters c = pl.counters();
        Prepared out;
        const Preloader::Take result = pl.take(kPageB, out);
        expect(c.adopted == 1 && c.wasted == 0 && c.prepared == 1 && result == Preloader::Take::Prepared &&
                   taken(out) == page_bytes(kPageB, kPage),
               "cancelled working (G1->G2): B is published and handed out, not wasted");
        out.reset();

        // Adopting a cancelled upper-band in-flight read from a lower-band (kLater) claim, and from
        // enqueue() (take_over == false) with a lower serial: both must adopt whatever the stale serial.
        g_adopt_before_publish = false;
        g_adopt_resume_worker = false;
        expect(pl.claim(kPageB, kSerialNow + 10, true) == Preloader::Enqueued::Queued,
               "cancelled working (kLater): B queued in upper band");
        expect(eventually([&] { return g_adopt_before_publish.load(); }),
               "cancelled working (kLater): worker paused reading B");
        pl.cancel_all(kPageD);
        {
            Preloader::Batch batch(pl);
            was_pending = batch.pending(kPageB, &was);
            status = batch.claim(kPageB, 1, true);  // lower band: serial 1 < stale kSerialNow + 10
        }
        expect(!was_pending && status == Preloader::Enqueued::Adopted && pl.pending(kPageB, &was) && was == 1,
               "cancelled working (kLater): lower-band claim adopts cancelled upper-band read");
        g_adopt_resume_worker = true;
        expect(eventually([&] { return pl.idle(); }), "cancelled working (kLater): worker finishes");
        expect(pl.counters().wasted == 0 && pl.take(kPageB, out) == Preloader::Take::Prepared &&
                   taken(out) == page_bytes(kPageB, kPage),
               "cancelled working (kLater): adopted read is published and handed out");
        out.reset();

        g_adopt_before_publish = false;
        g_adopt_resume_worker = false;
        expect(pl.claim(kPageB, kSerialNow + 20, true) == Preloader::Enqueued::Queued,
               "cancelled working (enqueue): B queued in upper band");
        expect(eventually([&] { return g_adopt_before_publish.load(); }),
               "cancelled working (enqueue): worker paused reading B");
        pl.cancel_all(kPageD);
        expect(pl.enqueue(kPageB, 2) && pl.pending(kPageB, &was) && was == 2,
               "cancelled working (enqueue): enqueue() adopts cancelled in-flight read despite lower serial");
        g_adopt_resume_worker = true;
        expect(eventually([&] { return pl.idle(); }), "cancelled working (enqueue): worker finishes");
        expect(pl.counters().wasted == 0 && pl.take(kPageB, out) == Preloader::Take::Prepared &&
                   taken(out) == page_bytes(kPageB, kPage),
               "cancelled working (enqueue): adopted read is published and handed out");
        out.reset();
        pl.stop();
    }
    // Finding 6: overflow-free budget sums near SIZE_MAX (reproduces 32-bit 4095 MiB wrap on 64-bit PC).
    {
        const uint64_t MiB = uint64_t(1) << 20;
        expect(!fits_budget(4095 * MiB, 4080 * MiB, 32 * MiB), "fits_budget: 4080 MiB + 32 MiB > 4095 MiB (no 32-bit wrap)");
        expect(fits_budget(4095 * MiB, 4063 * MiB, 32 * MiB), "fits_budget: 4063 MiB + 32 MiB == 4095 MiB");
        expect(!fits_budget(UINT64_MAX - 10, UINT64_MAX - 5, 10), "fits_budget: near UINT64_MAX does not wrap");
        expect(!fits_budget(UINT64_MAX - 10, 100, UINT64_MAX - 50, 100), "fits_budget(3): near UINT64_MAX does not wrap");

        const size_t huge_cap = SIZE_MAX - kPage / 2;
        const size_t huge_main = SIZE_MAX - kPage / 4;  // kPage + huge_main wraps around SIZE_MAX!
        Preloader pl(folder, fixture, huge_cap);
        pl.start();
        pl.enqueue(0, 1);
        expect(eventually([&] { return pl.counters().prepared == 1; }), "overflow: page 0 prepared under huge cap");
        // On the old code, c_.held + main_held_ wrapped past SIZE_MAX to ~3/4 kPage <= huge_cap,
        // dropping nothing and letting the worker keep reading during huge_main!
        pl.begin_main_read(huge_main);
        expect(!pl.pending(0) && pl.counters().main_dropped == 1,
               "overflow: begin_main_read drops prepared page instead of wrapping c_.held + main_held_");
        expect(pl.enqueue(1, 2), "overflow: page 1 queued while huge main read is active");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        expect(pl.counters().prepared == 1 && pl.pending(1),
               "overflow: room_for holds page 1 while huge main read is active (no wrap)");
        pl.end_main_read();
        expect(eventually([&] { return pl.counters().prepared == 2; }),
               "overflow: page 1 is prepared once the main read ends");
        pl.stop();
    }
    // Stopping with work queued and a page being read.
    {
        auto pl = std::make_unique<Preloader>(folder, fixture, 8 * kPage);
        g_read_page.store(-1, std::memory_order_release);
        g_read_block.store(true, std::memory_order_release);
        pl->set_test_read_hook(read_hold_hook);
        pl->start();
        for (int i = 20; i < 25; i++) pl->enqueue(i, 0);
        expect(eventually([&] { return g_read_page.load(std::memory_order_acquire) == 20; }),
               "stop: worker popped page 20 with 4 pages queued");
        std::thread releaser_stop([&] {
            eventually([&] { return pl->counters().cancelled == 4; });
            g_read_block.store(false, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        pl->stop();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        releaser_stop.join();
        expect(ms < 5000 && pl->counters().cancelled == 4 && pl->counters().held == 0,
               "stop cancels the queue, lets the read finish and joins (" + std::to_string(int(ms)) + " ms)");
        expect(!pl->enqueue(25, 0), "a stopped preloader queues nothing");
        pl.reset();
        Preloader never(folder, fixture, kPage);
        expect(!never.enqueue(26, 0), "an unstarted preloader queues nothing");
    }
    // Stress: random enqueues, takes, cancels and ticks against the worker; every handed-out page
    // must be its own bytes, and the books must balance.
    {
        Preloader pl(folder, fixture, 6 * kPage);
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
        expect(eventually([&] { pl.pending_pages(pending); return pl.idle() && pending.empty(); }), "the stress run settles");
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
    // Stale Ready pages older than min_ready_frame are excluded from pending_pages headroom queries,
    // stay available to take() until displaced or ticked out, and refresh their ready frame when adopted.
    {
        Preloader pl(folder, fixture, 4 * kPage);
        pl.start();
        pl.tick(10, 3600, 300);
        expect(pl.claim(0, Preloader::kUpperBand + 1, true) == Preloader::Enqueued::Queued, "stale-headroom: page 0 queued");
        expect(eventually([&] { return pl.counters().prepared == 1; }), "stale-headroom: page 0 prepared at frame 10");
        pl.tick(200, 3600, 300);
        std::vector<int> all_p, fresh_p;
        pl.pending_pages(all_p, Preloader::kUpperBand, 0);
        pl.pending_pages(fresh_p, Preloader::kUpperBand, 81);
        uint64_t s0 = 0, rf0 = 0;
        const bool is_p = pl.pending(0, &s0, &rf0);
        expect(is_p && rf0 == 10 && all_p.size() == 1 && fresh_p.empty(),
               "stale-headroom: page 0 prepared at frame 10 excluded by min_ready_frame=81");
        // Adopting page 0 for a newer trigger refreshes its ready frame to current frame (200).
        expect(pl.claim(0, Preloader::kUpperBand + 2, true) == Preloader::Enqueued::Adopted,
               "stale-headroom: page 0 adopted by newer trigger");
        pl.pending_pages(fresh_p, Preloader::kUpperBand, 81);
        pl.pending(0, &s0, &rf0);
        expect(rf0 == 200 && fresh_p.size() == 1 && fresh_p[0] == 0,
               "stale-headroom: adopting page 0 refreshes ready frame to 200");
        Prepared out;
        expect(pl.take(0, out) == Preloader::Take::Prepared && taken(out) == page_bytes(0, kPage),
               "stale-headroom: page 0 still hands out intact bytes");
        out.reset();
        pl.stop();
    }
    // LZ4 pages: the decoder's bounds, read_page's checks, and the cap.
    lz4_cases(folder);
    // Container offsets, integrity and the I/O gate.
    container_cases();
    gate_race_cases();
    folder.close();
    for (const char* name : {"pages.bin", "headroom.bin", "room.bin", "z0.bin", "z1.bin", "z2.bin", "z3.bin", "z4.bin"})
        DeleteFileA((g_dir + "\\" + name).c_str());
    RemoveDirectoryA(g_dir.c_str());
#endif
    std::printf("%d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

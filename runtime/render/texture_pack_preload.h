// Reading a texture pack's pages ahead of their first draw (render/texture_pack.h, "loading ahead";
// docs/texture-pack.md). One background thread reads each queued page at its offset in a container,
// checks its SHA-256 against the manifest and makes the texels the device uploads (an LZ4 page decoded; on PC, RGBA 4444 expanded to RGBA8 in the same
// buffer), so the main thread only makes the device texture and copies them in. read_page, which
// does that, is the main thread's read too. No engine state: the residency side (texture_pack.cpp)
// decides what to queue and when to cancel, and the unit test
// (tests/core/texture_pack_preload_test.cpp) runs it on its own.
//
// The device. Both threads read the same card, and on a PS Vita a read the main thread needs now
// waited behind read-ahead's. So while the main thread reads (begin_main_io to end_main_io) the worker
// starts no call to the device (a piece of a read): it waits at its
// ReadGate (texture_pack_file.h). A call it had started is marked in flight under the lock
// begin_main_io takes, from before the gate lets it through until it returns, so begin_main_io
// sees it even if the worker was preempted between the gate and the device, and waits for it: the
// main read waits for at most that one call (a piece of up to kReadChunk bytes).
//
// Order. Each queued page carries the serial of the trigger that queued it (a group's first draw, or a
// group the game's code names); a newer trigger is likelier to be what the game draws next. Its pages
// go ahead of every older trigger's in the queue (in the order given within one trigger), and when the
// memory held leaves no room under the cap for its next page, pages prepared for older triggers are
// dropped for it. Serials come in two bands (kUpperBand): what the game draws now (a draw's group, a
// group named for now) above what it expects later (a group named for later). The lower band's prepared
// pages are dropped first, then the oldest made. Pages of one trigger never push each other out: a
// group bigger than the cap waits for draws to take its pages.
//
// Memory. The cap counts heap bytes: every buffer the preloader holds is charged at its capacity from
// the moment it is allocated until it is freed. That covers the buffer being read (it is the texel
// buffer too: RGBA 4444 is expanded in place, so there is no second one), an LZ4 page's compressed
// bytes from their read until they are decoded (a second buffer, `stored` bytes), the prepared pages, the
// pages handed to the main thread until their upload is done and the Prepared lease is reset, and
// the pool: a few buffers kept for reuse, so a scene's burst of pages of the same sizes doesn't
// allocate and free large blocks over and over (the Vita's C heap is 192 MiB, shared with the game).
// Pooled buffers go first when room is needed, at budget pressure, and when unused for a while
// (tick). A pooled buffer is reused only for a page of its exact size, so a prepared page is charged
// its texels' bytes, the measure a trigger's lead counts (texture_pack.cpp, preload_group).
//
// One budget for both threads' reads. A page the main thread reads itself (a miss) is charged to the
// same cap from before its buffers are allocated until they are freed (begin_main_read,
// end_main_read), and comes first: when what the preloader holds leaves no room for it, pooled
// buffers go, then prepared pages (the lower band's first, then the oldest), then the read in progress is waited for and
// dropped if there is still no room. The worker starts no read that doesn't fit beside it. A main
// read bigger than the cap goes ahead alone. So the loader's and the main thread's read buffers
// together hold at most max(cap, the biggest main read: a page's texels and compressed bytes).
//
// Everything else is allocated once, when the preloader is made: one slot per page and a
// queue as long as the pack's pages. So queuing, publishing a prepared page and handing it out never
// allocate, and the overhead is bounded by the pack's page count.
//
// Integrity: a prepared page is only handed out after its bytes matched the manifest's digest, and
// they stay in this object's memory until then. A page whose read or check fails, or whose buffer
// can't be allocated, is dropped here (a cache miss); the main thread then reads it itself, finds the
// same damage and marks it unusable as before, so failures are never decided on the worker alone.
//
// Threads: every method is for one thread (the main thread), and the worker shares only what the
// mutex guards. The worker is a native thread (core/native_thread.h): it never runs managed code,
// and on the Vita it isn't a VM thread. The folder must outlive the preloader (stop() joins the
// worker first), and the preloader must outlive the leases it hands out.
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "core/cond_var.h"
#include "core/native_thread.h"
#include "render/texture_pack_file.h"
#include "core/mutex.h"

namespace radical::render::texture_pack {

// Overflow-free budget checks: true if the sum of terms is <= cap, even near SIZE_MAX on 32-bit
// targets (where budgets up to 4095 MiB are allowed) or near UINT64_MAX.
inline bool fits_budget(uint64_t cap, uint64_t a, uint64_t b) {
    return a <= cap && b <= cap - a;
}
inline bool fits_budget(uint64_t cap, uint64_t a, uint64_t b, uint64_t c) {
    return a <= cap && b <= cap - a && c <= cap - a - b;
}

// A page as it is read (by the preloader, and by read_page on the main thread).
struct PreloadPage {
    int container = 0;    // the PackFolder container that holds it
    uint64_t offset = 0;
    uint32_t bytes = 0;   // the texels in the page's format, as the manifest gives it
    uint32_t stored = 0;  // the stored bytes, as the manifest gives it (`bytes` uncompressed)
    bool lz4 = false;     // they are one LZ4 block that decodes to `bytes` bytes
    uint8_t sha256[32] = {};  // of the stored bytes
    // Expand RGBA 4444 to RGBA8 (each nibble n to n * 17), for a device that has no 4444 format.
    bool expand_rgba4444 = false;
    // The texels' bytes, what a prepared page's buffer holds.
    size_t texel_bytes() const { return size_t(bytes) * (expand_rgba4444 ? 2 : 1); }
    // The second buffer a read takes, from the read until the decode: the compressed bytes.
    size_t packed_bytes() const { return lz4 ? size_t(stored) : 0; }
};

// Time spent reading, hashing and making texels (LZ4 decode and RGBA 4444 expansion).
// Gated time counts how long the worker waited for the main thread's reads.
struct PageTimes {
    double read = 0, hash = 0, decode = 0, gated = 0;
    double total() const { return read + hash + decode; }
};

// Decodes one LZ4 block of `in_size` bytes into `out`, which has `out_size` bytes. True only if the
// block is well formed and decodes to exactly `out_size` bytes. It never reads past `in + in_size`
// nor writes past `out + out_size`, whatever the bytes (the reference library's
// LZ4_decompress_safe). Sizes over INT_MAX are refused.
bool lz4_decode_exact(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size);

// Reads a page from the pack's folder and makes its texels in `texels` (resized to
// pg.texel_bytes()). Reads `stored` bytes at `offset` in the container that the loader
// opened. Its bytes must match the SHA-256, checked before anything decodes them; an LZ4 block must
// decode to exactly `bytes` bytes. `packed` takes an LZ4 page's compressed bytes (left holding them:
// the caller frees it). Invalid, with the reason, for every kind of damage; NoMemory if a buffer
// can't be allocated. `times` gets the read, hash and decode time. `gate`: asked before each
// piece of the read (the worker's, texture_pack_file.h).
ReadResult read_page(const PackFolder& folder, const PreloadPage& pg, std::vector<uint8_t>& texels,
                     std::vector<uint8_t>& packed, std::string& why, PageTimes& times, const ReadGate* gate = nullptr);

// Each nibble n becomes n * 17, the value the GPU reads: `texels` RGBA 4444 texels (GXM's
// U4U4U4U4_ABGR, R in bits 0-3) from `in` to 4 bytes each in `out`.
void expand_rgba4444(const uint8_t* in, size_t texels, uint8_t* out);
// The same in place: `buf` holds `texels` RGBA 4444 texels in its first half and has room for
// 4 bytes a texel; it is expanded from the end, so no texel is overwritten before it is read.
void expand_rgba4444_in_place(uint8_t* buf, size_t texels);

class Preloader;

// The texels of a page the worker prepared, handed to the main thread. Their bytes stay charged to
// the preloader's cap until reset() (or the lease goes), which gives the buffer back to its pool.
class Prepared {
public:
    Prepared() = default;
    ~Prepared() { reset(); }
    Prepared(Prepared&& o) noexcept;
    Prepared& operator=(Prepared&& o) noexcept;
    Prepared(const Prepared&) = delete;
    Prepared& operator=(const Prepared&) = delete;

    const uint8_t* data() const { return buf_.data(); }
    size_t size() const { return buf_.size(); }
    // Where the worker's time for this page went.
    const PageTimes& times() const { return times_; }
    bool empty() const { return owner_ == nullptr; }
    // The upload is done: the buffer goes back.
    void reset();

private:
    friend class Preloader;
    Preloader* owner_ = nullptr;
    std::vector<uint8_t> buf_;
    size_t charge_ = 0;  // what the cap counts for it
    PageTimes times_;
};

class Preloader {
public:
    // pages: the pack's pages, indexed as the manifest indexes them. cap: the most heap bytes the
    // preloader's buffers may hold at once (above). Allocates its slots and queue: may throw
    // std::bad_alloc.
    Preloader(const PackFolder& folder, std::vector<PreloadPage> pages, size_t cap);
    ~Preloader();
    Preloader(const Preloader&) = delete;
    Preloader& operator=(const Preloader&) = delete;

    // Starts the worker. False if the thread can't be made (then nothing is ever prepared).
    bool start();
    // Cancels what is queued, lets the page being read finish, joins the worker, and frees what was
    // prepared and pooled. Leases handed out stay valid. Safe to call twice.
    void stop();

    // PS Vita thread placement: matches other gameplay malloc-calling background workers (Low on Core 2)
    // so Realtime audio output on Core 1 never preempts it while holding newlib's global __malloc_lock
    // and it cannot priority-preempt Core 2 audio workers.
    static constexpr platform::NativeThread::Priority kThreadPriority = platform::NativeThread::Priority::Low;
    static constexpr platform::NativeThread::Affinity kThreadAffinity = platform::NativeThread::Affinity::Core2;

    // Serials at or above this are the upper band: what the game draws now (a draw's group, a group
    // named for now). Below it, the lower band: groups named for later, read behind the upper band's and
    // dropped first when room is short.
    static constexpr uint64_t kUpperBand = uint64_t(1) << 62;

    // Queues a page: ahead of every page of an older trigger, behind those of its own and newer
    // ones. False if it is already queued, being read or prepared, its read takes more than the cap
    // (texels and compressed bytes), or the worker isn't running. Never allocates.
    bool enqueue(int page, uint64_t serial);
    enum class Enqueued {
        No,        // not queued (as enqueue's false), or pending for this trigger or a newer one already
        Queued,    // queued, as enqueue
        Promoted,  // it was queued for an older trigger: moved up to this one's place
        Adopted,   // it was being read or prepared for an older trigger: it is this one's now
    };
    // As enqueue; with `take_over`, a page pending for an older trigger becomes this one's: moved up in
    // the queue, or (being read or prepared) given this serial, so it counts in this trigger's band
    // (pending_pages) and is dropped no sooner than this trigger's own pages. Never allocates.
    Enqueued claim(int page, uint64_t serial, bool take_over);
    // Claims a whole group under one lock and notifies the worker once at the end, so the worker
    // can't wake between two pages of a group and evict a page the group shares before its serial is
    // raised. Never allocates.
    class Batch {
    public:
        explicit Batch(Preloader& preloader);
        ~Batch();
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

        void pending_pages(std::vector<int>& out, uint64_t min_serial = 0, uint64_t min_ready_frame = 0) const;
        bool pending(int page, uint64_t* serial = nullptr, uint64_t* ready_frame = nullptr) const;
        Enqueued claim(int page, uint64_t serial, bool take_over);

    private:
        Preloader& p_;
        std::unique_lock<platform::Mutex> lk_;
        bool notify_ = false;
    };
    // Whether a page is queued, being read or prepared; `serial` gets its trigger's serial.
    bool pending(int page, uint64_t* serial = nullptr, uint64_t* ready_frame = nullptr) const;
    // Nothing queued and nothing being read.
    bool idle() const;
    // Something that budget pressure would cancel or free: queued, being read, prepared or pooled.
    bool has_work() const;
    // The pages queued, being read or prepared (for the budget's reservations), into `out`, which is
    // cleared first; only those of triggers whose serial is at least `min_serial` and (for Ready
    // pages) whose ready frame is at least `min_ready_frame`. Reserve it to the pack's page count
    // and this never allocates.
    void pending_pages(std::vector<int>& out, uint64_t min_serial = 0, uint64_t min_ready_frame = 0) const;

    enum class Take {
        Prepared,  // `out` holds its checked texels
        Waited,    // the worker was reading it: waited for it, and `out` holds its checked texels
        Absent,    // not prepared (never queued, taken off the queue now, or its read failed): read it yourself
    };
    // Called before the page's own read on the main thread: the prepared texels, moved into `out`
    // (any lease `out` held is reset first). A page the worker is reading now is waited for, and its
    // result serves this draw even if budget pressure cancelled it; a queued one is taken off the queue.
    Take take(int page, Prepared& out, double* waited_seconds = nullptr);

    // The main thread is about to read page bytes itself: `bytes`, its texels and compressed bytes.
    // They are charged to the cap until end_main_read(), and the preloader makes room for them
    // first: pooled buffers, then prepared pages (the lower band's first, then the oldest), then it waits for the read in
    // progress and drops it if it must. Queued pages stay queued; the worker reads them once they
    // fit beside the main read. Never allocates. One main read at a time.
    void begin_main_read(size_t bytes);
    void end_main_read();

    // The main thread reads page bytes from the device now (around its read_page, after
    // begin_main_read): the worker starts no call to the device until end_main_io(). Waits for the
    // one call the worker has in flight, if any (a piece of a read), so when it
    // returns the device is the main thread's. The worker takes no lock the main thread holds during
    // its call, so this can't deadlock. With yielding off it never waits.
    void begin_main_io();
    void end_main_io();
    // Whether the worker gives way to the main thread's reads (on by default). Off, both read at
    // once, as before; for comparisons (RADICAL_TEXTURE_PACK_YIELD=0).
    void set_yield(bool on);

    // Budget pressure: every queued page is cancelled and every prepared one dropped, except `keep`'s
    // (the page the main thread is loading now), if it is prepared or being read. The pool is freed.
    void cancel_all(int keep = -1);
    // A frame boundary: prepared pages that have waited more than `stale_after` frames since they
    // were made are dropped, so a scene the game left doesn't hold the memory for good; pooled
    // buffers unused for more than `pool_after` frames are freed.
    void tick(uint64_t frame, uint64_t stale_after, uint64_t pool_after);

    struct Counters {
        uint64_t queued = 0;     // pages enqueued
        uint64_t promoted = 0;   // queued pages moved up for a newer trigger (claim)
        uint64_t adopted = 0;    // pages being read or prepared that a newer trigger took over (claim)
        uint64_t prepared = 0;   // read and checked by the worker
        uint64_t failed = 0;     // the worker's read, check or allocation failed (the main thread reads those itself)
        uint64_t taken = 0;      // handed to the main thread (Prepared or Waited)
        uint64_t waited = 0;     // of those, waited for while the worker read them
        uint64_t reclaimed = 0;  // of those, cancelled while being read and claimed back by the draw that waited
        uint64_t taken_over = 0; // queued, taken off the queue by the main thread, which read them itself
        uint64_t cancelled = 0;  // queued, cancelled before the worker read them
        uint64_t wasted = 0;     // prepared (or being prepared) and dropped unused: cancelled, stale or replaced
        uint64_t replaced = 0;   // of those, dropped for a newer trigger's page
        uint64_t wasted_bytes = 0;
        uint64_t pool_reuses = 0;  // reads into a pooled buffer instead of a new one
        double worker_seconds = 0;  // the worker's reading, checking, decoding and expanding
        double worker_read_seconds = 0, worker_hash_seconds = 0, worker_decode_seconds = 0;  // of it
        double wait_seconds = 0;    // the main thread's waits in take()
        size_t held = 0;            // heap bytes charged now: being read, prepared, leased and pooled
        size_t leased = 0;          // of those, handed out and not yet given back
        size_t pooled = 0;          // of those, in the pool
        size_t peak_held = 0;
        // A main-thread read in progress (begin_main_read), and the most it and the preloader's
        // buffers held together.
        size_t main_held = 0;
        size_t peak_with_main = 0;
        uint64_t main_reads = 0;         // main-thread reads charged to the cap
        uint64_t main_yields = 0;        // of those, ones read-ahead gave way to (pool freed, pages dropped, a read waited for)
        uint64_t main_dropped = 0;       // prepared pages dropped for them (counted as wasted too)
        uint64_t main_drains = 0;        // reads in progress waited for
        double main_drain_seconds = 0;   // and the main thread's time waiting
        uint64_t worker_gated = 0;       // pieces of the worker's reads held back while the main thread read
        double worker_gated_seconds = 0; // and the time they waited (not in worker_seconds)
        uint64_t main_io = 0;            // main-thread reads (begin_main_io)
        uint64_t main_io_waited = 0;     // of those, ones that waited for a call the worker had in flight
        double main_io_wait_seconds = 0; // and the main thread's time waiting
    };
    Counters counters() const;
    size_t cap() const { return cap_; }

    // For the tests: the worker sleeps this long before each read, so a test can catch it reading.
    void set_test_delay_ms(int ms);
    // For the tests: while paused, the worker starts no read (queued pages stay queued).
    void set_test_paused(bool paused);
    // For the tests: called on the worker just before it calls read_page for `page`, outside the lock.
    void set_test_read_hook(void (*hook)(int page));
    // For the tests: returns the page currently claimed by a waiting take() call (-1 if none).
    int test_claimed() const;
    // For the tests: called on the worker just before (true) and after (false) it publishes a page it
    // read and checked, outside the lock. A test makes allocation fail in between.
    void set_test_publish_hook(void (*hook)(bool before));
    // For the tests: called on the worker each time its gate lets a call through, inside the call
    // (marked in flight), before it reaches the device. A test blocks there to stand for a worker
    // preempted between the gate and the device.
    void set_test_io_hook(void (*hook)());

private:
    friend class Prepared;
    friend class Batch;
    enum class State : uint8_t { Idle, Queued, Working, Ready };
    // The worker's gate: it waits while the main thread reads, and marks its call in flight.
    struct Gate : ReadGate {
        Preloader* owner = nullptr;
        void enter() const override;
        void leave() const override;
    };
    struct Slot {
        PreloadPage page;
        State state = State::Idle;
        std::vector<uint8_t> texels;  // Ready: the checked texels
        size_t cost = 0;              // Ready: the buffer's charge (its capacity)
        uint64_t serial = 0;          // the trigger that queued it
        uint64_t frame = 0;           // Ready: the tick() frame when it was made
        uint64_t order = 0;           // Ready: when it was made, among all prepared pages
        PageTimes times;              // Ready: the worker's time for it
    };
    struct Pooled {
        std::vector<uint8_t> buf;
        uint64_t frame = 0;  // the tick() frame when it came back
    };
    static constexpr size_t kPoolBuffers = 8;

    void run();
    // Gives back a buffer charged `charge`: into the pool if it has a place, where its capacity stays
    // charged, else freed. The lock is held.
    void give_back(std::vector<uint8_t>&& buf, size_t charge);
    void free_pool();                  // the lock is held
    void drop(int page);               // a Ready page, as wasted; the lock is held
    void remove_ready(int page);       // from ready_; the lock is held
    // Makes room for a texel buffer of `need` bytes and a compressed one of `extra` bytes for a page
    // of trigger `serial`: the texel buffer pooled if one is exactly that big (taken into `reuse`), and
    // room under the cap for the rest, beside a main-thread read: freeing the other pooled buffers, then
    // pages prepared for older triggers (first_to_drop). False (a pooled buffer still taken goes back) if
    // there isn't. The lock is held.
    bool room_for(size_t need, size_t extra, uint64_t serial, std::vector<uint8_t>& reuse, bool& reused);
    // The prepared page to drop first among those of triggers below `below` (none claimed by a draw): the
    // lower band's before the upper band's, then the oldest made; -1 if none. The lock is held.
    int first_to_drop(uint64_t below) const;
    void returned(std::vector<uint8_t>&& buf, size_t charge);  // a lease's buffer, from Prepared::reset
    Enqueued claim_locked(int page, uint64_t serial, bool take_over, bool& should_notify);
    bool working_dropped_locked(int page) const { return page >= 0 && working_ == page && drop_working_ && claimed_ != page; }
    bool pending_locked(int page, uint64_t* serial, uint64_t* ready_frame = nullptr) const;
    void pending_pages_locked(std::vector<int>& out, uint64_t min_serial, uint64_t min_ready_frame = 0) const;

    const PackFolder& folder_;
    const size_t cap_;
    mutable platform::Mutex mu_;
    platform::CondVar work_cv_, done_cv_, io_cv_;
    Gate gate_;
    bool main_io_ = false;    // the main thread is reading (begin_main_io)
    bool worker_io_ = false;  // the worker has a call to the device in flight (Gate::enter to leave)
    bool yield_ = true;
    std::vector<Slot> slots_;
    std::vector<int> queue_;  // newest trigger first; capacity: the pack's pages
    std::vector<int> ready_;  // Ready pages; capacity: the pack's pages
    std::vector<Pooled> pool_;  // capacity kPoolBuffers
    int working_ = -1;            // the page being read
    bool drop_working_ = false;   // cancelled while being read: dropped when done, unless a draw claims it
    int claimed_ = -1;            // the page a draw waits for: kept when cancelled, and not dropped until taken
    size_t main_held_ = 0;        // a main-thread read's bytes (begin_main_read): charged beside held
    bool stop_ = false;
    bool started_ = false;
    uint64_t frame_ = 0;
    uint64_t made_ = 0;
    int test_delay_ms_ = 0;
    bool test_paused_ = false;
    void (*test_read_hook_)(int) = nullptr;
    void (*test_publish_hook_)(bool) = nullptr;
    void (*test_io_hook_)() = nullptr;
    Counters c_;
    platform::NativeThread thread_;
};

}  // namespace radical::render::texture_pack

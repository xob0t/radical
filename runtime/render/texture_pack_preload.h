// Reading a texture pack's pages ahead of their first draw (render/texture_pack.h, "loading ahead";
// docs/texture-pack.md). One background thread reads each queued page through the pack's folder,
// checks its SHA-256 against the manifest and makes the texels the device uploads (on PC, RGBA 4444
// expanded to RGBA8 in the same buffer), so the main thread only makes the device texture and copies
// them in. No engine state: the residency side (texture_pack.cpp) decides what to queue and when to
// cancel, and the unit test (tests/core/texture_pack_preload_test.cpp) runs it on its own.
//
// Order. Each queued page carries the serial of the trigger that queued it (a group's first draw); a
// newer trigger is likelier to be what the game draws next. Its pages go ahead of every older
// trigger's in the queue (in the order given within one trigger), and when the memory held leaves no
// room under the cap for its next page, the oldest pages prepared for an older trigger are dropped
// for it. Pages of one trigger never push each other out: a group bigger than the cap waits for
// draws to take its pages.
//
// Memory. The cap counts heap bytes: every buffer the preloader holds is charged at its capacity from
// the moment it is allocated until it is freed. That covers the buffer being read (it is the texel
// buffer too: RGBA 4444 is expanded in place, so there is no second one), the prepared pages, the
// pages handed to the main thread until their upload is done and the Prepared lease is reset, and
// the pool: a few buffers kept for reuse, so a scene's burst of pages of the same sizes doesn't
// allocate and free large blocks over and over (the Vita's C heap is 192 MiB, shared with the game).
// Pooled buffers go first when room is needed, at budget pressure, and when unused for a while
// (tick). Everything else is allocated once, when the preloader is made: one slot per page and a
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

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "core/native_thread.h"
#include "render/texture_pack_file.h"

namespace radical::render::texture_pack {

// A page as the preloader reads it.
struct PreloadPage {
    std::string file;
    uint32_t bytes = 0;  // the file's size, as the manifest gives it
    uint8_t sha256[32] = {};
    // Expand RGBA 4444 to RGBA8 (each nibble n to n * 17), for a device that has no 4444 format.
    bool expand_rgba4444 = false;
    // The texels' bytes, what a prepared page's buffer holds.
    size_t texel_bytes() const { return size_t(bytes) * (expand_rgba4444 ? 2 : 1); }
};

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
    bool empty() const { return owner_ == nullptr; }
    // The upload is done: the buffer goes back.
    void reset();

private:
    friend class Preloader;
    Preloader* owner_ = nullptr;
    std::vector<uint8_t> buf_;
    size_t charge_ = 0;  // what the cap counts for it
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

    // Queues a page: ahead of every page of an older trigger, behind those of its own and newer
    // ones. False if it is already queued, being read or prepared, has more texel bytes than the cap,
    // or the worker isn't running. Never allocates.
    bool enqueue(int page, uint64_t serial);
    // Whether a page is queued, being read or prepared.
    bool pending(int page) const;
    // Nothing queued and nothing being read.
    bool idle() const;
    // Something that budget pressure would cancel or free: queued, being read, prepared or pooled.
    bool has_work() const;
    // The pages queued, being read or prepared (for the budget's reservations), into `out`, which is
    // cleared first. Reserve it to the pack's page count and this never allocates.
    void pending_pages(std::vector<int>& out) const;

    enum class Take {
        Prepared,  // `out` holds its checked texels
        Waited,    // the worker was reading it: waited for it, and `out` holds its checked texels
        Absent,    // not prepared (never queued, taken off the queue now, or its read failed): read it yourself
    };
    // Called before the page's own read on the main thread: the prepared texels, moved into `out`
    // (any lease `out` held is reset first). A page the worker is reading now is waited for, and its
    // result serves this draw even if budget pressure cancelled it; a queued one is taken off the queue.
    Take take(int page, Prepared& out, double* waited_seconds = nullptr);

    // Budget pressure: every queued page is cancelled and every prepared one dropped, except `keep`'s
    // (the page the main thread is loading now), if it is prepared or being read. The pool is freed.
    void cancel_all(int keep = -1);
    // A frame boundary: prepared pages that have waited more than `stale_after` frames since they
    // were made are dropped, so a scene the game left doesn't hold the memory for good; pooled
    // buffers unused for more than `pool_after` frames are freed.
    void tick(uint64_t frame, uint64_t stale_after, uint64_t pool_after);

    struct Counters {
        uint64_t queued = 0;     // pages enqueued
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
        double worker_seconds = 0;  // the worker's reading, checking and expanding
        double wait_seconds = 0;    // the main thread's waits in take()
        size_t held = 0;            // heap bytes charged now: being read, prepared, leased and pooled
        size_t leased = 0;          // of those, handed out and not yet given back
        size_t pooled = 0;          // of those, in the pool
        size_t peak_held = 0;
    };
    Counters counters() const;
    size_t cap() const { return cap_; }

    // For the tests: the worker sleeps this long before each read, so a test can catch it reading.
    void set_test_delay_ms(int ms);
    // For the tests: called on the worker just before (true) and after (false) it publishes a page it
    // read and checked, outside the lock. A test makes allocation fail in between.
    void set_test_publish_hook(void (*hook)(bool before));

private:
    friend class Prepared;
    enum class State : uint8_t { Idle, Queued, Working, Ready };
    struct Slot {
        PreloadPage page;
        State state = State::Idle;
        std::vector<uint8_t> texels;  // Ready: the checked texels
        size_t cost = 0;              // Ready: the buffer's charge (its capacity)
        uint64_t serial = 0;          // the trigger that queued it
        uint64_t frame = 0;           // Ready: the tick() frame when it was made
        uint64_t order = 0;           // Ready: when it was made, among all prepared pages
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
    // Makes room for a buffer of `need` bytes for a page of trigger `serial`: a pooled buffer that
    // big (taken into `reuse`), or room under the cap, freeing pooled buffers and then pages prepared
    // for older triggers, oldest first. False if neither. The lock is held.
    bool room_for(size_t need, uint64_t serial, std::vector<uint8_t>& reuse, bool& reused);
    void returned(std::vector<uint8_t>&& buf, size_t charge);  // a lease's buffer, from Prepared::reset

    const PackFolder& folder_;
    const size_t cap_;
    mutable std::mutex mu_;
    std::condition_variable work_cv_, done_cv_;
    std::vector<Slot> slots_;
    std::vector<int> queue_;  // newest trigger first; capacity: the pack's pages
    std::vector<int> ready_;  // Ready pages; capacity: the pack's pages
    std::vector<Pooled> pool_;  // capacity kPoolBuffers
    int working_ = -1;            // the page being read
    bool drop_working_ = false;   // cancelled while being read: dropped when done, unless a draw claims it
    int claimed_ = -1;            // the page a draw waits for: kept when cancelled, and not dropped until taken
    bool stop_ = false;
    bool started_ = false;
    uint64_t frame_ = 0;
    uint64_t made_ = 0;
    int test_delay_ms_ = 0;
    void (*test_publish_hook_)(bool) = nullptr;
    Counters c_;
    platform::NativeThread thread_;
};

}  // namespace radical::render::texture_pack

// Reading a texture pack's pages ahead of their first draw (render/texture_pack.h, "loading ahead";
// docs/texture-pack.md). One background thread reads each queued page through the pack's folder,
// checks its SHA-256 against the manifest and makes the texels the device uploads (on PC, RGBA 4444
// expanded to RGBA8), so the main thread only makes the device texture and copies them in. No
// engine state: the residency side (texture_pack.cpp) decides what to queue and when to cancel, and
// the unit test (tests/core/texture_pack_preload_test.cpp) runs it on its own.
//
// Order and memory. Each queued page carries the serial of the trigger that queued it (a group's
// first draw); a newer trigger is likelier to be what the game draws next. Its pages go ahead of
// every older trigger's in the queue (in the order given within one trigger), and when the pages
// prepared so far leave no room under the cap for its next page, the oldest pages prepared for an
// older trigger are dropped for it. Pages of one trigger never push each other out: a group bigger
// than the cap waits for draws to take its pages.
//
// Integrity: a prepared page is only handed out after its bytes matched the digest it was queued
// with, and they stay in this object's memory until then. A page whose read or check fails is
// dropped here; the main thread then reads it itself, finds the same damage and marks it unusable
// as before, so failures are never decided on the worker alone.
//
// Thread safety: every method is for one thread (the main thread), and the worker shares only what
// the mutex guards. The folder must outlive the preloader (stop() joins the worker first).
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "render/texture_pack_file.h"

namespace radical::render::texture_pack {

struct PreloadJob {
    int page = -1;
    std::string file;
    uint32_t bytes = 0;            // the file's size, as the manifest gives it
    uint8_t sha256[32] = {};
    // Expand RGBA 4444 to RGBA8 (each nibble n to n * 17), for a device that has no 4444 format.
    bool expand_rgba4444 = false;
    uint64_t serial = 0;           // the trigger that queued it: higher is newer
};

// Each nibble n becomes n * 17, the value the GPU reads: `texels` RGBA 4444 texels (GXM's
// U4U4U4U4_ABGR, R in bits 0-3) from `in` to 4 bytes each in `out`.
void expand_rgba4444(const uint8_t* in, size_t texels, uint8_t* out);

class Preloader {
public:
    // cap: the most page-file bytes the prepared pages, and the page being read, may come to at once.
    // The memory is that, or twice that where RGBA 4444 is expanded.
    Preloader(const PackFolder& folder, size_t cap);
    ~Preloader();
    Preloader(const Preloader&) = delete;
    Preloader& operator=(const Preloader&) = delete;

    // Starts the worker. False if the thread can't be made (then nothing is ever prepared).
    bool start();
    // Cancels what is queued, lets the page being read finish, joins the worker, and drops what was
    // prepared. Safe to call twice.
    void stop();

    // Queues a page: ahead of every page of an older trigger, behind those of its own and newer
    // ones. False if it is already queued, being read or prepared, or is bigger than the cap.
    bool enqueue(const PreloadJob& job);
    // Whether a page is queued, being read or prepared.
    bool pending(int page) const;
    // Nothing queued and nothing being read.
    bool idle() const;
    // The pages queued, being read or prepared (for the budget's reservations).
    std::vector<int> pending_pages() const;

    enum class Take {
        Prepared,  // `out` holds its checked texels
        Waited,    // the worker was reading it: waited for it, and `out` holds its checked texels
        Absent,    // not prepared (never queued, taken off the queue now, or its read failed): read it yourself
    };
    // Called before the page's own read on the main thread: the prepared texels, moved out. A page
    // the worker is reading now is waited for; a queued one is taken off the queue.
    Take take(int page, std::vector<uint8_t>& out, double* waited_seconds = nullptr);

    // Budget pressure: every queued page is cancelled and every prepared one dropped, except `keep`'s
    // (the page the main thread is loading now), if it is prepared or being read.
    void cancel_all(int keep = -1);
    // A frame boundary: prepared pages that have waited more than `stale_after` frames since they
    // were made are dropped, so a scene the game left doesn't hold the memory for good.
    void tick(uint64_t frame, uint64_t stale_after);

    struct Counters {
        uint64_t queued = 0;     // pages enqueued
        uint64_t prepared = 0;   // read and checked by the worker
        uint64_t failed = 0;     // the worker's read or check failed (the main thread reads those itself)
        uint64_t taken = 0;      // handed to the main thread (Prepared or Waited)
        uint64_t waited = 0;     // of those, waited for while the worker read them
        uint64_t taken_over = 0; // queued, taken off the queue by the main thread, which read them itself
        uint64_t cancelled = 0;  // queued, cancelled before the worker read them
        uint64_t wasted = 0;     // prepared (or being prepared) and dropped unused: cancelled, stale or replaced
        uint64_t replaced = 0;   // of those, dropped for a newer trigger's page
        uint64_t wasted_bytes = 0;
        double worker_seconds = 0;  // the worker's reading, checking and expanding
        double wait_seconds = 0;    // the main thread's waits in take()
        size_t held = 0;            // page-file bytes prepared or being read, now
        size_t peak_held = 0;
    };
    Counters counters() const;

    // For the tests: the worker sleeps this long before each read, so a test can catch it reading.
    void set_test_delay_ms(int ms);

private:
    struct Ready {
        std::vector<uint8_t> texels;
        size_t cost = 0;     // the page's file bytes, as held counts it
        uint64_t serial = 0;
        uint64_t frame = 0;  // the tick() frame when it was made
        uint64_t order = 0;  // when it was made, among all prepared pages
    };
    void run();
    void drop(std::unordered_map<int, Ready>::iterator it);  // as wasted; the lock is held
    // Drops pages prepared for triggers older than `serial`, oldest first, until `need` more bytes
    // fit the cap; false if they don't. The lock is held.
    bool room_for(size_t need, uint64_t serial);

    const PackFolder& folder_;
    const size_t cap_;
    mutable std::mutex mu_;
    std::condition_variable work_cv_, done_cv_;
    std::deque<PreloadJob> queue_;
    std::unordered_map<int, Ready> ready_;
    int working_ = -1;            // the page being read
    bool drop_working_ = false;   // cancelled while being read: dropped when done
    bool stop_ = false;
    uint64_t frame_ = 0;
    uint64_t made_ = 0;
    int test_delay_ms_ = 0;
    Counters c_;
    std::thread thread_;
};

}  // namespace radical::render::texture_pack

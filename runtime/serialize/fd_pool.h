// A cap on the file descriptors the loader's files keep open, for a platform that gives a process few (the Vita).
//
// The asset database keeps every serialized file and stream of the game for the whole run, a hundred and more in a
// large game. The Vita gives a process far fewer descriptors: past them sceIoOpen fails (0x80010018, EMFILE) for
// everything the process opens, the shader compiler's module and the run's own files included. So a file here holds
// its path and has a descriptor only while it is among the most recently read; the least recently used idle one is
// closed to open another, and a file opens again when it is next read.
//
// The budget is shared with the descriptors other code holds through external_opened() (the game's own streams, the
// texture pack's container): those shrink what the loader may keep. Opens the pool doesn't know about (a module the
// system loads, the log) can still take the last descriptors, so an open that fails with EMFILE gives back one of the
// pool's idle descriptors and tries again, and the pool keeps below the count it held then until something is given
// back. shed() lets other code do the same after its own EMFILE.
//
// Thread-safe. A descriptor a read is using is never closed under it, and two reads of one closed file open it once.
// When every descriptor of the budget is in use, a read waits for one to be released; reads don't nest, so a reader
// never holds one descriptor while it waits for another.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace radical::serialize {

class FdPool {
public:
    // A descriptor (>= 0) or a negative error. `reopen` is false for a file's first open.
    using OpenFn = std::function<int(const std::string& path, bool reopen)>;
    using CloseFn = std::function<void(int)>;

    struct Slot {
        std::string path;
        int fd = -1;
        int busy = 0;          // reads using fd
        bool opening = false;  // a read is opening fd (outside the lock)
        uint64_t used = 0;
        uint64_t opens = 0;    // successful opens of this file
    };

    struct Stats {
        size_t open = 0;          // the pool's descriptors now
        size_t external = 0;      // descriptors other code reported holding
        size_t peak = 0;          // most the pool held at once
        uint64_t opens = 0;       // first opens
        uint64_t reopens = 0;     // opens of a file whose descriptor had been closed for another's
        uint64_t evictions = 0;   // descriptors closed to make room
        uint64_t emfile = 0;      // opens that failed for want of a descriptor (then retried)
        uint64_t waits = 0;       // reads that waited for a descriptor to be released
        size_t ceiling = 0;       // the count EMFILE last held the pool to (0: none)
    };

    // `too_many` is the error an open returns when the process has no descriptor left (EMFILE); 0 for none.
    FdPool(size_t cap, OpenFn open, CloseFn close, int too_many = 0)
        : cap_(cap ? cap : 1), too_many_(too_many), open_(std::move(open)), close_(std::move(close)) {}

    // A slot for path with no descriptor yet; acquire() opens it.
    Slot* add(std::string path) {
        std::lock_guard<std::mutex> lk(m_);
        slots_.push_back(Slot{});
        Slot* s = &slots_.back();
        s->path = std::move(path);
        return s;
    }

    // Forgets the slot and closes its descriptor. No read may be using it.
    void remove(Slot* s) {
        int fd = -1;
        {
            std::lock_guard<std::mutex> lk(m_);
            for (auto it = slots_.begin(); it != slots_.end(); ++it) {
                if (&*it != s) continue;
                fd = it->fd;
                if (fd >= 0) open_count_--;
                slots_.erase(it);
                break;
            }
        }
        if (fd >= 0) close_(fd);
        cv_.notify_all();
    }

    // The descriptor to read the slot's file with, opened if it was closed; release() once the read is done.
    // A negative value is the open's error (nothing to release then).
    int acquire(Slot* s) {
        for (int attempt = 0;; attempt++) {
            std::vector<int> victims;
            bool reopen;
            {
                std::unique_lock<std::mutex> lk(m_);
                for (;;) {
                    while (s->opening) cv_.wait(lk);
                    s->used = ++tick_;
                    if (s->fd >= 0) {
                        s->busy++;
                        return s->fd;
                    }
                    if (make_room_locked(s, victims)) break;
                    // Every descriptor of the budget is in use: wait for a release. A descriptor that is closing
                    // must be closed before waiting, or a waiter could hold the last one.
                    if (!victims.empty()) {
                        lk.unlock();
                        for (int v : victims) close_(v);
                        victims.clear();
                        lk.lock();
                        continue;
                    }
                    stats_.waits++;
                    cv_.wait(lk);
                }
                s->opening = true;
                open_count_++;  // reserved for this open
                reopen = s->opens > 0;
            }
            for (int v : victims) close_(v);
            int fd = open_(s->path, reopen);
            bool retry = false;
            {
                std::unique_lock<std::mutex> lk(m_);
                s->opening = false;
                if (fd >= 0) {
                    s->fd = fd;
                    s->busy++;
                    s->opens++;
                    if (open_count_ > stats_.peak) stats_.peak = open_count_;
                    if (reopen) stats_.reopens++;
                    else stats_.opens++;
                    if (ceiling_ && ++opens_since_ceiling_ >= kCeilingProbe) {  // probe for descriptors given back
                        ceiling_++;
                        opens_since_ceiling_ = 0;
                    }
                } else {
                    open_count_--;
                    if (too_many_ && fd == too_many_ && attempt < kMaxEmfileAttempts) {
                        // Someone outside the pool holds the rest: keep below what the pool held, and free one.
                        stats_.emfile++;
                        ceiling_ = open_count_ ? open_count_ : 1;
                        opens_since_ceiling_ = 0;
                        std::vector<int> shed;
                        if (evict_one_locked(nullptr, shed)) {
                            lk.unlock();
                            for (int v : shed) close_(v);
                            lk.lock();
                        } else if (open_count_ > 0) {
                            stats_.waits++;
                            cv_.wait_for(lk, std::chrono::milliseconds(50));  // all busy: one is released soon
                        } else {
                            lk.unlock();  // the pool holds none: wait for whoever does to give one back
                            std::this_thread::sleep_for(std::chrono::milliseconds(attempt < 8 ? 5 : 50));
                            lk.lock();
                        }
                        retry = true;
                    }
                }
            }
            cv_.notify_all();
            if (!retry) return fd;
        }
    }

    void release(Slot* s) {
        bool idle;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (s->busy > 0) s->busy--;
            idle = s->busy == 0;
        }
        if (idle) cv_.notify_all();
    }

    // Closes the least recently read idle descriptor, for an open outside the pool that failed with EMFILE.
    // False if every descriptor of the pool is in use (or it has none).
    bool shed() {
        std::vector<int> victims;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!evict_one_locked(nullptr, victims)) return false;
            ceiling_ = open_count_ ? open_count_ : 1;
            opens_since_ceiling_ = 0;
        }
        for (int v : victims) close_(v);
        return true;
    }

    // Another subsystem opened (or closed) a descriptor that should come out of the pool's budget.
    void external_opened() {
        std::vector<int> victims;
        {
            std::lock_guard<std::mutex> lk(m_);
            external_++;
            while (open_count_ > limit_locked() && evict_one_locked(nullptr, victims)) {}
        }
        for (int v : victims) close_(v);
    }
    void external_closed() {
        {
            std::lock_guard<std::mutex> lk(m_);
            if (external_ > 0) external_--;
            ceiling_ = 0;  // a descriptor came back: whatever EMFILE taught may be stale
        }
        cv_.notify_all();
    }

    Stats stats() const {
        std::lock_guard<std::mutex> lk(m_);
        Stats s = stats_;
        s.open = open_count_;
        s.external = external_;
        s.ceiling = ceiling_;
        return s;
    }
    size_t open_count() const {
        std::lock_guard<std::mutex> lk(m_);
        return open_count_;
    }
    uint64_t reopens() const { return stats().reopens; }
    size_t cap() const { return cap_; }
    // The slots' paths with their opens, most opened first (for a report).
    std::vector<std::pair<std::string, uint64_t>> opens_by_file(size_t n) const {
        std::vector<std::pair<std::string, uint64_t>> out;
        {
            std::lock_guard<std::mutex> lk(m_);
            for (const Slot& s : slots_)
                if (s.opens > 1) out.emplace_back(s.path, s.opens);
        }
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        if (out.size() > n) out.resize(n);
        return out;
    }

private:
    static constexpr int kMaxEmfileAttempts = 64;
    static constexpr uint64_t kCeilingProbe = 64;

    // What the pool may hold now: the cap less what others hold, and below the last EMFILE's count. At least 1.
    size_t limit_locked() const {
        size_t lim = cap_ > external_ ? cap_ - external_ : 1;
        if (ceiling_ && ceiling_ < lim) lim = ceiling_;
        return lim ? lim : 1;
    }
    // Room for one more descriptor, closing idle ones (into victims) as needed. False if every one is in use.
    bool make_room_locked(const Slot* keep, std::vector<int>& victims) {
        while (open_count_ >= limit_locked()) {
            if (open_count_ == 0) return true;  // the pool holds none: try, and let EMFILE say if it's out
            if (!evict_one_locked(keep, victims)) return false;
        }
        return true;
    }
    // Takes the least recently used idle descriptor other than keep's.
    bool evict_one_locked(const Slot* keep, std::vector<int>& victims) {
        Slot* lru = nullptr;
        for (Slot& c : slots_)
            if (&c != keep && c.fd >= 0 && c.busy == 0 && !c.opening && (!lru || c.used < lru->used)) lru = &c;
        if (!lru) return false;
        victims.push_back(lru->fd);
        lru->fd = -1;
        open_count_--;
        stats_.evictions++;
        return true;
    }

    const size_t cap_;
    const int too_many_;
    OpenFn open_;
    CloseFn close_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::list<Slot> slots_;  // stable addresses
    size_t open_count_ = 0;
    size_t external_ = 0;
    size_t ceiling_ = 0;
    uint64_t opens_since_ceiling_ = 0;
    uint64_t tick_ = 0;
    Stats stats_;
};

}  // namespace radical::serialize

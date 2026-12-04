// A cap on the file descriptors the loader's files keep open, for a platform that gives a process few (the Vita).
//
// The asset database keeps every serialized file and stream of the game for the whole run, a hundred and more in a
// large game. The Vita gives a process far fewer descriptors: past them sceIoOpen fails (0x80010018, EMFILE) for
// everything the process opens, the shader compiler's module and the run's own files included. So a file here holds
// its path and has a descriptor only while it is among the `cap` most recently read; the least recently used idle
// one is closed to open another, and a file opens again when it is next read.
//
// Thread-safe. A descriptor a read is using is never closed under it, and two reads of one closed file open it once.
// When every open descriptor is in use, a read opens one past the cap rather than wait.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace radical::serialize {

class FdPool {
public:
    using OpenFn = std::function<int(const std::string&)>;  // a descriptor (>= 0) or a negative error
    using CloseFn = std::function<void(int)>;

    struct Slot {
        std::string path;
        int fd = -1;
        int busy = 0;         // reads using fd
        bool opening = false;  // a read is opening fd (outside the lock)
        uint64_t used = 0;
    };

    FdPool(size_t cap, OpenFn open, CloseFn close) : cap_(cap ? cap : 1), open_(std::move(open)), close_(std::move(close)) {}

    // A slot for path holding fd, a descriptor just opened (counted against the cap: idle ones may close for it).
    Slot* add(std::string path, int fd) {
        std::vector<int> victims;
        Slot* s;
        {
            std::lock_guard<std::mutex> lk(m_);
            slots_.push_back(Slot{});
            s = &slots_.back();
            s->path = std::move(path);
            s->fd = fd;
            s->used = ++tick_;
            if (fd >= 0) {
                open_count_++;
                evict_locked(s, victims);
            }
        }
        for (int v : victims) close_(v);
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
    }

    // The descriptor to read the slot's file with, opened if it was closed; release() once the read is done.
    // A negative value is the open's error (nothing to release then).
    int acquire(Slot* s) {
        std::vector<int> victims;
        {
            std::unique_lock<std::mutex> lk(m_);
            while (s->opening) cv_.wait(lk);
            s->used = ++tick_;
            if (s->fd >= 0) {
                s->busy++;
                return s->fd;
            }
            s->opening = true;
            open_count_++;  // reserved for this open
            evict_locked(s, victims);
        }
        for (int v : victims) close_(v);
        int fd = open_(s->path);
        {
            std::lock_guard<std::mutex> lk(m_);
            s->opening = false;
            if (fd >= 0) {
                s->fd = fd;
                s->busy++;
                reopens_++;
            } else {
                open_count_--;
            }
        }
        cv_.notify_all();
        return fd;
    }

    void release(Slot* s) {
        std::lock_guard<std::mutex> lk(m_);
        if (s->busy > 0) s->busy--;
    }

    size_t open_count() const {
        std::lock_guard<std::mutex> lk(m_);
        return open_count_;
    }
    // Opens after the first: how often a file's descriptor had been closed for another's.
    uint64_t reopens() const {
        std::lock_guard<std::mutex> lk(m_);
        return reopens_;
    }
    size_t cap() const { return cap_; }

private:
    // Takes descriptors of idle slots other than keep, least recently used first, until the count is within the cap.
    void evict_locked(const Slot* keep, std::vector<int>& victims) {
        while (open_count_ > cap_) {
            Slot* lru = nullptr;
            for (Slot& c : slots_)
                if (&c != keep && c.fd >= 0 && c.busy == 0 && !c.opening && (!lru || c.used < lru->used)) lru = &c;
            if (!lru) return;  // all in use: past the cap until one is released
            victims.push_back(lru->fd);
            lru->fd = -1;
            open_count_--;
        }
    }

    const size_t cap_;
    OpenFn open_;
    CloseFn close_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::list<Slot> slots_;  // stable addresses
    size_t open_count_ = 0;
    uint64_t tick_ = 0;
    uint64_t reopens_ = 0;
};

}  // namespace radical::serialize

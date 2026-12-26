#include "render/ring_space.h"

#include <algorithm>

namespace radical::render {

size_t RingSpace::contiguous_free() const {
    if (!live_) return cap_;  // place() resets the head on an empty ring.
    const size_t free = cap_ - live_;
    const size_t tail = std::min(free, cap_ - head_);
    return std::max(tail, free - tail);
}

size_t RingSpace::place(size_t bytes, RingFences& fences) {
    if (bytes == 0 || bytes > cap_) return kNoRoom;
    for (;;) {
        if (live_ == 0) head_ = 0;  // nothing held: start at the beginning
        // The rest of the buffer is skipped when it is too short; it counts as written, so it is held until the range
        // that skipped it is free.
        const bool wrap = head_ + bytes > cap_;
        const size_t skip = wrap ? cap_ - head_ : 0;
        if (live_ + skip + bytes <= cap_) {
            const size_t at = wrap ? 0 : head_;
            head_ = at + bytes;
            live_ += skip + bytes;
            open_ += skip + bytes;
            return at;
        }
        if (closed_.empty()) return kNoRoom;  // the open range fills the ring
        const Range r = closed_.front();
        if (!fences.done(r.fence)) {
            waits_++;
            if (!fences.wait(r.fence)) return kNoRoom;
        }
        live_ -= r.bytes;
        closed_.pop_front();
    }
}

void RingSpace::end_frame(RingFences& fences) {
    if (open_) {
        closed_.push_back({open_, fences.insert()});
        open_ = 0;
    }
    while (!closed_.empty() && fences.done(closed_.front().fence)) {
        live_ -= closed_.front().bytes;
        closed_.pop_front();
    }
}

void RingSpace::reset() {
    head_ = live_ = open_ = 0;
    closed_.clear();
}

}  // namespace radical::render

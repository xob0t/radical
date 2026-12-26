// Where the batcher's next vertices or indices go in its ring buffer (render/renderer.cpp), written
// in place: a gfx::BufferUsage::Static buffer, with the fences kept here.
//
// The ring is used in order. What was written since the last end_frame is the open range; at
// end_frame it gets a fence inserted after the frame's draws and joins the closed ranges, oldest
// first. place() gives the next offset (at 0 again when the rest of the buffer is too short) once
// enough of the oldest closed ranges are free: their fence is done, or is waited for (it normally
// is long done: a range is reused only after the ring has gone round). If the open range alone
// fills the ring (one frame wrote more than it holds), or a fence can't be waited for, place()
// says so, and the caller starts a new buffer (reset) while the old one stays the GPU's until its
// draws are done.
//
// Before, the ring was a Dynamic buffer, and starting over at offset 0 gave it fresh device memory
// each time round. On the Vita, every 4 MiB lap of the vertex ring made and later freed a memory
// block of its own, which took one frame in each lap 55 ms (T2D's attract sequence, every 72 frames).
//
// The draws that read a range are submitted before the next place() in the same ring (the batcher
// writes a batch's data and then draws it), so a fence inserted at end_frame follows all of them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>

namespace radical::render {

// The device's fences, as RingSpace uses them (gfx::Device's insert_fence, fence_done, wait_fence).
struct RingFences {
    virtual ~RingFences() = default;
    virtual uint64_t insert() = 0;
    virtual bool done(uint64_t fence) = 0;
    virtual bool wait(uint64_t fence) = 0;
};

class RingSpace {
public:
    static constexpr size_t kNoRoom = ~size_t(0);

    explicit RingSpace(size_t capacity) : cap_(capacity) {}

    // The offset for `bytes` (a multiple of the caller's alignment), or kNoRoom: start a new buffer.
    size_t place(size_t bytes, RingFences& fences);
    // Closes the open range with a fence after every draw submitted so far, and lets go of the closed
    // ranges whose fence is done.
    void end_frame(RingFences& fences);
    // A new, empty buffer.
    void reset();

    // Largest single placement without waiting for or reclaiming any live range.
    size_t contiguous_free() const;
    size_t capacity() const { return cap_; }
    size_t live() const { return live_; }        // bytes from the oldest range still held to the head
    size_t open() const { return open_; }        // of which written since the last end_frame
    uint64_t waits() const { return waits_; }    // fences waited for (not yet done when needed)

private:
    struct Range {
        size_t bytes;
        uint64_t fence;
    };
    size_t cap_;
    size_t head_ = 0, live_ = 0, open_ = 0;
    std::deque<Range> closed_;
    uint64_t waits_ = 0;
};

}  // namespace radical::render

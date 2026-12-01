// Unit tests of the batcher's ring placement (render/ring_space.h) against a model GPU: no byte is
// handed out again while a draw that may read it is unfinished; a lap whose old ranges are done
// writes in place; a fence not yet done is waited for; a frame that writes more than the ring holds,
// or a fence that can't be waited for, asks for a new buffer.
#include <cstdio>
#include <string>
#include <vector>

#include "render/ring_space.h"

using radical::render::RingFences;
using radical::render::RingSpace;

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

// Fences numbered from 1; `finished` is the last one the model GPU is done with.
struct Model final : RingFences {
    uint64_t next = 1, finished = 0;
    bool waitable = true;
    int waited = 0;
    uint64_t insert() override { return next++; }
    bool done(uint64_t f) override { return f <= finished; }
    bool wait(uint64_t f) override {
        waited++;
        if (!waitable) return false;
        if (f > finished) finished = f;
        return true;
    }
};

// Every byte of the ring: the fence after the last frame that wrote it (0: free), or "open" (this frame).
struct Owners {
    explicit Owners(size_t n) : fence(n, 0), open(n, false) {}
    std::vector<uint64_t> fence;
    std::vector<bool> open;
};

}  // namespace

int main() {
    // Laps of a frame-sized write each: in place, never on bytes an unfinished frame wrote.
    {
        const size_t cap = 1000;
        RingSpace ring(cap);
        Model gpu;
        Owners own(cap);
        bool safe = true, never_new = true;
        for (int frame = 0; frame < 200; frame++) {
            for (int w = 0; w < 3; w++) {
                const size_t n = 16 * size_t(1 + (frame + w) % 5);
                const size_t at = ring.place(n, gpu);
                if (at == RingSpace::kNoRoom) {
                    never_new = false;
                    continue;
                }
                for (size_t i = at; i < at + n; i++) {
                    if (own.open[i] || (own.fence[i] && !gpu.done(own.fence[i]))) safe = false;
                    own.open[i] = true;
                }
            }
            ring.end_frame(gpu);
            const uint64_t f = gpu.next - 1;
            for (size_t i = 0; i < cap; i++)
                if (own.open[i]) {
                    own.open[i] = false;
                    own.fence[i] = f;
                }
            gpu.finished = f > 2 ? f - 2 : 0;  // the GPU two frames behind
        }
        expect(safe, "no byte is placed while a draw in flight may read it");
        expect(never_new, "frames smaller than the ring never need a new buffer");
        expect(ring.waits() == 0, "a GPU two frames behind is never waited for");
    }

    // The GPU behind the ring: the oldest range's fence is waited for, then reused.
    {
        RingSpace ring(256);
        Model gpu;
        expect(ring.place(128, gpu) == 0, "first range at 0");
        ring.end_frame(gpu);  // fence 1, not done
        expect(ring.place(128, gpu) == 128, "second range after it");
        ring.end_frame(gpu);  // fence 2
        const size_t at = ring.place(64, gpu);
        expect(at == 0 && gpu.waited == 1 && gpu.finished >= 1, "the next lap waits for the oldest range's fence");
    }

    // A wait the device can't do: a new buffer.
    {
        RingSpace ring(256);
        Model gpu;
        gpu.waitable = false;
        ring.place(200, gpu);
        ring.end_frame(gpu);
        expect(ring.place(100, gpu) == RingSpace::kNoRoom, "an unwaitable fence asks for a new buffer");
        ring.reset();
        expect(ring.place(100, gpu) == 0, "a new buffer starts at 0");
    }

    // One frame that writes more than the ring holds: a new buffer, never its own bytes again.
    {
        RingSpace ring(256);
        Model gpu;
        expect(ring.place(160, gpu) == 0, "first part");
        expect(ring.place(160, gpu) == RingSpace::kNoRoom, "the frame's own data fills the ring: a new buffer");
    }

    // The skipped tail is held with its range: the next range starts at 0, and the tail is free once that range is.
    {
        RingSpace ring(256);
        Model gpu;
        ring.place(64, gpu);    // 0..64
        ring.end_frame(gpu);    // fence 1
        ring.place(160, gpu);   // 64..224
        ring.end_frame(gpu);    // fence 2
        gpu.finished = 1;
        expect(ring.place(64, gpu) == 0, "too short a tail is skipped");  // 224..256 skipped, then 0..64
        expect(ring.live() == 256 && gpu.waited == 0, "the skipped tail counts as written; the free range is reused");
        ring.end_frame(gpu);
        gpu.finished = gpu.next - 1;
        ring.end_frame(gpu);
        expect(ring.live() == 0, "all free once the fences are done");
        expect(ring.place(256, gpu) == 0, "a whole-ring write fits when everything is free");
    }

    // A head at the very end goes round to 0.
    {
        RingSpace ring(256);
        Model gpu;
        ring.place(64, gpu);
        ring.end_frame(gpu);  // fence 1
        ring.place(192, gpu);  // 64..256
        ring.end_frame(gpu);  // fence 2
        gpu.finished = 1;
        expect(ring.place(32, gpu) == 0, "a full head wraps to 0");
    }

    // Sizes it can never hold.
    {
        RingSpace ring(64);
        Model gpu;
        expect(ring.place(65, gpu) == RingSpace::kNoRoom && ring.place(0, gpu) == RingSpace::kNoRoom,
               "over capacity, or nothing: no room");
    }

    std::printf("ring_space: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

// Device memory for mesh data: a few large static buffers per kind (vertex, index), shared by
// every mesh and suballocated, instead of one buffer per mesh.
//
// A span is written once, when it's allocated, and never changed: new data gets a new span.
// A freed span is reused only once the GPU has passed a fence inserted after the frame it was
// freed in, so no queued draw still reads it (the rule of gfx::BufferUsage::Static). A span
// that needs a buffer of its own (over 256 KiB) gets one, which is released the same way.
// Only gfx::Device calls are used, so the pool works the same on every backend.
#pragma once

#include <cstddef>
#include <cstdint>

#include "gfx/device.h"

namespace radical::render::geometry {

struct Span {
    uint32_t offset = 0;
    uint16_t page = 0xffff;
    uint16_t gen = 0;
    bool valid() const { return page != 0xffff; }
};

// Allocates size bytes of the kind's memory (16-byte aligned) and writes data into them. False
// if there is no device, it is out of memory or the write failed (nothing is then allocated).
bool alloc(gfx::BufferKind kind, const void* data, size_t size, Span& out);
// Gives a span of size bytes back (reused once the GPU is done with this frame).
void release(gfx::BufferKind kind, Span s, size_t size);
gfx::Buffer* buffer(gfx::BufferKind kind, uint16_t page);
// Returns null if `s` is invalid or belongs to a previous pool generation.
gfx::Buffer* buffer(gfx::BufferKind kind, Span s);
// Monotonic generation incremented whenever the pool resets (e.g. on device switch in tests).
uint64_t pool_generation();
// Drops all pooled pages and increments pool_generation(). Called on test device switch.
void reset_for_device_change();
// Lazily-allocated persistent immutable span cached per (device, pool_generation). Never
// released individually; re-allocates automatically if the device or pool resets.
struct StaticSpan {
    gfx::Device* dev = nullptr;
    uint64_t gen = 0;
    Span span;

    void reset() {
        dev = nullptr;
        gen = 0;
        span = {};
    }

    bool get(gfx::BufferKind kind, const void* data, size_t size, gfx::Buffer*& out_buf, uint32_t& out_offset);
};
// Once per frame, after the present: fences the spans released this frame, and frees those whose
// fence the GPU has passed.
void end_frame(int frame);

// TEST-ONLY (--probe mesh): the next n allocations fail as a failed device write would.
void fail_next_allocs(int n);

struct Stats {
    size_t pages = 0;
    size_t capacity = 0;  // bytes of device buffers
    size_t used = 0;      // bytes in live spans (rounded up to 16)
    size_t spans = 0;
};
Stats stats(gfx::BufferKind kind);

}  // namespace radical::render::geometry

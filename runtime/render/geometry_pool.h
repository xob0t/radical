// Device memory for mesh data: a few large static buffers per kind (vertex, index), shared by
// every mesh and suballocated, instead of one buffer per mesh.
//
// A span is written once, when it's allocated, and never changed: new data gets a new span.
// A freed span is reused only after gfx::kFramesInFlight frames, so no draw still in flight
// reads it (the rule of gfx::BufferUsage::Static). Only gfx::Device calls are used, so the pool
// works the same on every backend.
#pragma once

#include <cstddef>
#include <cstdint>

#include "gfx/device.h"

namespace radical::render::geometry {

struct Span {
    uint32_t offset = 0;
    uint16_t page = 0xffff;
    bool valid() const { return page != 0xffff; }
};

// Allocates size bytes of the kind's memory (16-byte aligned) and writes data into them. False
// if there is no device or it is out of memory.
bool alloc(gfx::BufferKind kind, const void* data, size_t size, Span& out);
// Gives a span of size bytes back (reused kFramesInFlight frames from now).
void release(gfx::BufferKind kind, Span s, size_t size);
gfx::Buffer* buffer(gfx::BufferKind kind, uint16_t page);
// Once per frame, after the present: spans released long enough ago become free.
void end_frame(int frame);

struct Stats {
    size_t pages = 0;
    size_t capacity = 0;  // bytes of device buffers
    size_t used = 0;      // bytes in live spans (rounded up to 16)
    size_t spans = 0;
};
Stats stats(gfx::BufferKind kind);

}  // namespace radical::render::geometry

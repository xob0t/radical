#pragma once

#include <cstring>
#include "gfx/device.h"

namespace radical::gfx::gxm {

// Small per-program cache indexed before resolving the shader's input semantics.
inline uint32_t stream_key(const VertexStream& stream) {
    return uint16_t(stream.stride) | (uint32_t(stream.instanced) << 16);
}

// Full patcher key includes the resolved indexSource for each used stream.
template<class Attribute, class Stream>
struct VertexProgramKey {
    uint64_t vs_serial = 0;
    uint8_t na = 0, ns = 0;
    Attribute attrs[16]{};
    Stream streams[17]{};
    bool operator==(const VertexProgramKey& o) const {
        return vs_serial == o.vs_serial && na == o.na && ns == o.ns &&
               std::memcmp(attrs, o.attrs, na * sizeof(Attribute)) == 0 &&
               std::memcmp(streams, o.streams, ns * sizeof(Stream)) == 0;
    }
};
struct VertexProgramKeyHash {
    template<class A, class S>
    size_t operator()(const VertexProgramKey<A, S>& k) const noexcept {
        uint64_t h = 14695981039346656037ull;
        auto mix = [&](const void* p, size_t n) {
            const auto* b = static_cast<const uint8_t*>(p);
            for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
        };
        mix(&k.vs_serial, sizeof k.vs_serial);
        h = (h ^ k.na) * 1099511628211ull;
        h = (h ^ k.ns) * 1099511628211ull;
        mix(k.attrs, k.na * sizeof(A));
        mix(k.streams, k.ns * sizeof(S));
        return size_t(h ^ (h >> 32));
    }
};

}  // namespace radical::gfx::gxm

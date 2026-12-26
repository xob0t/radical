#pragma once

#include <cstring>
#include "gfx/device.h"

namespace radical::gfx::gxm {

// Small per-program cache indexed before resolving the shader's input semantics.
inline uint32_t stream_key(const VertexStream& stream) {
    return uint16_t(stream.stride) | (uint32_t(stream.instanced) << 16);
}

// Compare two words per attribute on ARM. Keep every field, excluding
// the padding before offset, without a temporary key array on the stack.
inline uint64_t attrib_key(const VertexAttrib& a) {
    static_assert(sizeof(VertexAttrib) == 8 && offsetof(VertexAttrib, stream) == 4 &&
                  offsetof(VertexAttrib, offset) == 6);
    uint64_t key;
    std::memcpy(&key, &a, sizeof key);
    reinterpret_cast<uint8_t*>(&key)[5] = 0;
    return key;
}

template<class VP>
struct VertexProgramCache {
    static constexpr int kCap = 8;
    struct Entry {
        VP* vp = nullptr;
        bool index32 = false, identity_skin = false;
        uint8_t attrib_count = 0, stream_count = 0, gxm_stream_count = 0;
        uint8_t stream_of[17]{};
        uint32_t stream_keys[16]{};
        uint64_t attrib_keys[16]{};

        bool matches(const DrawCall& c, bool wide, bool identity) const {
            if (index32 != wide || identity_skin != identity || attrib_count != c.attrib_count ||
                stream_count != c.stream_count) return false;
            for (int i = 0; i < stream_count; ++i)
                if (stream_keys[i] != stream_key(c.streams[i])) return false;
            for (int i = 0; i < attrib_count; ++i)
                if (attrib_keys[i] != attrib_key(c.attribs[i])) return false;
            return true;
        }
    };
    static_assert(sizeof(Entry) <= 224);
    Entry entries[kCap]{};
    uint8_t last = 0, next = 0, count = 0;

    static bool cacheable(const DrawCall& c) {
        return unsigned(c.attrib_count) <= 16 && unsigned(c.stream_count) <= 16;
    }

    // Keep the MRU in the ring. Promoting it never copies the keys or stream map.
    const Entry* find(const DrawCall& c, bool wide, bool identity) {
        if (count && entries[last].matches(c, wide, identity)) return &entries[last];
        for (uint8_t i = 0; i < count; ++i) {
            if (i == last || !entries[i].matches(c, wide, identity)) continue;
            last = i;
            return &entries[i];
        }
        return nullptr;
    }

    void remember(const DrawCall& c, bool wide, bool identity, VP* vp, const uint8_t* stream_of, uint8_t ns) {
        if (!cacheable(c)) return;
        if (count == kCap && next == last) next = (next + 1) % kCap;
        last = next;
        next = (next + 1) % kCap;
        if (count < kCap) ++count;
        auto& e = entries[last];
        e.vp = vp;
        e.index32 = wide;
        e.identity_skin = identity;
        e.attrib_count = uint8_t(c.attrib_count);
        e.stream_count = uint8_t(c.stream_count);
        e.gxm_stream_count = ns;
        if (ns) std::memcpy(e.stream_of, stream_of, ns);
        for (int i = 0; i < c.stream_count; ++i) e.stream_keys[i] = stream_key(c.streams[i]);
        for (int i = 0; i < c.attrib_count; ++i) e.attrib_keys[i] = attrib_key(c.attribs[i]);
    }
};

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

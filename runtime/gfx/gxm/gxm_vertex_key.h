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

    static uint32_t make_header(const DrawCall& c, bool wide, bool identity) {
        return uint32_t(wide ? 1u : 0u) | (uint32_t(identity ? 1u : 0u) << 1) |
               (uint32_t(uint8_t(c.attrib_count)) << 8) | (uint32_t(uint8_t(c.stream_count)) << 16);
    }

    struct Entry {
        VP* vp = nullptr;
        uint32_t hdr = 0;
        uint8_t attrib_count = 0, stream_count = 0, gxm_stream_count = 0;
        uint8_t stream_of[17]{};
        uint32_t stream_keys[16]{};
        uint64_t attrib_keys[16]{};

        bool matches_hdr(const DrawCall& c, uint32_t want_hdr) const {
            if (hdr != want_hdr) return false;
            for (int i = 0; i < stream_count; ++i)
                if (stream_keys[i] != stream_key(c.streams[i])) return false;
            for (int i = 0; i < attrib_count; ++i)
                if (attrib_keys[i] != attrib_key(c.attribs[i])) return false;
            return true;
        }

        bool matches_extracted(uint32_t want_hdr, const uint32_t* s_keys, const uint64_t* a_keys) const {
            if (hdr != want_hdr) return false;
            for (int i = 0; i < stream_count; ++i)
                if (stream_keys[i] != s_keys[i]) return false;
            for (int i = 0; i < attrib_count; ++i)
                if (attrib_keys[i] != a_keys[i]) return false;
            return true;
        }

        bool matches(const DrawCall& c, bool wide, bool identity) const {
            return matches_hdr(c, make_header(c, wide, identity));
        }
    };
    static_assert(sizeof(Entry) <= 232);
    Entry entries[kCap]{};
    uint32_t version = 1;
    uint8_t last = 0, next = 0, count = 0;

    static bool cacheable(const DrawCall& c) {
        return unsigned(c.attrib_count) <= 16 && unsigned(c.stream_count) <= 16;
    }

    // Keep the MRU in the ring. Promoting it never copies the keys or stream map.
    // On MRU miss, extract stream/attrib keys lazily once on the first header match so
    // scanning up to kCap entries never re-extracts keys repeatedly.
    const Entry* find(const DrawCall& c, bool wide, bool identity) {
        if (!count || !cacheable(c)) return nullptr;
        const uint32_t want_hdr = make_header(c, wide, identity);
        if (entries[last].matches_hdr(c, want_hdr)) return &entries[last];
        bool extracted = false;
        uint32_t s_keys[16];
        uint64_t a_keys[16];
        for (uint8_t i = 0; i < count; ++i) {
            if (i == last || entries[i].hdr != want_hdr) continue;
            if (!extracted) {
                for (int s = 0; s < c.stream_count; ++s) s_keys[s] = stream_key(c.streams[s]);
                for (int a = 0; a < c.attrib_count; ++a) a_keys[a] = attrib_key(c.attribs[a]);
                extracted = true;
            }
            if (!entries[i].matches_extracted(want_hdr, s_keys, a_keys)) continue;
            last = i;
            return &entries[i];
        }
        return nullptr;
    }

    const Entry* remember(const DrawCall& c, bool wide, bool identity, VP* vp, const uint8_t* stream_of, uint8_t ns) {
        if (!cacheable(c)) return nullptr;
        if (count == kCap && next == last) next = (next + 1) % kCap;
        last = next;
        next = (next + 1) % kCap;
        if (count < kCap) ++count;
        ++version;
        auto& e = entries[last];
        e.vp = vp;
        e.hdr = make_header(c, wide, identity);
        e.attrib_count = uint8_t(c.attrib_count);
        e.stream_count = uint8_t(c.stream_count);
        e.gxm_stream_count = ns;
        if (ns) std::memcpy(e.stream_of, stream_of, ns);
        for (int i = 0; i < c.stream_count; ++i) e.stream_keys[i] = stream_key(c.streams[i]);
        for (int i = 0; i < c.attrib_count; ++i) e.attrib_keys[i] = attrib_key(c.attribs[i]);
        return &e;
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

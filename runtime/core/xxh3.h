// XXH3-128 (xxHash 0.8.3, fetched pinned: runtime/render/render.cmake), the digest a texture pack's
// manifest format 6 names its sources by (render/texture_pack_manifest.h). Not cryptographic: it
// tells one texture's bytes from another's, against accidental collisions, at memory speed. The
// bytes are XXH128_canonical_t's, the high half first, each half big-endian: what xxHash's own
// tools and Python's `xxhash.xxh3_128(data).digest()` give.
#pragma once

#include <cstddef>
#include <cstdint>

namespace radical {

class Xxh3_128 {
public:
    Xxh3_128();
    ~Xxh3_128();
    Xxh3_128(const Xxh3_128&) = delete;
    Xxh3_128& operator=(const Xxh3_128&) = delete;
    bool ok() const { return state_ != nullptr; }
    void update(const void* data, size_t size);
    void finish(uint8_t out[16]);

private:
    void* state_ = nullptr;
};

void xxh3_128(const void* data, size_t size, uint8_t out[16]);
// The instruction set xxHash's XXH3 was compiled for here: "scalar", "SSE2", "AVX2", "NEON", ...
const char* xxh3_vector();

}  // namespace radical

#include "core/xxh3.h"

// xxHash's own header, from its pinned folder (the only include path that has it: lz4's lib/ has an
// older xxhash.h without XXH3). XXH_STATIC_LINKING_ONLY for XXH_VECTOR's values.
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

#if !defined(XXH_VERSION_NUMBER) || XXH_VERSION_NUMBER < 800
#error "core/xxh3.cpp needs xxHash 0.8 or later (XXH3-128), not lz4's bundled xxhash.h"
#endif

namespace radical {

void xxh3_128(const void* data, size_t size, uint8_t out[16]) {
    XXH128_canonical_t c;
    XXH128_canonicalFromHash(&c, XXH3_128bits(data, size));
    for (int i = 0; i < 16; i++) out[i] = c.digest[i];
}

const char* xxh3_vector() {
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    return "NEON";
#elif defined(__AVX512F__)
    return "AVX512";
#elif defined(__AVX2__)
    return "AVX2";
#elif defined(__SSE2__) || defined(_M_X64)
    return "SSE2";
#else
    return "scalar";
#endif
}

}  // namespace radical

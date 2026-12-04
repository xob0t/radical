// Radical's xxHash beside another copy of xxhash.c (review of radical#37): a library linked into the same
// program can build one of its own, with XXH32, XXH64, XXH3_128bits and the rest as public names (Unity's
// libil2cpp did, when the Vita build linked it; zstd vendors one too). Radical's is built with XXH_NAMESPACE (runtime/render/render.cmake), so
// its symbols are radical_XXH...: this program links every object of radical_xxhash and a plain
// xxhash.c, and would fail to link with two definitions of each name otherwise. It then checks that
// both give the same digests.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <xxhash.h>  // the plain copy's names, as libil2cpp's code calls them

#include "core/xxh3.h"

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

}  // namespace

int main() {
    std::vector<uint8_t> data(5000);
    for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t(i * 131 + 7);
    for (size_t size : {size_t(0), size_t(3), size_t(17), size_t(129), size_t(240), size_t(241), size_t(5000)}) {
        uint8_t ours[16];
        radical::xxh3_128(data.data(), size, ours);
        XXH128_canonical_t plain;
        XXH128_canonicalFromHash(&plain, XXH3_128bits(data.data(), size));
        expect(std::memcmp(ours, plain.digest, 16) == 0, "XXH3-128 of " + std::to_string(size) + " bytes: Radical's and the plain copy's agree");

        // Streaming Xxh3_128 must match one-shot xxh3_128 across arbitrary chunk boundaries.
        for (size_t chunk : {size_t(1), size_t(13), size_t(241), size_t(4096)}) {
            radical::Xxh3_128 s;
            expect(s.ok(), "Xxh3_128 state allocated");
            for (size_t off = 0; off < size; off += chunk) {
                const size_t n = (size - off) < chunk ? (size - off) : chunk;
                s.update(data.data() + off, n);
            }
            uint8_t streamed[16];
            s.finish(streamed);
            expect(std::memcmp(streamed, ours, 16) == 0,
                   "streaming Xxh3_128 of " + std::to_string(size) + " bytes in " + std::to_string(chunk) + "-byte chunks");
        }
    }
    // The plain copy's other names are there to be called, as libil2cpp's are.
    expect(XXH32("abc", 3, 0) == 0x32D153FFu, "the plain copy's XXH32(\"abc\")");
    expect(XXH64("abc", 3, 0) == 0x44BC2CF5AD770999ull, "the plain copy's XXH64(\"abc\")");
    std::printf("xxhash link: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

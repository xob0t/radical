#include "core/sha256.h"

#include <algorithm>
#include <cstring>

namespace radical {

namespace {

constexpr uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

inline uint32_t load_be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return v;
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_bswap32(v);
#else
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) | ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
#endif
}

inline uint32_t sigma0(uint32_t x) { return rotr(x, 7) ^ rotr(x, 18) ^ (x >> 3); }
inline uint32_t sigma1(uint32_t x) { return rotr(x, 17) ^ rotr(x, 19) ^ (x >> 10); }

#define RADICAL_SHA256_STEP(a, b, c, d, e, f, g, h, k, wi)                                                      \
    do {                                                                                                        \
        const uint32_t t1 = (h) + (rotr((e), 6) ^ rotr((e), 11) ^ rotr((e), 25)) + ((g) ^ ((e) & ((f) ^ (g)))) + \
                            (k) + (wi);                                                                         \
        (d) += t1;                                                                                              \
        (h) = t1 + (rotr((a), 2) ^ rotr((a), 13) ^ rotr((a), 22)) + (((a) & (b)) | ((c) & ((a) | (b))));        \
    } while (0)

#define RADICAL_SHA256_EXTEND(w, i) \
    ((w)[(i) & 15] += sigma0((w)[((i) + 1) & 15]) + (w)[((i) + 9) & 15] + sigma1((w)[((i) + 14) & 15]))

#define RADICAL_SHA256_R0_8(base)                                                                          \
    do {                                                                                                   \
        RADICAL_SHA256_STEP(a, b, c, d, e, f, g, h, kK[(base) + 0], (w[(base) + 0] = load_be32(p + 4 * ((base) + 0)))); \
        RADICAL_SHA256_STEP(h, a, b, c, d, e, f, g, kK[(base) + 1], (w[(base) + 1] = load_be32(p + 4 * ((base) + 1)))); \
        RADICAL_SHA256_STEP(g, h, a, b, c, d, e, f, kK[(base) + 2], (w[(base) + 2] = load_be32(p + 4 * ((base) + 2)))); \
        RADICAL_SHA256_STEP(f, g, h, a, b, c, d, e, kK[(base) + 3], (w[(base) + 3] = load_be32(p + 4 * ((base) + 3)))); \
        RADICAL_SHA256_STEP(e, f, g, h, a, b, c, d, kK[(base) + 4], (w[(base) + 4] = load_be32(p + 4 * ((base) + 4)))); \
        RADICAL_SHA256_STEP(d, e, f, g, h, a, b, c, kK[(base) + 5], (w[(base) + 5] = load_be32(p + 4 * ((base) + 5)))); \
        RADICAL_SHA256_STEP(c, d, e, f, g, h, a, b, kK[(base) + 6], (w[(base) + 6] = load_be32(p + 4 * ((base) + 6)))); \
        RADICAL_SHA256_STEP(b, c, d, e, f, g, h, a, kK[(base) + 7], (w[(base) + 7] = load_be32(p + 4 * ((base) + 7)))); \
    } while (0)

#define RADICAL_SHA256_R1_8(base)                                                                       \
    do {                                                                                                \
        RADICAL_SHA256_STEP(a, b, c, d, e, f, g, h, kK[(base) + 0], RADICAL_SHA256_EXTEND(w, (base) + 0)); \
        RADICAL_SHA256_STEP(h, a, b, c, d, e, f, g, kK[(base) + 1], RADICAL_SHA256_EXTEND(w, (base) + 1)); \
        RADICAL_SHA256_STEP(g, h, a, b, c, d, e, f, kK[(base) + 2], RADICAL_SHA256_EXTEND(w, (base) + 2)); \
        RADICAL_SHA256_STEP(f, g, h, a, b, c, d, e, kK[(base) + 3], RADICAL_SHA256_EXTEND(w, (base) + 3)); \
        RADICAL_SHA256_STEP(e, f, g, h, a, b, c, d, kK[(base) + 4], RADICAL_SHA256_EXTEND(w, (base) + 4)); \
        RADICAL_SHA256_STEP(d, e, f, g, h, a, b, c, kK[(base) + 5], RADICAL_SHA256_EXTEND(w, (base) + 5)); \
        RADICAL_SHA256_STEP(c, d, e, f, g, h, a, b, kK[(base) + 6], RADICAL_SHA256_EXTEND(w, (base) + 6)); \
        RADICAL_SHA256_STEP(b, c, d, e, f, g, h, a, kK[(base) + 7], RADICAL_SHA256_EXTEND(w, (base) + 7)); \
    } while (0)

}  // namespace

Sha256::Sha256() {
    const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, init, sizeof h_);
}

void Sha256::block(const uint8_t* p) {
    uint32_t w[16];
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];

    RADICAL_SHA256_R0_8(0);
    RADICAL_SHA256_R0_8(8);
    RADICAL_SHA256_R1_8(16);
    RADICAL_SHA256_R1_8(24);
    RADICAL_SHA256_R1_8(32);
    RADICAL_SHA256_R1_8(40);
    RADICAL_SHA256_R1_8(48);
    RADICAL_SHA256_R1_8(56);

    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
    h_[5] += f;
    h_[6] += g;
    h_[7] += h;
}

#undef RADICAL_SHA256_R1_8
#undef RADICAL_SHA256_R0_8
#undef RADICAL_SHA256_EXTEND
#undef RADICAL_SHA256_STEP

void Sha256::update(const void* data, size_t size) {
    const auto* p = static_cast<const uint8_t*>(data);
    bytes_ += size;
    if (used_) {
        size_t n = std::min(size, sizeof buf_ - used_);
        std::memcpy(buf_ + used_, p, n);
        used_ += n;
        p += n;
        size -= n;
        if (used_ < sizeof buf_) return;
        block(buf_);
        used_ = 0;
    }
    for (; size >= 64; p += 64, size -= 64) block(p);
    if (size) {
        std::memcpy(buf_, p, size);
        used_ = size;
    }
}

void Sha256::finish(uint8_t out[32]) {
    const uint64_t bits = bytes_ * 8;
    buf_[used_++] = 0x80;
    if (used_ > 56) {
        std::memset(buf_ + used_, 0, sizeof buf_ - used_);
        block(buf_);
        used_ = 0;
    }
    std::memset(buf_ + used_, 0, 56 - used_);
    for (int i = 0; i < 8; i++) buf_[56 + i] = uint8_t(bits >> (56 - 8 * i));
    block(buf_);
    used_ = 0;
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++) out[4 * i + k] = uint8_t(h_[i] >> (24 - 8 * k));
}

void sha256(const void* data, size_t size, uint8_t out[32]) {
    Sha256 s;
    s.update(data, size);
    s.finish(out);
}

std::string hex(const uint8_t* bytes, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s(n * 2, '0');
    for (size_t i = 0; i < n; i++) {
        s[2 * i] = d[bytes[i] >> 4];
        s[2 * i + 1] = d[bytes[i] & 15];
    }
    return s;
}

}  // namespace radical

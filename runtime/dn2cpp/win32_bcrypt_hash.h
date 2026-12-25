// Self-contained MD5 (RFC 1321), SHA-1 (FIPS 180-4), SHA-256 (FIPS 180-4), and HMAC (RFC 2104)
// helpers for the PS Vita Win32 BCrypt shim. Zero external dependencies so standalone dn2cpp bridge
// builds compile without linking runtime/core. MIT License.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace radical::win32shim {

enum class BCryptHashAlg : uint8_t {
    None = 0,
    Md5,
    Sha1,
    Sha256,
};

inline uint32_t bcrypt_digest_len(BCryptHashAlg alg) {
    switch (alg) {
        case BCryptHashAlg::Md5: return 16;
        case BCryptHashAlg::Sha1: return 20;
        case BCryptHashAlg::Sha256: return 32;
        default: return 0;
    }
}

inline uint32_t bcrypt_block_len(BCryptHashAlg alg) {
    switch (alg) {
        case BCryptHashAlg::Md5:
        case BCryptHashAlg::Sha1:
        case BCryptHashAlg::Sha256: return 64;
        default: return 0;
    }
}

namespace detail {

inline uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
inline uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

inline uint32_t load_le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint32_t load_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline void store_le32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}

inline void store_be32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}

struct Md5State {
    uint32_t h[4];
    uint8_t buf[64];
    size_t used = 0;
    uint64_t bytes = 0;

    void reset() {
        h[0] = 0x67452301u;
        h[1] = 0xEFCDAB89u;
        h[2] = 0x98BADCFEu;
        h[3] = 0x10325476u;
        used = 0;
        bytes = 0;
    }

    void block(const uint8_t* p) {
        static constexpr uint8_t kShift[64] = {
            7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
            5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
        static constexpr uint32_t kT[64] = {
            0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
            0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
            0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
            0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
            0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
            0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
            0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
            0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) m[i] = load_le32(p + 4 * i);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f, g;
            if (i < 16) {
                f = (b & c) | ((~b) & d);
                g = uint32_t(i);
            } else if (i < 32) {
                f = (d & b) | ((~d) & c);
                g = uint32_t((5 * i + 1) & 15);
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = uint32_t((3 * i + 5) & 15);
            } else {
                f = c ^ (b | (~d));
                g = uint32_t((7 * i) & 15);
            }
            const uint32_t tmp = d;
            d = c;
            c = b;
            b = b + rotl32(a + f + kT[i] + m[g], kShift[i]);
            a = tmp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
    }

    void update(const uint8_t* p, size_t n) {
        bytes += n;
        if (used) {
            size_t take = std::min(n, size_t(64) - used);
            std::memcpy(buf + used, p, take);
            used += take;
            p += take;
            n -= take;
            if (used < 64) return;
            block(buf);
            used = 0;
        }
        for (; n >= 64; p += 64, n -= 64) block(p);
        if (n) {
            std::memcpy(buf, p, n);
            used = n;
        }
    }

    void finish(uint8_t out[16]) {
        const uint64_t bits = bytes * 8;
        buf[used++] = 0x80;
        if (used > 56) {
            std::memset(buf + used, 0, 64 - used);
            block(buf);
            used = 0;
        }
        std::memset(buf + used, 0, 56 - used);
        for (int i = 0; i < 8; ++i) buf[56 + i] = uint8_t(bits >> (8 * i));
        block(buf);
        used = 0;
        for (int i = 0; i < 4; ++i) store_le32(out + 4 * i, h[i]);
    }
};

struct Sha1State {
    uint32_t h[5];
    uint8_t buf[64];
    size_t used = 0;
    uint64_t bytes = 0;

    void reset() {
        h[0] = 0x67452301u;
        h[1] = 0xEFCDAB89u;
        h[2] = 0x98BADCFEu;
        h[3] = 0x10325476u;
        h[4] = 0xC3D2E1F0u;
        used = 0;
        bytes = 0;
    }

    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = load_be32(p + 4 * i);
        for (int i = 16; i < 80; ++i) w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const uint32_t tmp = rotl32(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = tmp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }

    void update(const uint8_t* p, size_t n) {
        bytes += n;
        if (used) {
            size_t take = std::min(n, size_t(64) - used);
            std::memcpy(buf + used, p, take);
            used += take;
            p += take;
            n -= take;
            if (used < 64) return;
            block(buf);
            used = 0;
        }
        for (; n >= 64; p += 64, n -= 64) block(p);
        if (n) {
            std::memcpy(buf, p, n);
            used = n;
        }
    }

    void finish(uint8_t out[20]) {
        const uint64_t bits = bytes * 8;
        buf[used++] = 0x80;
        if (used > 56) {
            std::memset(buf + used, 0, 64 - used);
            block(buf);
            used = 0;
        }
        std::memset(buf + used, 0, 56 - used);
        for (int i = 0; i < 8; ++i) buf[56 + i] = uint8_t(bits >> (56 - 8 * i));
        block(buf);
        used = 0;
        for (int i = 0; i < 5; ++i) store_be32(out + 4 * i, h[i]);
    }
};

struct Sha256State {
    uint32_t h[8];
    uint8_t buf[64];
    size_t used = 0;
    uint64_t bytes = 0;

    void reset() {
        h[0] = 0x6a09e667u;
        h[1] = 0xbb67ae85u;
        h[2] = 0x3c6ef372u;
        h[3] = 0xa54ff53au;
        h[4] = 0x510e527fu;
        h[5] = 0x9b05688cu;
        h[6] = 0x1f83d9abu;
        h[7] = 0x5be0cd19u;
        used = 0;
        bytes = 0;
    }

    void block(const uint8_t* p) {
        static constexpr uint32_t kK[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) w[i] = load_be32(p + 4 * i);
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25)) + ((e & f) ^ ((~e) & g)) + kK[i] + w[i];
            const uint32_t t2 = (rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }

    void update(const uint8_t* p, size_t n) {
        bytes += n;
        if (used) {
            size_t take = std::min(n, size_t(64) - used);
            std::memcpy(buf + used, p, take);
            used += take;
            p += take;
            n -= take;
            if (used < 64) return;
            block(buf);
            used = 0;
        }
        for (; n >= 64; p += 64, n -= 64) block(p);
        if (n) {
            std::memcpy(buf, p, n);
            used = n;
        }
    }

    void finish(uint8_t out[32]) {
        const uint64_t bits = bytes * 8;
        buf[used++] = 0x80;
        if (used > 56) {
            std::memset(buf + used, 0, 64 - used);
            block(buf);
            used = 0;
        }
        std::memset(buf + used, 0, 56 - used);
        for (int i = 0; i < 8; ++i) buf[56 + i] = uint8_t(bits >> (56 - 8 * i));
        block(buf);
        used = 0;
        for (int i = 0; i < 8; ++i) store_be32(out + 4 * i, h[i]);
    }
};

}  // namespace detail

class BCryptHashContext {
public:
    BCryptHashAlg alg = BCryptHashAlg::None;
    bool hmac = false;
    bool reusable = false;
    bool finished = false;
    uint8_t opad[64]{};
    uint8_t ipad[64]{};
    detail::Md5State md5{};
    detail::Sha1State sha1{};
    detail::Sha256State sha256{};

    void init(BCryptHashAlg a, bool is_hmac, bool is_reusable, const uint8_t* secret, size_t secret_len) {
        alg = a;
        hmac = is_hmac;
        reusable = is_reusable;
        finished = false;
        if (hmac) {
            uint8_t key_block[64]{};
            if (secret && secret_len > 64) {
                reset_raw();
                update_raw(secret, secret_len);
                finish_raw(key_block);
            } else if (secret && secret_len > 0) {
                std::memcpy(key_block, secret, secret_len);
            }
            for (int i = 0; i < 64; ++i) {
                ipad[i] = uint8_t(key_block[i] ^ 0x36u);
                opad[i] = uint8_t(key_block[i] ^ 0x5Cu);
            }
        }
        begin_stream();
    }

    void update(const uint8_t* p, size_t n) {
        if (n == 0) return;
        update_raw(p, n);
    }

    void finish(uint8_t* out) {
        if (!hmac) {
            finish_raw(out);
        } else {
            uint8_t inner[32]{};
            finish_raw(inner);
            reset_raw();
            update_raw(opad, 64);
            update_raw(inner, bcrypt_digest_len(alg));
            finish_raw(out);
        }
        if (reusable) {
            begin_stream();
        } else {
            finished = true;
        }
    }

private:
    void begin_stream() {
        finished = false;
        reset_raw();
        if (hmac) update_raw(ipad, 64);
    }

    void reset_raw() {
        switch (alg) {
            case BCryptHashAlg::Md5: md5.reset(); break;
            case BCryptHashAlg::Sha1: sha1.reset(); break;
            case BCryptHashAlg::Sha256: sha256.reset(); break;
            default: break;
        }
    }

    void update_raw(const uint8_t* p, size_t n) {
        switch (alg) {
            case BCryptHashAlg::Md5: md5.update(p, n); break;
            case BCryptHashAlg::Sha1: sha1.update(p, n); break;
            case BCryptHashAlg::Sha256: sha256.update(p, n); break;
            default: break;
        }
    }

    void finish_raw(uint8_t* out) {
        switch (alg) {
            case BCryptHashAlg::Md5: md5.finish(out); break;
            case BCryptHashAlg::Sha1: sha1.finish(out); break;
            case BCryptHashAlg::Sha256: sha256.finish(out); break;
            default: break;
        }
    }
};

}  // namespace radical::win32shim

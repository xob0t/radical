// Self-contained FIPS-197 AES-128/192/256 block cipher with NIST SP 800-38A ECB/CBC/CFB modes
// and constant-time PKCS#7 padding helpers for the console Win32 BCrypt shim. Zero external
// dependencies so standalone dn2cpp bridge builds compile without linking runtime/core. MIT License.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace radical::win32shim {

enum class BCryptChainMode : uint8_t {
    Cbc = 0,
    Ecb = 1,
    Cfb = 2,
};

constexpr uint32_t kAesBlockSize = 16u;
constexpr uint32_t kBCryptBlockPadding = 0x00000001u;
constexpr uint32_t kBCryptKeyDataBlobMagic = 0x4D42444Bu;  // 'KDBM'
constexpr uint32_t kBCryptKeyDataBlobVersion1 = 1u;

namespace detail {

inline void aes_secure_zero(void* ptr, size_t len) {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

inline constexpr uint8_t kAesSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

inline constexpr uint8_t kAesInvSbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

inline constexpr uint8_t kAesRcon[11] = {
    0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
};

inline uint8_t aes_xtime(uint8_t x) {
    return static_cast<uint8_t>((x << 1) ^ (((x >> 7) & 1u) * 0x1Bu));
}

inline void aes_add_round_key(uint8_t s[16], const uint8_t* rk) {
    for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}

inline void aes_sub_bytes(uint8_t s[16]) {
    for (int i = 0; i < 16; ++i) s[i] = kAesSbox[s[i]];
}

inline void aes_inv_sub_bytes(uint8_t s[16]) {
    for (int i = 0; i < 16; ++i) s[i] = kAesInvSbox[s[i]];
}

inline void aes_shift_rows(uint8_t s[16]) {
    uint8_t t = s[1];
    s[1] = s[5];
    s[5] = s[9];
    s[9] = s[13];
    s[13] = t;

    t = s[2];
    s[2] = s[10];
    s[10] = t;
    t = s[6];
    s[6] = s[14];
    s[14] = t;

    t = s[15];
    s[15] = s[11];
    s[11] = s[7];
    s[7] = s[3];
    s[3] = t;
}

inline void aes_inv_shift_rows(uint8_t s[16]) {
    uint8_t t = s[13];
    s[13] = s[9];
    s[9] = s[5];
    s[5] = s[1];
    s[1] = t;

    t = s[2];
    s[2] = s[10];
    s[10] = t;
    t = s[6];
    s[6] = s[14];
    s[14] = t;

    t = s[3];
    s[3] = s[7];
    s[7] = s[11];
    s[11] = s[15];
    s[15] = t;
}

inline void aes_mix_columns(uint8_t s[16]) {
    for (int c = 0; c < 4; ++c) {
        uint8_t* col = s + 4 * c;
        const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        const uint8_t t = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
        col[0] ^= static_cast<uint8_t>(t ^ aes_xtime(static_cast<uint8_t>(a0 ^ a1)));
        col[1] ^= static_cast<uint8_t>(t ^ aes_xtime(static_cast<uint8_t>(a1 ^ a2)));
        col[2] ^= static_cast<uint8_t>(t ^ aes_xtime(static_cast<uint8_t>(a2 ^ a3)));
        col[3] ^= static_cast<uint8_t>(t ^ aes_xtime(static_cast<uint8_t>(a3 ^ a0)));
    }
}

inline void aes_inv_mix_columns(uint8_t s[16]) {
    for (int c = 0; c < 4; ++c) {
        uint8_t* col = s + 4 * c;
        const uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        const uint8_t x2_0 = aes_xtime(a0), x4_0 = aes_xtime(x2_0), x8_0 = aes_xtime(x4_0);
        const uint8_t x2_1 = aes_xtime(a1), x4_1 = aes_xtime(x2_1), x8_1 = aes_xtime(x4_1);
        const uint8_t x2_2 = aes_xtime(a2), x4_2 = aes_xtime(x2_2), x8_2 = aes_xtime(x4_2);
        const uint8_t x2_3 = aes_xtime(a3), x4_3 = aes_xtime(x2_3), x8_3 = aes_xtime(x4_3);

        const uint8_t m14_0 = static_cast<uint8_t>(x8_0 ^ x4_0 ^ x2_0);
        const uint8_t m13_0 = static_cast<uint8_t>(x8_0 ^ x4_0 ^ a0);
        const uint8_t m11_0 = static_cast<uint8_t>(x8_0 ^ x2_0 ^ a0);
        const uint8_t m09_0 = static_cast<uint8_t>(x8_0 ^ a0);

        const uint8_t m14_1 = static_cast<uint8_t>(x8_1 ^ x4_1 ^ x2_1);
        const uint8_t m13_1 = static_cast<uint8_t>(x8_1 ^ x4_1 ^ a1);
        const uint8_t m11_1 = static_cast<uint8_t>(x8_1 ^ x2_1 ^ a1);
        const uint8_t m09_1 = static_cast<uint8_t>(x8_1 ^ a1);

        const uint8_t m14_2 = static_cast<uint8_t>(x8_2 ^ x4_2 ^ x2_2);
        const uint8_t m13_2 = static_cast<uint8_t>(x8_2 ^ x4_2 ^ a2);
        const uint8_t m11_2 = static_cast<uint8_t>(x8_2 ^ x2_2 ^ a2);
        const uint8_t m09_2 = static_cast<uint8_t>(x8_2 ^ a2);

        const uint8_t m14_3 = static_cast<uint8_t>(x8_3 ^ x4_3 ^ x2_3);
        const uint8_t m13_3 = static_cast<uint8_t>(x8_3 ^ x4_3 ^ a3);
        const uint8_t m11_3 = static_cast<uint8_t>(x8_3 ^ x2_3 ^ a3);
        const uint8_t m09_3 = static_cast<uint8_t>(x8_3 ^ a3);

        col[0] = static_cast<uint8_t>(m14_0 ^ m11_1 ^ m13_2 ^ m09_3);
        col[1] = static_cast<uint8_t>(m09_0 ^ m14_1 ^ m11_2 ^ m13_3);
        col[2] = static_cast<uint8_t>(m13_0 ^ m09_1 ^ m14_2 ^ m11_3);
        col[3] = static_cast<uint8_t>(m11_0 ^ m13_1 ^ m09_2 ^ m14_3);
    }
}

}  // namespace detail

// Constant-time PKCS#7 padding check for a decrypted 16-byte final block.
inline bool validate_pkcs7_block(const uint8_t block[16], uint8_t& out_pad) {
    const uint8_t pad = block[15];
    const uint32_t pad_minus_1 = static_cast<uint32_t>(pad) - 1u;
    const uint32_t out_of_range = pad_minus_1 >> 4;
    uint8_t bad = static_cast<uint8_t>((out_of_range | (0u - out_of_range)) >> 31);
    for (uint32_t i = 0; i < 16u; ++i) {
        const uint32_t in_pad = ((15u - i) - static_cast<uint32_t>(pad)) >> 31;
        const uint8_t mask = static_cast<uint8_t>(0u - in_pad);
        bad |= static_cast<uint8_t>((block[i] ^ pad) & mask);
    }
    if (bad != 0) {
        out_pad = 0;
        return false;
    }
    out_pad = pad;
    return true;
}

class BCryptAesKey {
public:
    uint8_t round_keys[240]{};
    uint8_t rounds = 0;
    uint8_t key_bytes = 0;
    BCryptChainMode chain_mode = BCryptChainMode::Cbc;
    uint32_t msg_block_len = 1;

    ~BCryptAesKey() { detail::aes_secure_zero(round_keys, sizeof(round_keys)); }

    bool init(const uint8_t* key, size_t key_len, BCryptChainMode mode, uint32_t mbl) {
        if (!key || (key_len != 16u && key_len != 24u && key_len != 32u)) return false;
        if (mbl < 1u || mbl > 16u) return false;
        const uint32_t nk = static_cast<uint32_t>(key_len / 4u);
        const uint32_t nr = nk + 6u;
        rounds = static_cast<uint8_t>(nr);
        key_bytes = static_cast<uint8_t>(key_len);
        chain_mode = mode;
        msg_block_len = mbl;

        std::memcpy(round_keys, key, key_len);
        const uint32_t total_words = 4u * (nr + 1u);
        for (uint32_t i = nk; i < total_words; ++i) {
            uint8_t temp[4];
            std::memcpy(temp, round_keys + 4u * (i - 1u), 4u);
            if ((i % nk) == 0u) {
                const uint8_t t = temp[0];
                temp[0] = detail::kAesSbox[temp[1]];
                temp[1] = detail::kAesSbox[temp[2]];
                temp[2] = detail::kAesSbox[temp[3]];
                temp[3] = detail::kAesSbox[t];
                temp[0] ^= detail::kAesRcon[i / nk];
            } else if (nk > 6u && (i % nk) == 4u) {
                for (int j = 0; j < 4; ++j) temp[j] = detail::kAesSbox[temp[j]];
            }
            for (int j = 0; j < 4; ++j) {
                round_keys[4u * i + static_cast<uint32_t>(j)] =
                    static_cast<uint8_t>(round_keys[4u * (i - nk) + static_cast<uint32_t>(j)] ^ temp[j]);
            }
        }
        return true;
    }

    void encrypt_block(const uint8_t in[16], uint8_t out[16]) const {
        uint8_t s[16];
        std::memcpy(s, in, 16);
        detail::aes_add_round_key(s, round_keys);
        for (uint8_t r = 1; r < rounds; ++r) {
            detail::aes_sub_bytes(s);
            detail::aes_shift_rows(s);
            detail::aes_mix_columns(s);
            detail::aes_add_round_key(s, round_keys + static_cast<size_t>(r) * 16u);
        }
        detail::aes_sub_bytes(s);
        detail::aes_shift_rows(s);
        detail::aes_add_round_key(s, round_keys + static_cast<size_t>(rounds) * 16u);
        std::memcpy(out, s, 16);
    }

    void decrypt_block(const uint8_t in[16], uint8_t out[16]) const {
        uint8_t s[16];
        std::memcpy(s, in, 16);
        detail::aes_add_round_key(s, round_keys + static_cast<size_t>(rounds) * 16u);
        for (uint8_t r = static_cast<uint8_t>(rounds - 1u); r >= 1u; --r) {
            detail::aes_inv_shift_rows(s);
            detail::aes_inv_sub_bytes(s);
            detail::aes_add_round_key(s, round_keys + static_cast<size_t>(r) * 16u);
            detail::aes_inv_mix_columns(s);
        }
        detail::aes_inv_shift_rows(s);
        detail::aes_inv_sub_bytes(s);
        detail::aes_add_round_key(s, round_keys);
        std::memcpy(out, s, 16);
    }

    // Raw block/segment encryption (in-place safe when out == in or out <= in).
    void encrypt_raw(const uint8_t* in, uint8_t* out, size_t len, uint8_t* iv, BCryptChainMode mode,
                     uint32_t mbl) const {
        if (len == 0) return;
        switch (mode) {
            case BCryptChainMode::Ecb:
                for (size_t off = 0; off < len; off += 16u) encrypt_block(in + off, out + off);
                break;
            case BCryptChainMode::Cbc:
                for (size_t off = 0; off < len; off += 16u) {
                    uint8_t blk[16];
                    for (int i = 0; i < 16; ++i) blk[i] = static_cast<uint8_t>(in[off + static_cast<size_t>(i)] ^ iv[i]);
                    encrypt_block(blk, blk);
                    std::memcpy(iv, blk, 16);
                    std::memcpy(out + off, blk, 16);
                }
                break;
            case BCryptChainMode::Cfb:
                for (size_t off = 0; off < len; off += mbl) {
                    uint8_t ks[16];
                    uint8_t ct[16];
                    encrypt_block(iv, ks);
                    for (uint32_t j = 0; j < mbl; ++j) ct[j] = static_cast<uint8_t>(in[off + j] ^ ks[j]);
                    if (mbl == 16u) {
                        std::memcpy(iv, ct, 16);
                    } else {
                        std::memmove(iv, iv + mbl, 16u - mbl);
                        std::memcpy(iv + (16u - mbl), ct, mbl);
                    }
                    std::memcpy(out + off, ct, mbl);
                }
                break;
        }
    }

    // Raw block/segment decryption (in-place safe when out == in or out <= in).
    void decrypt_raw(const uint8_t* in, uint8_t* out, size_t len, uint8_t* iv, BCryptChainMode mode,
                     uint32_t mbl) const {
        if (len == 0) return;
        switch (mode) {
            case BCryptChainMode::Ecb:
                for (size_t off = 0; off < len; off += 16u) decrypt_block(in + off, out + off);
                break;
            case BCryptChainMode::Cbc:
                for (size_t off = 0; off < len; off += 16u) {
                    uint8_t ct[16];
                    uint8_t pt[16];
                    std::memcpy(ct, in + off, 16);
                    decrypt_block(ct, pt);
                    for (int i = 0; i < 16; ++i) pt[i] ^= iv[i];
                    std::memcpy(iv, ct, 16);
                    std::memcpy(out + off, pt, 16);
                }
                break;
            case BCryptChainMode::Cfb:
                for (size_t off = 0; off < len; off += mbl) {
                    uint8_t ks[16];
                    uint8_t ct[16];
                    uint8_t pt[16];
                    std::memcpy(ct, in + off, mbl);
                    encrypt_block(iv, ks);
                    for (uint32_t j = 0; j < mbl; ++j) pt[j] = static_cast<uint8_t>(ct[j] ^ ks[j]);
                    if (mbl == 16u) {
                        std::memcpy(iv, ct, 16);
                    } else {
                        std::memmove(iv, iv + mbl, 16u - mbl);
                        std::memcpy(iv + (16u - mbl), ct, mbl);
                    }
                    std::memcpy(out + off, pt, mbl);
                }
                break;
        }
    }
};

}  // namespace radical::win32shim

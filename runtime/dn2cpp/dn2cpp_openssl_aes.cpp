// Clean-room MIT self-contained FIPS 197 AES (128/192/256) + ECB/CBC/CFB8/CFB128
// implementation of the Linux .NET System.Security.Cryptography.Native.OpenSsl
// symmetric cipher PAL surface (CryptoNative_EvpAes*, CryptoNative_EvpCipher*).
//
// dn2cpp's runtime implements the CryptoNative digest/HMAC/RNG surface in
// runtime/core/intrinsics/dn2cpp_openssl_crypto_digest.cpp without linking OpenSSL;
// this unit completes the AES cipher surface for Linux GameAssembly.so builds while
// keeping the shared library self-contained (zero libcrypto runtime dependency).
//
// ABI reference: dotnet/runtime src/native/libs/System.Security.Cryptography.Native/
// pal_evp_cipher.h and pal_evp_cipher.c.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

enum class CipherMode : uint8_t { Ecb, Cbc, Cfb8, Cfb128 };

struct AesCipherDesc {
    uint8_t key_bytes;  // 16, 24, or 32
    CipherMode mode;
};

constexpr AesCipherDesc kAes128Ecb{16, CipherMode::Ecb};
constexpr AesCipherDesc kAes128Cbc{16, CipherMode::Cbc};
constexpr AesCipherDesc kAes128Cfb8{16, CipherMode::Cfb8};
constexpr AesCipherDesc kAes128Cfb128{16, CipherMode::Cfb128};

constexpr AesCipherDesc kAes192Ecb{24, CipherMode::Ecb};
constexpr AesCipherDesc kAes192Cbc{24, CipherMode::Cbc};
constexpr AesCipherDesc kAes192Cfb8{24, CipherMode::Cfb8};
constexpr AesCipherDesc kAes192Cfb128{24, CipherMode::Cfb128};

constexpr AesCipherDesc kAes256Ecb{32, CipherMode::Ecb};
constexpr AesCipherDesc kAes256Cbc{32, CipherMode::Cbc};
constexpr AesCipherDesc kAes256Cfb8{32, CipherMode::Cfb8};
constexpr AesCipherDesc kAes256Cfb128{32, CipherMode::Cfb128};

// FIPS 197 S-box
constexpr uint8_t kSbox[256] = {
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

// FIPS 197 Inverse S-box
constexpr uint8_t kInvSbox[256] = {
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

constexpr uint8_t kRcon[11] = {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};

inline uint8_t xtime(uint8_t x) { return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u)); }

inline uint8_t gmul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) p ^= a;
        a = xtime(a);
        b >>= 1;
    }
    return p;
}

struct AesCtx {
    const AesCipherDesc* desc = nullptr;
    int rounds = 0;            // 10, 12, or 14
    uint8_t rk[15 * 16]{};     // round keys (up to 240 bytes)
    uint8_t orig_iv[16]{};     // IV from init/reset
    uint8_t iv[16]{};          // live feedback/chaining register
    uint8_t buf[16]{};         // partial input block (ECB/CBC) or keystream block (CFB128)
    uint8_t hold[16]{};        // held final block for PKCS7-padded decrypt
    int buf_len = 0;           // buffered bytes in buf (or CFB128 keystream offset)
    bool has_hold = false;
    bool has_key = false;
    bool encrypt = true;
    bool padding = true;       // OpenSSL EVP_CIPHER_CTX defaults to PKCS7 padding on
};

void aes_expand_key(AesCtx& c, const uint8_t* key, int key_bytes) {
    const int nk = key_bytes / 4;
    c.rounds = nk + 6;
    const int total_words = 4 * (c.rounds + 1);
    std::memcpy(c.rk, key, static_cast<size_t>(key_bytes));
    for (int i = nk; i < total_words; ++i) {
        uint8_t t[4];
        std::memcpy(t, c.rk + (i - 1) * 4, 4);
        if (i % nk == 0) {
            const uint8_t tmp = t[0];
            t[0] = kSbox[t[1]] ^ kRcon[i / nk];
            t[1] = kSbox[t[2]];
            t[2] = kSbox[t[3]];
            t[3] = kSbox[tmp];
        } else if (nk > 6 && i % nk == 4) {
            t[0] = kSbox[t[0]];
            t[1] = kSbox[t[1]];
            t[2] = kSbox[t[2]];
            t[3] = kSbox[t[3]];
        }
        for (int j = 0; j < 4; ++j) c.rk[i * 4 + j] = c.rk[(i - nk) * 4 + j] ^ t[j];
    }
    c.has_key = true;
}

void add_round_key(uint8_t s[16], const uint8_t* rk) {
    for (int i = 0; i < 16; ++i) s[i] ^= rk[i];
}

void aes_encrypt_block(const AesCtx& c, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    std::memcpy(s, in, 16);
    add_round_key(s, c.rk);

    for (int r = 1; r <= c.rounds; ++r) {
        for (int i = 0; i < 16; ++i) s[i] = kSbox[s[i]];
        // ShiftRows (column-major state)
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

        if (r < c.rounds) {
            for (int col = 0; col < 4; ++col) {
                uint8_t* p = s + col * 4;
                const uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                const uint8_t xr = a0 ^ a1 ^ a2 ^ a3;
                p[0] ^= xr ^ xtime(a0 ^ a1);
                p[1] ^= xr ^ xtime(a1 ^ a2);
                p[2] ^= xr ^ xtime(a2 ^ a3);
                p[3] ^= xr ^ xtime(a3 ^ a0);
            }
        }
        add_round_key(s, c.rk + r * 16);
    }
    std::memcpy(out, s, 16);
}

void aes_decrypt_block(const AesCtx& c, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    std::memcpy(s, in, 16);
    add_round_key(s, c.rk + c.rounds * 16);

    for (int r = c.rounds - 1; r >= 0; --r) {
        // InvShiftRows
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

        for (int i = 0; i < 16; ++i) s[i] = kInvSbox[s[i]];
        add_round_key(s, c.rk + r * 16);

        if (r > 0) {
            for (int col = 0; col < 4; ++col) {
                uint8_t* p = s + col * 4;
                const uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
                p[0] = gmul(a0, 0x0e) ^ gmul(a1, 0x0b) ^ gmul(a2, 0x0d) ^ gmul(a3, 0x09);
                p[1] = gmul(a0, 0x09) ^ gmul(a1, 0x0e) ^ gmul(a2, 0x0b) ^ gmul(a3, 0x0d);
                p[2] = gmul(a0, 0x0d) ^ gmul(a1, 0x09) ^ gmul(a2, 0x0e) ^ gmul(a3, 0x0b);
                p[3] = gmul(a0, 0x0b) ^ gmul(a1, 0x0d) ^ gmul(a2, 0x09) ^ gmul(a3, 0x0e);
            }
        }
    }
    std::memcpy(out, s, 16);
}

void process_block_ecb_or_cbc(AesCtx& c, const uint8_t in[16], uint8_t out[16]) {
    if (c.desc->mode == CipherMode::Ecb) {
        if (c.encrypt) aes_encrypt_block(c, in, out);
        else aes_decrypt_block(c, in, out);
        return;
    }
    // CBC
    if (c.encrypt) {
        uint8_t xored[16];
        for (int i = 0; i < 16; ++i) xored[i] = in[i] ^ c.iv[i];
        aes_encrypt_block(c, xored, out);
        std::memcpy(c.iv, out, 16);
    } else {
        uint8_t ct[16];
        std::memcpy(ct, in, 16);
        uint8_t dec[16];
        aes_decrypt_block(c, ct, dec);
        for (int i = 0; i < 16; ++i) out[i] = dec[i] ^ c.iv[i];
        std::memcpy(c.iv, ct, 16);
    }
}

void secure_zero(void* ptr, size_t len) {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

bool ranges_overlap(const uint8_t* a, size_t alen, const uint8_t* b, size_t blen) {
    if (alen == 0 || blen == 0) return false;
    const uintptr_t a0 = reinterpret_cast<uintptr_t>(a);
    const uintptr_t b0 = reinterpret_cast<uintptr_t>(b);
    if (a0 <= b0) return (b0 - a0) < alen;
    return (a0 - b0) < blen;
}

struct StagedInput {
    uint8_t stack[256]{};
    uint8_t* heap = nullptr;
    size_t len = 0;
    bool used_stack = false;
    const uint8_t* data = nullptr;

    bool init(const uint8_t* in, size_t n, bool copy) {
        data = in;
        len = n;
        if (!copy) return true;
        if (n <= sizeof(stack)) {
            std::memcpy(stack, in, n);
            used_stack = true;
            data = stack;
            return true;
        }
        heap = static_cast<uint8_t*>(std::malloc(n));
        if (!heap) return false;
        std::memcpy(heap, in, n);
        data = heap;
        return true;
    }

    ~StagedInput() {
        if (used_stack) secure_zero(stack, len);
        if (heap) {
            secure_zero(heap, len);
            std::free(heap);
        }
    }
};

void reset_stream_state(AesCtx& c, const uint8_t* iv) {
    if (c.desc->mode != CipherMode::Ecb) {
        if (iv) std::memcpy(c.orig_iv, iv, 16);
        std::memcpy(c.iv, c.orig_iv, 16);
    }
    c.buf_len = 0;
    c.has_hold = false;
}

}  // namespace

extern "C" {

const void* CryptoNative_EvpAes128Ecb(void) { return &kAes128Ecb; }
const void* CryptoNative_EvpAes128Cbc(void) { return &kAes128Cbc; }
const void* CryptoNative_EvpAes128Cfb8(void) { return &kAes128Cfb8; }
const void* CryptoNative_EvpAes128Cfb128(void) { return &kAes128Cfb128; }

const void* CryptoNative_EvpAes192Ecb(void) { return &kAes192Ecb; }
const void* CryptoNative_EvpAes192Cbc(void) { return &kAes192Cbc; }
const void* CryptoNative_EvpAes192Cfb8(void) { return &kAes192Cfb8; }
const void* CryptoNative_EvpAes192Cfb128(void) { return &kAes192Cfb128; }

const void* CryptoNative_EvpAes256Ecb(void) { return &kAes256Ecb; }
const void* CryptoNative_EvpAes256Cbc(void) { return &kAes256Cbc; }
const void* CryptoNative_EvpAes256Cfb8(void) { return &kAes256Cfb8; }
const void* CryptoNative_EvpAes256Cfb128(void) { return &kAes256Cfb128; }

void* CryptoNative_EvpCipherCreatePartial(const void* type) {
    if (!type) return nullptr;
    auto* c = static_cast<AesCtx*>(std::calloc(1, sizeof(AesCtx)));
    if (!c) return nullptr;
    c->desc = static_cast<const AesCipherDesc*>(type);
    c->padding = true;
    return c;
}

int32_t CryptoNative_EvpCipherSetKeyAndIV(void* ctx, const uint8_t* key, const uint8_t* iv, int32_t enc) {
    auto* c = static_cast<AesCtx*>(ctx);
    if (!c || !c->desc) return 0;
    if (enc == 0) c->encrypt = false;
    else if (enc == 1) c->encrypt = true;
    if (key) aes_expand_key(*c, key, c->desc->key_bytes);
    reset_stream_state(*c, iv);
    return 1;
}

void* CryptoNative_EvpCipherCreate2(const void* type, const uint8_t* key, int32_t keyLength, const uint8_t* iv,
                                    int32_t enc) {
    if (!type) return nullptr;
    const auto* desc = static_cast<const AesCipherDesc*>(type);
    if (keyLength > 0 && keyLength != static_cast<int32_t>(desc->key_bytes) * 8) return nullptr;
    auto* c = static_cast<AesCtx*>(CryptoNative_EvpCipherCreatePartial(type));
    if (!c) return nullptr;
    if (!CryptoNative_EvpCipherSetKeyAndIV(c, key, iv, enc)) {
        std::free(c);
        return nullptr;
    }
    return c;
}

void CryptoNative_EvpCipherDestroy(void* ctx) {
    if (!ctx) return;
    secure_zero(ctx, sizeof(AesCtx));
    std::free(ctx);
}

int32_t CryptoNative_EvpCipherReset(void* ctx, const uint8_t* pIv, int32_t cIv) {
    auto* c = static_cast<AesCtx*>(ctx);
    if (!c || !c->desc || cIv < 0 || (cIv > 0 && !pIv)) return 0;
    if (c->desc->mode != CipherMode::Ecb && pIv && cIv >= 16) reset_stream_state(*c, pIv);
    else reset_stream_state(*c, nullptr);
    return 1;
}

int32_t CryptoNative_EvpCipherCtxSetPadding(void* ctx, int32_t padding) {
    auto* c = static_cast<AesCtx*>(ctx);
    if (!c) return 0;
    c->padding = (padding != 0);
    return 1;
}

int32_t CryptoNative_EvpCipherUpdate(void* ctx, uint8_t* out, int32_t* outl, const uint8_t* in, int32_t inl) {
    if (outl) *outl = 0;
    auto* c = static_cast<AesCtx*>(ctx);
    if (!c || !c->desc || !c->has_key || !outl || inl < 0 || (inl > 0 && (!in || !out))) return 0;
    if (inl == 0) return 1;

    const size_t in_size = static_cast<size_t>(inl);
    const bool is_cfb = (c->desc->mode == CipherMode::Cfb8 || c->desc->mode == CipherMode::Cfb128);
    // Block modes can emit up to inl + 15 bytes when buffered/held bytes flush ahead of unread input.
    const size_t max_out = is_cfb ? in_size : (in_size + 16u);
    const bool need_stage = is_cfb ? (out != in && ranges_overlap(in, in_size, out, max_out))
                                   : ranges_overlap(in, in_size, out, max_out);
    StagedInput staged;
    if (!staged.init(in, in_size, need_stage)) return 0;
    const uint8_t* src = staged.data;

    int32_t written = 0;
    if (c->desc->mode == CipherMode::Cfb8) {
        for (int32_t i = 0; i < inl; ++i) {
            uint8_t ks[16];
            aes_encrypt_block(*c, c->iv, ks);
            const uint8_t in_byte = src[i];
            const uint8_t out_byte = in_byte ^ ks[0];
            out[written++] = out_byte;
            std::memmove(c->iv, c->iv + 1, 15);
            c->iv[15] = c->encrypt ? out_byte : in_byte;
        }
        *outl = written;
        return 1;
    }

    if (c->desc->mode == CipherMode::Cfb128) {
        for (int32_t i = 0; i < inl; ++i) {
            if (c->buf_len == 0) aes_encrypt_block(*c, c->iv, c->buf);
            const uint8_t in_byte = src[i];
            const uint8_t out_byte = in_byte ^ c->buf[c->buf_len];
            out[written++] = out_byte;
            c->iv[c->buf_len] = c->encrypt ? out_byte : in_byte;
            c->buf_len = (c->buf_len + 1) & 15;
        }
        *outl = written;
        return 1;
    }

    // ECB / CBC block modes (safe for in == out and arbitrary overlap via staged input).
    // For padded decrypt, hold back only the last complete block until FinalEx or any further input arrives.
    const bool hold_final = (!c->encrypt && c->padding);
    if (hold_final && c->has_hold) {
        std::memcpy(out + written, c->hold, 16);
        written += 16;
        c->has_hold = false;
    }
    int32_t pos = 0;
    while (pos < inl) {
        const int take = (16 - c->buf_len < inl - pos) ? (16 - c->buf_len) : (inl - pos);
        std::memcpy(c->buf + c->buf_len, src + pos, static_cast<size_t>(take));
        c->buf_len += take;
        pos += take;
        if (c->buf_len == 16) {
            c->buf_len = 0;
            uint8_t blk[16];
            process_block_ecb_or_cbc(*c, c->buf, blk);
            if (hold_final && pos == inl) {
                std::memcpy(c->hold, blk, 16);
                c->has_hold = true;
            } else {
                std::memcpy(out + written, blk, 16);
                written += 16;
            }
        }
    }
    *outl = written;
    return 1;
}

int32_t CryptoNative_EvpCipherFinalEx(void* ctx, uint8_t* outm, int32_t* outl) {
    if (outl) *outl = 0;
    auto* c = static_cast<AesCtx*>(ctx);
    if (!c || !c->desc || !c->has_key || !outl) return 0;

    if (c->desc->mode == CipherMode::Cfb8 || c->desc->mode == CipherMode::Cfb128) {
        *outl = 0;
        return 1;
    }

    if (c->encrypt) {
        if (!c->padding) {
            if (c->buf_len != 0) return 0;
            *outl = 0;
            return 1;
        }
        if (!outm) return 0;
        const uint8_t pad = static_cast<uint8_t>(16 - c->buf_len);
        std::memset(c->buf + c->buf_len, pad, pad);
        c->buf_len = 0;
        process_block_ecb_or_cbc(*c, c->buf, outm);
        *outl = 16;
        return 1;
    }

    // Decrypt
    if (!c->padding) {
        if (c->buf_len != 0) return 0;
        *outl = 0;
        return 1;
    }
    if (c->buf_len != 0 || !c->has_hold) return 0;
    const uint8_t pad = c->hold[15];
    if (pad == 0 || pad > 16) return 0;
    uint8_t bad = 0;
    for (int i = 16 - pad; i < 16; ++i) bad |= static_cast<uint8_t>(c->hold[i] ^ pad);
    if (bad != 0) return 0;
    const int32_t plain_len = 16 - pad;
    if (plain_len > 0) {
        if (!outm) return 0;
        std::memcpy(outm, c->hold, static_cast<size_t>(plain_len));
    }
    c->has_hold = false;
    *outl = plain_len;
    return 1;
}

}  // extern "C"

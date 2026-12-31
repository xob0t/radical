// Known-answer tests (NIST FIPS 197 + NIST SP 800-38A) for runtime/dn2cpp/dn2cpp_openssl_aes.cpp.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "test_runner.h"

extern "C" {
const void* CryptoNative_EvpAes128Ecb(void);
const void* CryptoNative_EvpAes128Cbc(void);
const void* CryptoNative_EvpAes128Cfb8(void);
const void* CryptoNative_EvpAes128Cfb128(void);
const void* CryptoNative_EvpAes192Ecb(void);
const void* CryptoNative_EvpAes192Cbc(void);
const void* CryptoNative_EvpAes256Ecb(void);
const void* CryptoNative_EvpAes256Cbc(void);
void* CryptoNative_EvpCipherCreate2(const void* type, const uint8_t* key, int32_t keyLength, const uint8_t* iv,
                                    int32_t enc);
int32_t CryptoNative_EvpCipherSetKeyAndIV(void* ctx, const uint8_t* key, const uint8_t* iv, int32_t enc);
void CryptoNative_EvpCipherDestroy(void* ctx);
int32_t CryptoNative_EvpCipherReset(void* ctx, const uint8_t* pIv, int32_t cIv);
int32_t CryptoNative_EvpCipherCtxSetPadding(void* ctx, int32_t padding);
int32_t CryptoNative_EvpCipherUpdate(void* ctx, uint8_t* out, int32_t* outl, const uint8_t* in, int32_t inl);
int32_t CryptoNative_EvpCipherFinalEx(void* ctx, uint8_t* outm, int32_t* outl);
}

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* name) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "FAIL: %s\n", name);
    }
}

bool run_cipher(const void* cipher, const uint8_t* key, int key_bits, const uint8_t* iv, bool enc, bool padding,
                const uint8_t* in, int inl, std::vector<uint8_t>& out, int chunk = 0) {
    void* ctx = CryptoNative_EvpCipherCreate2(cipher, key, key_bits, iv, enc ? 1 : 0);
    if (!ctx) return false;
    if (!CryptoNative_EvpCipherCtxSetPadding(ctx, padding ? 1 : 0)) {
        CryptoNative_EvpCipherDestroy(ctx);
        return false;
    }
    out.assign(static_cast<size_t>(inl) + 32, 0);
    int total = 0;
    if (chunk <= 0) chunk = inl > 0 ? inl : 1;
    for (int pos = 0; pos < inl; pos += chunk) {
        int n = (pos + chunk <= inl) ? chunk : (inl - pos);
        int outl = 0;
        if (!CryptoNative_EvpCipherUpdate(ctx, out.data() + total, &outl, in + pos, n)) {
            CryptoNative_EvpCipherDestroy(ctx);
            return false;
        }
        total += outl;
    }
    int finl = 0;
    if (!CryptoNative_EvpCipherFinalEx(ctx, out.data() + total, &finl)) {
        CryptoNative_EvpCipherDestroy(ctx);
        return false;
    }
    total += finl;
    out.resize(static_cast<size_t>(total));
    CryptoNative_EvpCipherDestroy(ctx);
    return true;
}

}  // namespace

RADICAL_TEST_MAIN() {
    // 1. FIPS 197 Appendix C.1: AES-128 ECB
    {
        const uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
        const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
        const uint8_t ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
        std::vector<uint8_t> out;
        check(run_cipher(CryptoNative_EvpAes128Ecb(), key, 128, nullptr, true, false, pt, 16, out) &&
                  out.size() == 16 && std::memcmp(out.data(), ct, 16) == 0,
              "FIPS 197 C.1 AES-128-ECB encrypt");
        check(run_cipher(CryptoNative_EvpAes128Ecb(), key, 128, nullptr, false, false, ct, 16, out) &&
                  out.size() == 16 && std::memcmp(out.data(), pt, 16) == 0,
              "FIPS 197 C.1 AES-128-ECB decrypt");
    }

    // 2. FIPS 197 Appendix C.2: AES-192 ECB
    {
        const uint8_t key[24] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
                                 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17};
        const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
        const uint8_t ct[16] = {0xdd, 0xa9, 0x7c, 0xa4, 0x86, 0x4c, 0xdf, 0xe0,
                                0x6e, 0xaf, 0x70, 0xa0, 0xec, 0x0d, 0x71, 0x91};
        std::vector<uint8_t> out;
        check(run_cipher(CryptoNative_EvpAes192Ecb(), key, 192, nullptr, true, false, pt, 16, out) &&
                  out.size() == 16 && std::memcmp(out.data(), ct, 16) == 0,
              "FIPS 197 C.2 AES-192-ECB encrypt");
        check(run_cipher(CryptoNative_EvpAes192Ecb(), key, 192, nullptr, false, false, ct, 16, out) &&
                  out.size() == 16 && std::memcmp(out.data(), pt, 16) == 0,
              "FIPS 197 C.2 AES-192-ECB decrypt");
    }

    // 3. FIPS 197 Appendix C.3: AES-256 ECB
    {
        const uint8_t key[32] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
                                 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
        const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
        const uint8_t ct[16] = {0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf,
                                0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89};
        std::vector<uint8_t> out;
        check(run_cipher(CryptoNative_EvpAes256Ecb(), key, 256, nullptr, true, false, pt, 16, out) &&
                  out.size() == 16 && std::memcmp(out.data(), ct, 16) == 0,
              "FIPS 197 C.3 AES-256-ECB encrypt");
        check(run_cipher(CryptoNative_EvpAes256Ecb(), key, 256, nullptr, false, false, ct, 16, out) &&
                  out.size() == 16 && std::memcmp(out.data(), pt, 16) == 0,
              "FIPS 197 C.3 AES-256-ECB decrypt");
    }

    // 4. NIST SP 800-38A F.2.5 / F.2.6: AES-256-CBC (2 blocks, chunked 7-byte streaming)
    {
        const uint8_t key[32] = {0x60, 0x3d, 0xeb, 0x10, 0x15, 0xca, 0x71, 0xbe,
                                 0x2b, 0x73, 0xae, 0xf0, 0x85, 0x7d, 0x77, 0x81,
                                 0x1f, 0x35, 0x2c, 0x07, 0x3b, 0x61, 0x08, 0xd7,
                                 0x2d, 0x98, 0x10, 0xa3, 0x09, 0x14, 0xdf, 0xf4};
        const uint8_t iv[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
        const uint8_t pt[32] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
                                0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
                                0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
                                0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51};
        const uint8_t ct[32] = {0xf5, 0x8c, 0x4c, 0x04, 0xd6, 0xe5, 0xf1, 0xba,
                                0x77, 0x9e, 0xab, 0xfb, 0x5f, 0x7b, 0xfb, 0xd6,
                                0x9c, 0xfc, 0x4e, 0x96, 0x7e, 0xdb, 0x80, 0x8d,
                                0x67, 0x9f, 0x77, 0x7b, 0xc6, 0x70, 0x2c, 0x7d};
        std::vector<uint8_t> out;
        check(run_cipher(CryptoNative_EvpAes256Cbc(), key, 256, iv, true, false, pt, 32, out, 7) &&
                  out.size() == 32 && std::memcmp(out.data(), ct, 32) == 0,
              "SP 800-38A AES-256-CBC encrypt (chunked)");
        check(run_cipher(CryptoNative_EvpAes256Cbc(), key, 256, iv, false, false, ct, 32, out, 5) &&
                  out.size() == 32 && std::memcmp(out.data(), pt, 32) == 0,
              "SP 800-38A AES-256-CBC decrypt (chunked)");

        // PKCS7 round-trip (non-block-aligned payload + exact block-aligned payload)
        const char msg[] = "Hello Radical Linux AES-256-CBC!";
        std::vector<uint8_t> enc_buf, dec_buf;
        check(run_cipher(CryptoNative_EvpAes256Cbc(), key, 0, iv, true, true,
                         reinterpret_cast<const uint8_t*>(msg), 31, enc_buf, 11) &&
                  enc_buf.size() == 32,
              "AES-256-CBC PKCS7 encrypt 31->32");
        check(run_cipher(CryptoNative_EvpAes256Cbc(), key, 0, iv, false, true,
                         enc_buf.data(), static_cast<int>(enc_buf.size()), dec_buf, 9) &&
                  dec_buf.size() == 31 && std::memcmp(dec_buf.data(), msg, 31) == 0,
              "AES-256-CBC PKCS7 decrypt 32->31");
        check(run_cipher(CryptoNative_EvpAes256Cbc(), key, 0, iv, true, true,
                         reinterpret_cast<const uint8_t*>(msg), 32, enc_buf) &&
                  enc_buf.size() == 48,
              "AES-256-CBC PKCS7 encrypt 32->48");
        check(run_cipher(CryptoNative_EvpAes256Cbc(), key, 0, iv, false, true,
                         enc_buf.data(), static_cast<int>(enc_buf.size()), dec_buf) &&
                  dec_buf.size() == 32 && std::memcmp(dec_buf.data(), msg, 32) == 0,
              "AES-256-CBC PKCS7 decrypt 48->32");

        // Bad PKCS7 padding must fail FinalEx
        enc_buf.back() ^= 0x01;
        check(!run_cipher(CryptoNative_EvpAes256Cbc(), key, 0, iv, false, true,
                          enc_buf.data(), static_cast<int>(enc_buf.size()), dec_buf),
              "AES-256-CBC rejects bad PKCS7 padding");
    }

    // 5. NIST SP 800-38A F.3.13 / F.3.14 (CFB128) and F.3.7 (CFB8) + EvpCipherReset
    {
        const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                                 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
        const uint8_t iv[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
        const uint8_t pt[32] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
                                0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
                                0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
                                0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51};
        const uint8_t ct_cfb128[32] = {0x3b, 0x3f, 0xd9, 0x2e, 0xb7, 0x2d, 0xad, 0x20,
                                       0x33, 0x34, 0x49, 0xf8, 0xe8, 0x3c, 0xfb, 0x4a,
                                       0xc8, 0xa6, 0x45, 0x37, 0xa0, 0xb3, 0xa9, 0x3f,
                                       0xcd, 0xe3, 0xcd, 0xad, 0x9f, 0x1c, 0xe5, 0x8b};
        const uint8_t ct_cfb8[4] = {0x3b, 0x79, 0x42, 0x4c};
        std::vector<uint8_t> out;
        check(run_cipher(CryptoNative_EvpAes128Cfb128(), key, 128, iv, true, false, pt, 32, out, 3) &&
                  out.size() == 32 && std::memcmp(out.data(), ct_cfb128, 32) == 0,
              "SP 800-38A AES-128-CFB128 encrypt");
        check(run_cipher(CryptoNative_EvpAes128Cfb128(), key, 128, iv, false, false, ct_cfb128, 32, out, 5) &&
                  out.size() == 32 && std::memcmp(out.data(), pt, 32) == 0,
              "SP 800-38A AES-128-CFB128 decrypt");
        check(run_cipher(CryptoNative_EvpAes128Cfb8(), key, 128, iv, true, false, pt, 4, out) &&
                  out.size() == 4 && std::memcmp(out.data(), ct_cfb8, 4) == 0,
              "SP 800-38A AES-128-CFB8 encrypt");
        check(run_cipher(CryptoNative_EvpAes128Cfb8(), key, 128, iv, false, false, ct_cfb8, 4, out) &&
                  out.size() == 4 && std::memcmp(out.data(), pt, 4) == 0,
              "SP 800-38A AES-128-CFB8 decrypt");

        // In-place CBC + EvpCipherReset
        void* ctx = CryptoNative_EvpCipherCreate2(CryptoNative_EvpAes128Cbc(), key, 128, iv, 1);
        check(ctx != nullptr && CryptoNative_EvpCipherCtxSetPadding(ctx, 0) == 1, "CBC reset ctx create");
        uint8_t buf1[32], buf2[32];
        std::memcpy(buf1, pt, 32);
        std::memcpy(buf2, pt, 32);
        int32_t outl = 0;
        check(CryptoNative_EvpCipherUpdate(ctx, buf1, &outl, buf1, 32) == 1 && outl == 32, "CBC in-place run 1");
        check(CryptoNative_EvpCipherReset(ctx, nullptr, 0) == 1, "CBC reset keeping IV");
        check(CryptoNative_EvpCipherUpdate(ctx, buf2, &outl, buf2, 32) == 1 && outl == 32 &&
                  std::memcmp(buf1, buf2, 32) == 0,
              "CBC reset reproduces exact ciphertext");
        CryptoNative_EvpCipherDestroy(ctx);
    }

    // 6. ECB ignores any non-null IV pointer (init, SetKeyAndIV, Reset)
    {
        const uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
        const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
        const uint8_t ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
        // Unreadable sentinel address: dereferencing it would fault immediately.
        const auto* bogus_iv = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(1));
        void* ctx = CryptoNative_EvpCipherCreate2(CryptoNative_EvpAes128Ecb(), key, 128, bogus_iv, 1);
        check(ctx != nullptr && CryptoNative_EvpCipherCtxSetPadding(ctx, 0) == 1, "ECB create ignores non-null IV");
        uint8_t out[16]{};
        int32_t outl = 0;
        check(CryptoNative_EvpCipherUpdate(ctx, out, &outl, pt, 16) == 1 && outl == 16 &&
                  std::memcmp(out, ct, 16) == 0,
              "ECB encrypt after non-null IV init");
        check(CryptoNative_EvpCipherSetKeyAndIV(ctx, key, bogus_iv, 1) == 1, "ECB SetKeyAndIV ignores non-null IV");
        check(CryptoNative_EvpCipherReset(ctx, bogus_iv, 16) == 1, "ECB Reset ignores non-null IV");
        std::memset(out, 0, sizeof(out));
        check(CryptoNative_EvpCipherUpdate(ctx, out, &outl, pt, 16) == 1 && outl == 16 &&
                  std::memcmp(out, ct, 16) == 0,
              "ECB encrypt after non-null IV reset");
        CryptoNative_EvpCipherDestroy(ctx);
    }

    // 7. In-place ECB/CBC update with a pending partial block (1 byte + 31 bytes in-place, plus heap-staged >256B)
    {
        const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                                 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
        const uint8_t iv[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
        const uint8_t pt[32] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
                                0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
                                0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c,
                                0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51};

        for (int mode = 0; mode < 2; ++mode) {
            const void* cipher = (mode == 0) ? CryptoNative_EvpAes128Cbc() : CryptoNative_EvpAes128Ecb();
            const uint8_t* mode_iv = (mode == 0) ? iv : nullptr;
            const char* label = (mode == 0) ? "CBC" : "ECB";

            std::vector<uint8_t> oneshot;
            check(run_cipher(cipher, key, 128, mode_iv, true, false, pt, 32, oneshot) && oneshot.size() == 32,
                  mode == 0 ? "CBC one-shot reference for partial in-place" : "ECB one-shot reference for partial in-place");

            // Encrypt: 1-byte update, then 31-byte in-place update into the same buffer.
            void* ctx = CryptoNative_EvpCipherCreate2(cipher, key, 128, mode_iv, 1);
            check(ctx != nullptr && CryptoNative_EvpCipherCtxSetPadding(ctx, 0) == 1,
                  mode == 0 ? "CBC partial in-place encrypt ctx" : "ECB partial in-place encrypt ctx");
            uint8_t buf[32]{};
            int32_t outl = -1;
            check(CryptoNative_EvpCipherUpdate(ctx, buf, &outl, pt, 1) == 1 && outl == 0,
                  mode == 0 ? "CBC 1-byte pending encrypt" : "ECB 1-byte pending encrypt");
            std::memcpy(buf, pt + 1, 31);
            check(CryptoNative_EvpCipherUpdate(ctx, buf, &outl, buf, 31) == 1 && outl == 32 &&
                      std::memcmp(buf, oneshot.data(), 32) == 0,
                  mode == 0 ? "CBC 31-byte in-place encrypt matches one-shot"
                            : "ECB 31-byte in-place encrypt matches one-shot");
            CryptoNative_EvpCipherDestroy(ctx);

            // Decrypt: 1-byte update, then 31-byte in-place update into the same buffer.
            ctx = CryptoNative_EvpCipherCreate2(cipher, key, 128, mode_iv, 0);
            check(ctx != nullptr && CryptoNative_EvpCipherCtxSetPadding(ctx, 0) == 1,
                  mode == 0 ? "CBC partial in-place decrypt ctx" : "ECB partial in-place decrypt ctx");
            outl = -1;
            check(CryptoNative_EvpCipherUpdate(ctx, buf, &outl, oneshot.data(), 1) == 1 && outl == 0,
                  mode == 0 ? "CBC 1-byte pending decrypt" : "ECB 1-byte pending decrypt");
            std::memcpy(buf, oneshot.data() + 1, 31);
            check(CryptoNative_EvpCipherUpdate(ctx, buf, &outl, buf, 31) == 1 && outl == 32 &&
                      std::memcmp(buf, pt, 32) == 0,
                  mode == 0 ? "CBC 31-byte in-place decrypt matches one-shot"
                            : "ECB 31-byte in-place decrypt matches one-shot");
            CryptoNative_EvpCipherDestroy(ctx);
            (void)label;
        }

        // Large (>256B stack threshold) 1-byte + 511-byte in-place CBC encrypt
        std::vector<uint8_t> big_pt(512);
        for (size_t i = 0; i < big_pt.size(); ++i) big_pt[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xffu);
        std::vector<uint8_t> big_ref;
        check(run_cipher(CryptoNative_EvpAes128Cbc(), key, 128, iv, true, false, big_pt.data(), 512, big_ref) &&
                  big_ref.size() == 512,
              "CBC 512B one-shot reference");
        void* ctx = CryptoNative_EvpCipherCreate2(CryptoNative_EvpAes128Cbc(), key, 128, iv, 1);
        check(ctx != nullptr && CryptoNative_EvpCipherCtxSetPadding(ctx, 0) == 1, "CBC 512B in-place ctx");
        std::vector<uint8_t> big_buf(512, 0);
        int32_t outl = -1;
        check(CryptoNative_EvpCipherUpdate(ctx, big_buf.data(), &outl, big_pt.data(), 1) == 1 && outl == 0,
              "CBC 512B 1-byte pending");
        std::memcpy(big_buf.data(), big_pt.data() + 1, 511);
        check(CryptoNative_EvpCipherUpdate(ctx, big_buf.data(), &outl, big_buf.data(), 511) == 1 && outl == 512 &&
                  std::memcmp(big_buf.data(), big_ref.data(), 512) == 0,
              "CBC 511B heap-staged in-place encrypt matches one-shot");
        CryptoNative_EvpCipherDestroy(ctx);
    }

    // 8. Padded decrypt EVP semantics: hold back only the last full block, release as soon as more input arrives
    {
        const uint8_t key[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                                 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
        const uint8_t iv[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
        const char msg[] = "EVP padded decrypt release test";  // 31 bytes -> 32-byte padded ciphertext
        std::vector<uint8_t> ct;
        check(run_cipher(CryptoNative_EvpAes128Cbc(), key, 128, iv, true, true,
                         reinterpret_cast<const uint8_t*>(msg), 31, ct) &&
                  ct.size() == 32,
              "CBC PKCS7 encrypt 31->32 for EVP release test");

        // Case A: 17 bytes in -> 16 bytes out immediately; then 15 bytes -> 0 out; then FinalEx -> 15 bytes out
        {
            void* ctx = CryptoNative_EvpCipherCreate2(CryptoNative_EvpAes128Cbc(), key, 128, iv, 0);
            check(ctx != nullptr, "CBC padded decrypt 17-byte ctx");
            uint8_t out[48]{};
            int32_t outl = -1;
            check(CryptoNative_EvpCipherUpdate(ctx, out, &outl, ct.data(), 17) == 1 && outl == 16 &&
                      std::memcmp(out, msg, 16) == 0,
                  "CBC padded decrypt: 17 bytes in -> 16 bytes out");
            check(CryptoNative_EvpCipherUpdate(ctx, out + 16, &outl, ct.data() + 17, 15) == 1 && outl == 0,
                  "CBC padded decrypt: remaining 15 bytes held until FinalEx");
            check(CryptoNative_EvpCipherFinalEx(ctx, out + 16, &outl) == 1 && outl == 15 &&
                      std::memcmp(out, msg, 31) == 0,
                  "CBC padded decrypt: FinalEx unpads last 15 bytes");
            CryptoNative_EvpCipherDestroy(ctx);
        }

        // Case B: 16 bytes in -> 0 out (held); then 1 byte in -> 16 out immediately (released!); then 15 -> 0; FinalEx -> 15
        {
            void* ctx = CryptoNative_EvpCipherCreate2(CryptoNative_EvpAes128Cbc(), key, 128, iv, 0);
            check(ctx != nullptr, "CBC padded decrypt 16+1 ctx");
            uint8_t out[48]{};
            int32_t outl = -1;
            check(CryptoNative_EvpCipherUpdate(ctx, out, &outl, ct.data(), 16) == 1 && outl == 0,
                  "CBC padded decrypt: first 16 bytes held");
            check(CryptoNative_EvpCipherUpdate(ctx, out, &outl, ct.data() + 16, 1) == 1 && outl == 16 &&
                      std::memcmp(out, msg, 16) == 0,
                  "CBC padded decrypt: 1 more byte releases held 16-byte block");
            check(CryptoNative_EvpCipherUpdate(ctx, out + 16, &outl, ct.data() + 17, 15) == 1 && outl == 0,
                  "CBC padded decrypt: trailing 15 bytes held");
            check(CryptoNative_EvpCipherFinalEx(ctx, out + 16, &outl) == 1 && outl == 15 &&
                      std::memcmp(out, msg, 31) == 0,
                  "CBC padded decrypt: FinalEx completes 16+1+15 split");
            CryptoNative_EvpCipherDestroy(ctx);
        }

        // Case C: in-place release of held block (16 bytes held, then 16 bytes in-place)
        {
            void* ctx = CryptoNative_EvpCipherCreate2(CryptoNative_EvpAes128Cbc(), key, 128, iv, 0);
            check(ctx != nullptr, "CBC padded decrypt in-place held ctx");
            uint8_t buf[32]{};
            int32_t outl = -1;
            check(CryptoNative_EvpCipherUpdate(ctx, buf, &outl, ct.data(), 16) == 1 && outl == 0,
                  "CBC padded decrypt in-place: first 16 held");
            std::memcpy(buf, ct.data() + 16, 16);
            check(CryptoNative_EvpCipherUpdate(ctx, buf, &outl, buf, 16) == 1 && outl == 16 &&
                      std::memcmp(buf, msg, 16) == 0,
                  "CBC padded decrypt in-place: second 16 releases first block cleanly");
            check(CryptoNative_EvpCipherFinalEx(ctx, buf + 16, &outl) == 1 && outl == 15 &&
                      std::memcmp(buf, msg, 31) == 0,
                  "CBC padded decrypt in-place: FinalEx unpads cleanly");
            CryptoNative_EvpCipherDestroy(ctx);
        }
    }

    std::printf("openssl_aes_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

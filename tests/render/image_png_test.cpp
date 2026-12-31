// render/image.h: streaming stored-block PNG encoder/writer (RFC 2083 / 1950 / 1951) and
// round-trip parity across Wuffs (decode) and stb_image (decode_reference).
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "render/image.h"
#include "test_runner.h"

namespace image = radical::render::image;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint16_t read_le16(const uint8_t* p) { return uint16_t(p[0]) | uint16_t(uint16_t(p[1]) << 8); }

uint32_t independent_crc32(const uint8_t* p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFu;
}

std::vector<uint8_t> make_pattern(int w, int h) {
    std::vector<uint8_t> px(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; y++) {
        uint8_t* row = px.data() + size_t(y) * size_t(w) * 4u;
        for (int x = 0; x < w; x++) {
            const uint32_t v = uint32_t(x) * 2654435761u ^ uint32_t(y) * 2246822519u;
            row[size_t(x) * 4u + 0] = uint8_t(v & 0xFFu);
            row[size_t(x) * 4u + 1] = uint8_t((v >> 8) & 0xFFu);
            row[size_t(x) * 4u + 2] = uint8_t((v >> 16) & 0xFFu);
            row[size_t(x) * 4u + 3] = uint8_t(((x + y) % 17 == 0) ? 0u : (((x + y) % 13 == 0) ? 255u : ((v >> 24) & 0xFFu)));
        }
    }
    return px;
}

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    out.clear();
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    const long sz = std::ftell(f);
    if (sz < 0 || std::fseek(f, 0, SEEK_SET) != 0) {
        std::fclose(f);
        return false;
    }
    out.resize(size_t(sz));
    const bool ok = (sz == 0) || (std::fread(out.data(), 1, out.size(), f) == out.size());
    std::fclose(f);
    return ok;
}

// Verifies PNG signature, IHDR, every chunk's IEEE CRC-32, stored-block framing across IDAT
// chunks (zlib header, BFINAL/BTYPE, LEN/~LEN, chunk size cap), and IEND.
bool verify_stored_png_structure(const std::vector<uint8_t>& png, int w, int h) {
    static constexpr uint8_t kSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (png.size() < 8 + 25 + 12) return false;
    if (std::memcmp(png.data(), kSig, 8) != 0) return false;

    const uint64_t total_raw = uint64_t(h) * (uint64_t(w) * 4u + 1u);
    const uint64_t expected_idats = (total_raw + 65534u) / 65535u;
    const uint64_t expected_size = 51u + expected_idats * 17u + total_raw;
    if (png.size() != expected_size) return false;

    size_t pos = 8;
    uint64_t idat_count = 0;
    uint64_t raw_seen = 0;
    bool saw_ihdr = false;
    bool saw_iend = false;

    while (pos < png.size()) {
        if (pos + 12 > png.size()) return false;
        const uint32_t len = read_be32(png.data() + pos);
        const uint8_t* type = png.data() + pos + 4;
        if (len > png.size() - pos - 12) return false;
        const uint8_t* data = png.data() + pos + 8;
        const uint32_t crc = read_be32(data + len);
        if (independent_crc32(type, size_t(len) + 4u) != crc) return false;

        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (saw_ihdr || len != 13) return false;
            if (read_be32(data + 0) != uint32_t(w) || read_be32(data + 4) != uint32_t(h)) return false;
            if (data[8] != 8 || data[9] != 6 || data[10] != 0 || data[11] != 0 || data[12] != 0) return false;
            saw_ihdr = true;
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            if (!saw_ihdr || saw_iend) return false;
            if (len > 65546u) return false;  // 2 (zlib) + 5 (stored hdr) + 65535 + 4 (adler)
            const bool is_first = (idat_count == 0);
            const bool is_last = (idat_count + 1 == expected_idats);
            size_t off = 0;
            if (is_first) {
                if (len < 2 || data[0] != 0x78u || data[1] != 0x01u) return false;
                off += 2;
            }
            if (off + 5 > len) return false;
            const uint8_t bheader = data[off];
            if (bheader != (is_last ? 0x01u : 0x00u)) return false;  // BFINAL | BTYPE=00
            const uint16_t blen = read_le16(data + off + 1);
            const uint16_t nlen = read_le16(data + off + 3);
            if (uint16_t(~blen) != nlen || blen == 0) return false;
            off += 5;
            if (off + blen + (is_last ? 4u : 0u) != len) return false;
            raw_seen += blen;
            idat_count++;
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            if (len != 0 || crc != 0xAE426082u) return false;
            saw_iend = true;
        } else {
            return false;
        }

        pos += size_t(len) + 12u;
    }

    return saw_ihdr && saw_iend && idat_count == expected_idats && raw_seen == total_raw && pos == png.size();
}

void check_roundtrip_stored(int w, int h, const char* label, bool also_test_write_png = false) {
    const std::vector<uint8_t> src = make_pattern(w, h);
    std::vector<uint8_t> encoded;
    const bool enc_ok = image::encode_png_stored(src.data(), w, h, encoded);
    check(enc_ok, (std::string(label) + ": encode_png_stored").c_str());
    check(verify_stored_png_structure(encoded, w, h), (std::string(label) + ": PNG/zlib/stored-block structure").c_str());

    // Write via streaming FILE* path and confirm bit-for-bit identical PNG file output.
    const std::string path = std::string("image_png_test_") + std::to_string(w) + "x" + std::to_string(h) + ".png";
    const bool write_ok = image::write_png_stored(path, src.data(), w, h);
    std::vector<uint8_t> on_disk;
    const bool read_ok = write_ok && read_file_bytes(path, on_disk);
    std::remove(path.c_str());
    check(read_ok && on_disk == encoded, (std::string(label) + ": write_png_stored matches encode_png_stored").c_str());

    // Decode via image::decode() (Wuffs when w,h <= 16384, stb_image fallback otherwise).
    std::vector<uint8_t> dec_wuffs;
    int dw = 0, dh = 0;
    const bool ok_wuffs = image::decode(encoded.data(), encoded.size(), dec_wuffs, dw, dh, false);
    check(ok_wuffs && dw == w && dh == h && dec_wuffs == src, (std::string(label) + ": decode() bit-for-bit").c_str());

    // Decode via image::decode_reference() (stb_image directly).
    std::vector<uint8_t> dec_stb;
    int sw = 0, sh = 0;
    const bool ok_stb = image::decode_reference(encoded.data(), encoded.size(), dec_stb, sw, sh, false);
    check(ok_stb && sw == w && sh == h && dec_stb == src,
          (std::string(label) + ": decode_reference() bit-for-bit").c_str());

    // Verify bottom-first row order on decode as well.
    std::vector<uint8_t> dec_bot;
    int bw = 0, bh = 0;
    const bool ok_bot = image::decode(encoded.data(), encoded.size(), dec_bot, bw, bh, true);
    bool bot_match = ok_bot && bw == w && bh == h && dec_bot.size() == src.size();
    const size_t row = size_t(w) * 4u;
    for (int y = 0; bot_match && y < h; y++) {
        if (std::memcmp(dec_bot.data() + size_t(y) * row, src.data() + size_t(h - 1 - y) * row, row) != 0)
            bot_match = false;
    }
    check(bot_match, (std::string(label) + ": decode(bottom_first=true) bit-for-bit").c_str());

    if (also_test_write_png) {
        const std::string std_path =
            std::string("image_png_test_std_") + std::to_string(w) + "x" + std::to_string(h) + ".png";
        const bool w_ok = image::write_png(std_path, src.data(), w, h);
        std::vector<uint8_t> std_bytes;
        const bool r_ok = w_ok && read_file_bytes(std_path, std_bytes);
        std::remove(std_path.c_str());
        std::vector<uint8_t> dec_a, dec_b;
        int aw = 0, ah = 0, bw2 = 0, bh2 = 0;
        const bool dec_ok = r_ok && image::decode(std_bytes.data(), std_bytes.size(), dec_a, aw, ah, false) &&
                            image::decode_reference(std_bytes.data(), std_bytes.size(), dec_b, bw2, bh2, false) &&
                            aw == w && ah == h && bw2 == w && bh2 == h && dec_a == src && dec_b == src;
        check(dec_ok, (std::string(label) + ": write_png() round-trip via decode() & decode_reference()").c_str());
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    // Minimal 1x1 image (single stored block, both first and final).
    check_roundtrip_stored(1, 1, "1x1", true);

    // PS Vita backbuffer resolution (960x544 -> 2,089,504 raw bytes -> 32 stored-block IDAT chunks).
    check_roundtrip_stored(960, 544, "960x544 (Vita)", true);

    // Wide single scanline > 65,535 bytes spanning multiple stored blocks:
    // 16384x2 (65,537 bytes/row) hits Wuffs directly; 17000x2 (68,001 bytes/row) tests 3 blocks.
    check_roundtrip_stored(16384, 2, "16384x2 (scanline > 65535, Wuffs direct)");
    check_roundtrip_stored(17000, 2, "17000x2 (scanline 68001 > 65535)");

    // Exact 65,535-byte stored-block boundaries:
    // 16383x1 -> 65,533 raw bytes (2 bytes short of 1 full block)
    // 64x255  -> 65,535 raw bytes (exact 1 block, BFINAL=1, no trailing empty block)
    // 5461x3  -> 65,535 raw bytes (exact 1 block with wide rows)
    // 64x510  -> 131,070 raw bytes (exact 2 full blocks)
    // 1170x15 -> 14 * 4,681 = 65,534 -> block 0 ends immediately after row 14's filter byte 0x00
    check_roundtrip_stored(16383, 1, "16383x1 (65533 bytes)");
    check_roundtrip_stored(64, 255, "64x255 (exact 65535 bytes, 1 block)");
    check_roundtrip_stored(5461, 3, "5461x3 (exact 65535 bytes, 3 rows)");
    check_roundtrip_stored(64, 510, "64x510 (exact 2*65535 bytes, 2 blocks)");
    check_roundtrip_stored(1170, 15, "1170x15 (block boundary right after filter byte)");

    // Invalid inputs must return false cleanly without crashing or creating output files.
    {
        const uint8_t px[4] = {1, 2, 3, 4};
        std::vector<uint8_t> out = {0xAA, 0xBB};
        check(!image::encode_png_stored(nullptr, 1, 1, out) && out.empty(), "encode_png_stored rejects nullptr");
        check(!image::encode_png_stored(px, 0, 1, out) && out.empty(), "encode_png_stored rejects width=0");
        check(!image::encode_png_stored(px, 1, 0, out) && out.empty(), "encode_png_stored rejects height=0");
        check(!image::encode_png_stored(px, -4, 1, out) && out.empty(), "encode_png_stored rejects width<0");
        check(!image::encode_png_stored(px, 1, -4, out) && out.empty(), "encode_png_stored rejects height<0");
        check(!image::encode_png_stored(px, INT_MAX, INT_MAX, out) && out.empty(),
              "encode_png_stored rejects overflow dims");

        out = {0xCC};
        check(!image::encode_png(nullptr, 1, 1, out) && out.empty(), "encode_png rejects nullptr");
        check(!image::encode_png(px, 0, 1, out) && out.empty(), "encode_png rejects width=0");
        check(!image::encode_png(px, 1, 0, out) && out.empty(), "encode_png rejects height=0");
        check(!image::encode_png(px, -1, 1, out) && out.empty(), "encode_png rejects width<0");
        check(!image::encode_png(px, 1, -1, out) && out.empty(), "encode_png rejects height<0");

        const std::string bad_created = "image_png_test_should_not_exist.png";
        std::remove(bad_created.c_str());
        check(!image::write_png_stored(bad_created, nullptr, 1, 1), "write_png_stored rejects nullptr");
        check(!image::write_png_stored(bad_created, px, 0, 1), "write_png_stored rejects width=0");
        check(!image::write_png_stored(bad_created, px, 1, -1), "write_png_stored rejects height<0");
        check(!image::write_png_stored(bad_created, px, INT_MAX, INT_MAX), "write_png_stored rejects overflow dims");
        std::FILE* probe = std::fopen(bad_created.c_str(), "rb");
        check(probe == nullptr, "write_png_stored does not create file on invalid input");
        if (probe) {
            std::fclose(probe);
            std::remove(bad_created.c_str());
        }

        check(!image::write_png_stored("nonexistent_dir_xyz_9999/out.png", px, 1, 1),
              "write_png_stored returns false on unopenable path");
        check(!image::write_png("nonexistent_dir_xyz_9999/out.png", px, 1, 1),
              "write_png returns false on unopenable path");
    }

    std::printf("%d failed\n", g_fail);
    return g_fail ? 1 : 0;
}

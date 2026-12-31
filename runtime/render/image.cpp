#include "render/image.h"

#include <array>
#include <climits>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wcast-function-type"
#pragma GCC diagnostic ignored "-Wcalloc-transposed-args"
#define WUFFS_IMPLEMENTATION
#define WUFFS_CONFIG__STATIC_FUNCTIONS
#define WUFFS_CONFIG__MODULES
#define WUFFS_CONFIG__MODULE__BASE
#define WUFFS_CONFIG__MODULE__ADLER32
#define WUFFS_CONFIG__MODULE__CRC32
#define WUFFS_CONFIG__MODULE__DEFLATE
#define WUFFS_CONFIG__MODULE__ZLIB
#define WUFFS_CONFIG__MODULE__PNG
#include "wuffs-v0.3.c"
#pragma GCC diagnostic pop

namespace radical::render::image {

namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// Whether Wuffs decodes this PNG to exactly the RGBA stb_image gives (which is what LoadImage
// has always returned): the kinds --probe png checks byte for byte. Everything else (any depth
// but 8, and gray or RGB with a tRNS key colour, where Wuffs zeroes the colour of the texels
// the key makes transparent) goes to stb_image.
bool wuffs_matches_stb(const uint8_t* data, size_t size) {
    if (size < 33 || std::memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0 || std::memcmp(data + 12, "IHDR", 4) != 0) return false;
    uint8_t depth = data[24], color = data[25];
    if (depth != 8) return false;
    bool trns = false;
    for (size_t at = 8; at + 12 <= size;) {
        uint32_t len = be32(data + at);
        const uint8_t* type = data + at + 4;
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0) break;
        if (std::memcmp(type, "tRNS", 4) == 0) trns = true;
        if (len > size - at - 12) return false;
        at += size_t(len) + 12;
    }
    // 8-bit palette (with or without tRNS), gray, gray+alpha, RGB and RGBA; not gray or RGB with a
    // tRNS key colour.
    return !(trns && (color == 0 || color == 2));
}

// PNG through Wuffs, straight into out in the row order asked for. False if it isn't a PNG
// Wuffs decodes as stb_image would (the caller then uses stb_image).
bool decode_png(const uint8_t* data, size_t size, std::vector<uint8_t>& out, int& width, int& height, bool bottom_first) {
    if (!wuffs_matches_stb(data, size)) return false;
    wuffs_png__decoder dec;
    if (!wuffs_png__decoder__initialize(&dec, sizeof dec, WUFFS_VERSION, WUFFS_INITIALIZE__DEFAULT_OPTIONS).is_ok())
        return false;
    wuffs_base__io_buffer src = wuffs_base__ptr_u8__reader(const_cast<uint8_t*>(data), size, true);
    wuffs_base__image_config ic;
    if (!wuffs_png__decoder__decode_image_config(&dec, &ic, &src).is_ok()) return false;
    uint32_t w = wuffs_base__pixel_config__width(&ic.pixcfg), h = wuffs_base__pixel_config__height(&ic.pixcfg);
    if (!w || !h || w > 16384 || h > 16384) return false;
    wuffs_base__pixel_config__set(&ic.pixcfg, WUFFS_BASE__PIXEL_FORMAT__RGBA_NONPREMUL, WUFFS_BASE__PIXEL_SUBSAMPLING__NONE, w, h);
    size_t row = size_t(w) * 4, bytes = row * h;
    std::vector<uint8_t> pixels;
    pixels.reserve(bytes);
    // Decoded top first into a buffer the size of the image; flipped (if asked) by one copy.
    std::unique_ptr<uint8_t[]> top(new (std::nothrow) uint8_t[bytes]);
    uint64_t work_len = wuffs_png__decoder__workbuf_len(&dec).max_incl;
    std::unique_ptr<uint8_t[]> work(new (std::nothrow) uint8_t[work_len ? work_len : 1]);
    if (!top || !work) return false;
    wuffs_base__pixel_buffer pb;
    if (!wuffs_base__pixel_buffer__set_from_slice(&pb, &ic.pixcfg, wuffs_base__make_slice_u8(top.get(), bytes)).is_ok())
        return false;
    wuffs_base__status st = wuffs_png__decoder__decode_frame(&dec, &pb, &src, WUFFS_BASE__PIXEL_BLEND__SRC,
                                                              wuffs_base__make_slice_u8(work.get(), work_len), nullptr);
    if (!st.is_ok()) return false;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* s = top.get() + row * size_t(bottom_first ? h - 1 - y : y);
        pixels.insert(pixels.end(), s, s + row);
    }
    out.swap(pixels);
    width = int(w);
    height = int(h);
    return true;
}

}  // namespace

bool decode(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, int& width, int& height, bool bottom_first) {
    if (decode_png(data, size, rgba, width, height, bottom_first)) return true;
    return decode_reference(data, size, rgba, width, height, bottom_first);
}

bool decode_reference(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, int& width, int& height,
                      bool bottom_first) {
    int comp = 0, w = 0, h = 0;
    stbi_uc* p = stbi_load_from_memory(data, int(size), &w, &h, &comp, 4);
    if (!p) return false;
    // One copy, in the order asked for, into memory that isn't zero-filled first.
    std::vector<uint8_t> out;
    size_t row = size_t(w) * 4;
    out.reserve(row * size_t(h));
    for (int y = 0; y < h; y++) {
        const stbi_uc* src = p + row * size_t(bottom_first ? h - 1 - y : y);
        out.insert(out.end(), src, src + row);
    }
    stbi_image_free(p);
    rgba.swap(out);
    width = w;
    height = h;
    return true;
}

namespace {

#ifndef __vita__
void append(void* ctx, void* data, int size) {
    auto* out = static_cast<std::vector<uint8_t>*>(ctx);
    out->insert(out->end(), static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
}
#endif

void put_be32(uint8_t* dst, uint32_t v) {
    dst[0] = uint8_t(v >> 24);
    dst[1] = uint8_t(v >> 16);
    dst[2] = uint8_t(v >> 8);
    dst[3] = uint8_t(v);
}

void put_le16(uint8_t* dst, uint16_t v) {
    dst[0] = uint8_t(v & 0xFFu);
    dst[1] = uint8_t(v >> 8);
}

constexpr std::array<uint32_t, 256> make_crc32_table() {
    std::array<uint32_t, 256> table{};
    for (uint32_t n = 0; n < 256; n++) {
        uint32_t c = n;
        for (int k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        table[n] = c;
    }
    return table;
}

constexpr std::array<uint32_t, 256> kCrc32Table = make_crc32_table();

uint32_t crc32_update(uint32_t crc, const uint8_t* p, size_t len) {
    for (size_t i = 0; i < len; i++) crc = kCrc32Table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return crc;
}

constexpr uint32_t kAdlerMod = 65521u;
constexpr size_t kAdlerNmax = 5552u;

void adler32_update(uint32_t& s1, uint32_t& s2, const uint8_t* p, size_t len) {
    while (len > 0) {
        size_t n = len < kAdlerNmax ? len : kAdlerNmax;
        len -= n;
        while (n--) {
            s1 += *p++;
            s2 += s1;
        }
        s1 %= kAdlerMod;
        s2 %= kAdlerMod;
    }
}

constexpr uint32_t kMaxStoredBlock = 65535u;

struct StoredPngLayout {
    size_t row_bytes = 0;
    uint64_t total_raw = 0;
    uint64_t num_blocks = 0;
    uint64_t total_png_bytes = 0;
};

bool compute_stored_png_layout(int width, int height, StoredPngLayout& layout) {
    if (width <= 0 || height <= 0) return false;
    const uint64_t w = uint64_t(width);
    const uint64_t h = uint64_t(height);
    if (w > uint64_t(std::numeric_limits<size_t>::max()) / 4u) return false;
    const uint64_t row_bytes = w * 4u;
    if (row_bytes > uint64_t(std::numeric_limits<size_t>::max()) / h) return false;
    const uint64_t scanline = row_bytes + 1u;  // 1 filter byte + RGBA row
    if (scanline > std::numeric_limits<uint64_t>::max() / h) return false;
    const uint64_t total_raw = scanline * h;
    if (total_raw > std::numeric_limits<uint64_t>::max() - (kMaxStoredBlock - 1u)) return false;
    const uint64_t num_blocks = (total_raw + (kMaxStoredBlock - 1u)) / kMaxStoredBlock;
    // 8 (sig) + 25 (IHDR) + (num_blocks * 17 + total_raw + 6) (IDATs) + 12 (IEND)
    if (num_blocks > (std::numeric_limits<uint64_t>::max() - 51u - total_raw) / 17u) return false;
    layout.row_bytes = size_t(row_bytes);
    layout.total_raw = total_raw;
    layout.num_blocks = num_blocks;
    layout.total_png_bytes = 51u + num_blocks * 17u + total_raw;
    return true;
}

template <typename Sink>
bool write_png_stored_sink(const uint8_t* rgba, int width, int height, Sink&& sink) {
    if (!rgba) return false;
    StoredPngLayout layout;
    if (!compute_stored_png_layout(width, height, layout)) return false;

    static constexpr uint8_t kSig[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    if (!sink(kSig, sizeof(kSig))) return false;

    // IHDR: 8-bit RGBA, deflate, adaptive filter, non-interlaced.
    {
        uint8_t ihdr[25];
        put_be32(ihdr + 0, 13u);
        ihdr[4] = 'I';
        ihdr[5] = 'H';
        ihdr[6] = 'D';
        ihdr[7] = 'R';
        put_be32(ihdr + 8, uint32_t(width));
        put_be32(ihdr + 12, uint32_t(height));
        ihdr[16] = 8;
        ihdr[17] = 6;
        ihdr[18] = 0;
        ihdr[19] = 0;
        ihdr[20] = 0;
        const uint32_t crc = crc32_update(0xFFFFFFFFu, ihdr + 4, 17u) ^ 0xFFFFFFFFu;
        put_be32(ihdr + 21, crc);
        if (!sink(ihdr, sizeof(ihdr))) return false;
    }

    // One IDAT chunk per RFC 1951 deflate stored block (<= 65,535 raw bytes). The RFC 1950 zlib
    // datastream spans consecutive IDAT chunks: 2-byte header in the first, 4-byte Adler-32 in
    // the last. Streaming CRC-32 and Adler-32 lets us write directly with zero large buffers.
    uint32_t adler_s1 = 1u;
    uint32_t adler_s2 = 0u;
    uint64_t remaining = layout.total_raw;
    int cur_y = 0;
    size_t row_off = 0;
    bool need_filter = true;
    bool is_first = true;

    while (remaining > 0) {
        const uint16_t block_len = uint16_t(remaining < kMaxStoredBlock ? remaining : kMaxStoredBlock);
        remaining -= block_len;
        const bool is_final = (remaining == 0);

        const uint32_t idat_data_len =
            (is_first ? 2u : 0u) + 5u + uint32_t(block_len) + (is_final ? 4u : 0u);

        uint8_t chunk_len_be[4];
        put_be32(chunk_len_be, idat_data_len);
        if (!sink(chunk_len_be, 4u)) return false;

        uint32_t crc = 0xFFFFFFFFu;
        auto emit_crc = [&](const uint8_t* p, size_t n) -> bool {
            crc = crc32_update(crc, p, n);
            return sink(p, n);
        };

        uint8_t hdr[4 + 2 + 5];
        size_t hdr_len = 0;
        hdr[hdr_len++] = 'I';
        hdr[hdr_len++] = 'D';
        hdr[hdr_len++] = 'A';
        hdr[hdr_len++] = 'T';
        if (is_first) {
            hdr[hdr_len++] = 0x78u;  // CMF: deflate, 32K window
            hdr[hdr_len++] = 0x01u;  // FLG: fastest, no dict ((0x7801 % 31) == 0)
        }
        hdr[hdr_len++] = is_final ? 0x01u : 0x00u;  // BFINAL | BTYPE=00 (stored)
        put_le16(hdr + hdr_len, block_len);
        hdr_len += 2;
        put_le16(hdr + hdr_len, uint16_t(~block_len));
        hdr_len += 2;
        if (!emit_crc(hdr, hdr_len)) return false;

        uint32_t left = block_len;
        while (left > 0) {
            if (need_filter) {
                const uint8_t filter_none = 0u;
                if (!emit_crc(&filter_none, 1u)) return false;
                adler32_update(adler_s1, adler_s2, &filter_none, 1u);
                need_filter = false;
                left -= 1u;
                continue;
            }
            const size_t avail = layout.row_bytes - row_off;
            const size_t take = left < avail ? size_t(left) : avail;
            const uint8_t* src = rgba + size_t(cur_y) * layout.row_bytes + row_off;
            if (!emit_crc(src, take)) return false;
            adler32_update(adler_s1, adler_s2, src, take);
            row_off += take;
            left -= uint32_t(take);
            if (row_off == layout.row_bytes) {
                row_off = 0;
                cur_y++;
                need_filter = true;
            }
        }

        if (is_final) {
            uint8_t adler_be[4];
            put_be32(adler_be, (adler_s2 << 16) | adler_s1);
            if (!emit_crc(adler_be, 4u)) return false;
        }

        uint8_t crc_be[4];
        put_be32(crc_be, crc ^ 0xFFFFFFFFu);
        if (!sink(crc_be, 4u)) return false;

        is_first = false;
    }

    static constexpr uint8_t kIend[12] = {0x00, 0x00, 0x00, 0x00, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    return sink(kIend, sizeof(kIend));
}

class BufferedFileSink {
    std::FILE* f_;
    uint8_t buf_[8192];
    size_t used_ = 0;

public:
    explicit BufferedFileSink(std::FILE* f) : f_(f) {}

    bool write(const uint8_t* p, size_t n) {
        while (n > 0) {
            if (used_ == 0 && n >= sizeof(buf_)) return std::fwrite(p, 1, n, f_) == n;
            const size_t space = sizeof(buf_) - used_;
            const size_t take = n < space ? n : space;
            std::memcpy(buf_ + used_, p, take);
            used_ += take;
            p += take;
            n -= take;
            if (used_ == sizeof(buf_) && !flush()) return false;
        }
        return true;
    }

    bool flush() {
        if (used_ == 0) return true;
        const bool ok = std::fwrite(buf_, 1, used_, f_) == used_;
        used_ = 0;
        return ok;
    }
};

bool write_png_stored(std::FILE* f, const uint8_t* rgba, int width, int height) {
    if (!f) return false;
    BufferedFileSink sink(f);
    if (!write_png_stored_sink(rgba, width, height, [&](const uint8_t* p, size_t n) { return sink.write(p, n); }))
        return false;
    return sink.flush();
}

}  // namespace

bool encode_png_stored(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out) {
    out.clear();
    if (!rgba) return false;
    StoredPngLayout layout;
    if (!compute_stored_png_layout(width, height, layout)) return false;
    if (layout.total_png_bytes > uint64_t(out.max_size())) return false;
    out.reserve(size_t(layout.total_png_bytes));
    const bool ok = write_png_stored_sink(rgba, width, height, [&](const uint8_t* p, size_t n) {
        out.insert(out.end(), p, p + n);
        return true;
    });
    if (!ok) out.clear();
    return ok;
}

bool write_png_stored(const std::string& path, const uint8_t* rgba, int width, int height) {
    if (!rgba) return false;
    StoredPngLayout layout;
    if (!compute_stored_png_layout(width, height, layout)) return false;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = write_png_stored(f, rgba, width, height);
    if (std::fclose(f) != 0) ok = false;
    return ok;
}

bool encode_png(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out) {
    out.clear();
    if (!rgba || width <= 0 || height <= 0) return false;
#ifdef __vita__
    return encode_png_stored(rgba, width, height, out);
#else
    if (uint64_t(width) > uint64_t(INT_MAX) / 4u) return false;
    return stbi_write_png_to_func(append, &out, width, height, 4, rgba, width * 4) != 0;
#endif
}

bool write_png(const std::string& path, const uint8_t* rgba, int width, int height) {
#ifdef __vita__
    return write_png_stored(path, rgba, width, height);
#else
    std::vector<uint8_t> png;
    if (!encode_png(rgba, width, height, png)) return false;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    if (std::fclose(f) != 0) ok = false;
    return ok;
#endif
}

}  // namespace radical::render::image

#include "render/image.h"

#include <cstdio>
#include <cstring>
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
void append(void* ctx, void* data, int size) {
    auto* out = static_cast<std::vector<uint8_t>*>(ctx);
    out->insert(out->end(), static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + size);
}
}  // namespace

bool encode_png(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out) {
    out.clear();
    return stbi_write_png_to_func(append, &out, width, height, 4, rgba, width * 4) != 0;
}

bool write_png(const std::string& path, const uint8_t* rgba, int width, int height) {
    std::vector<uint8_t> png;
    if (!encode_png(rgba, width, height, png)) return false;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

}  // namespace radical::render::image

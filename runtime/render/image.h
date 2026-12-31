// Image files: PNG/JPEG decoding for ImageConversion.LoadImage and PNG writing: PNG through
// Wuffs, JPEG (and any PNG Wuffs refuses) through stb_image, writing through stb_image_write
// (or a streaming stored-block writer on memory-constrained targets such as PS Vita; fetched
// dependencies in render.cmake).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::image {

// Decodes to RGBA8 in rgba (replacing its contents), rows top first as in the file, or bottom
// first (Unity's order) when asked. rgba is left as it was if the data doesn't decode.
bool decode(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, int& width, int& height,
            bool bottom_first = false);
// decode through stb_image alone: what LoadImage returned before Wuffs, and what decode must
// still return (--probe png compares them).
bool decode_reference(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, int& width, int& height,
                      bool bottom_first = false);
// Encodes RGBA8 rows (top first) as PNG. On PS Vita this uses encode_png_stored() to avoid
// stb_image_write's multi-megabyte deflate hash table and filter buffer allocations.
bool encode_png(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out);
// Encodes RGBA8 rows (top first) as an uncompressed stored-block PNG (RFC 2083 / 1950 / 1951),
// using a single exact-sized output allocation and zero hash tables.
bool encode_png_stored(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out);
// Writes RGBA8 rows (top first) to `path` as PNG. On PS Vita this streams directly via
// write_png_stored() using a small fixed stack buffer (< 16 KiB) and zero large heap allocations.
bool write_png(const std::string& path, const uint8_t* rgba, int width, int height);
// Streams RGBA8 rows (top first) directly to `path` as a stored-block PNG without buffering the
// whole image or allocating a zlib hash table.
bool write_png_stored(const std::string& path, const uint8_t* rgba, int width, int height);

}  // namespace radical::render::image

// Image files: PNG/JPEG decoding for ImageConversion.LoadImage and PNG writing: PNG through
// Wuffs, JPEG (and any PNG Wuffs refuses) through stb_image, writing through stb_image_write
// (all fetched at configure time, see render.cmake).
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
// Encodes RGBA8 rows (top first) as PNG.
bool encode_png(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out);
bool write_png(const std::string& path, const uint8_t* rgba, int width, int height);

}  // namespace radical::render::image

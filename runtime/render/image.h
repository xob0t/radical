// Image files: PNG/JPEG decoding for ImageConversion.LoadImage and PNG writing, via stb_image
// and stb_image_write (fetched at configure time, see render.cmake).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::image {

// Decodes to RGBA8, rows top first as in the file.
bool decode(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, int& width, int& height);
// Encodes RGBA8 rows (top first) as PNG.
bool encode_png(const uint8_t* rgba, int width, int height, std::vector<uint8_t>& out);
bool write_png(const std::string& path, const uint8_t* rgba, int width, int height);

}  // namespace radical::render::image

#include "render/image.h"

#include <cstdio>
#include <cstring>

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
#pragma GCC diagnostic pop

namespace radical::render::image {

bool decode(const uint8_t* data, size_t size, std::vector<uint8_t>& rgba, int& width, int& height) {
    int comp = 0;
    stbi_uc* p = stbi_load_from_memory(data, int(size), &width, &height, &comp, 4);
    if (!p) return false;
    rgba.assign(p, p + size_t(width) * height * 4);
    stbi_image_free(p);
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

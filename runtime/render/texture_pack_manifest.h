// A texture pack's manifest (render/texture_pack.h, docs/texture-pack.md): which source textures it
// replaces, where each of their frames went, and the pages that hold them. Pure parsing, no engine
// state, so it is unit-tested on its own (tests/core/texture_pack_manifest_test.cpp).
//
// Format 1, little-endian:
//   char[8] "RDTXPACK", u32 version (1), u32 sources, u32 pages, u32 flags (0)
//   per page:   u16 name length (1..64), the name ([A-Za-z0-9_.-], not starting with '.': a file
//               next to the manifest), u16 width, u16 height (1..16384), u8 texel format, u8[3] 0,
//               u32 bytes (width * height * the format's bytes a texel), u8[32] SHA-256 of the file
//   per source: u64 size of the encoded bytes (> 0), u8[32] SHA-256 of them, u16 width, u16 height
//               (1..16384, the decoded size), u32 frames;
//               per frame: u16 x, y, w, h in the source (y from the bottom, w and h > 0),
//               u16 page, u16 x, y in the page (y from the bottom)
//   and nothing after.
// Texel formats: 1 RGBA 4444, one u16 a texel in GXM's U4U4U4U4_ABGR order (R in bits 0-3, G 4-7,
// B 8-11, A 12-15); 2 RGBA8, bytes R G B A. Rows run bottom first, as Texture2D keeps them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::texture_pack {

enum TexelFormat : uint8_t { kRGBA4444 = 1, kRGBA8 = 2 };

struct ManifestPage {
    std::string file;
    int width = 0, height = 0;
    TexelFormat format = kRGBA8;
    uint32_t bytes = 0;
    uint8_t sha256[32] = {};
};

struct ManifestFrame {
    uint16_t x, y, w, h;    // in the source, y from the bottom
    uint16_t page, px, py;  // in the page, y from the bottom
};

struct ManifestSource {
    uint64_t size = 0;
    uint8_t sha256[32] = {};
    int width = 0, height = 0;
    std::vector<ManifestFrame> frames;
};

struct Manifest {
    std::vector<ManifestPage> pages;
    std::vector<ManifestSource> sources;
};

constexpr uint32_t kManifestVersion = 1;
constexpr int kMaxSide = 16384;

// False with the reason in `why` if the bytes aren't a well-formed manifest. Counts are checked
// against what is left of the data before anything is allocated for them.
bool parse_manifest(const uint8_t* data, size_t size, Manifest& out, std::string& why);
int texel_bytes(TexelFormat f);

}  // namespace radical::render::texture_pack

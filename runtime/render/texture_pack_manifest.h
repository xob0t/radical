// A texture pack's manifest (render/texture_pack.h, docs/texture-pack.md): which source textures it
// replaces, where each of their frames went, the pages that hold them, and the shader passes the
// game port declares may draw from pages. Pure parsing, no engine state, so it is unit-tested on its
// own (tests/core/texture_pack_manifest_test.cpp).
//
// Format 2, little-endian:
//   char[8] "RDTXPACK", u32 version (2), u32 sources, u32 pages, u32 passes, u32 flags (0)
//   per page:   u16 name length (1..64), the name ([A-Za-z0-9_.-], not starting with '.': a file
//               next to the manifest), u16 width, u16 height (powers of two, 1..kMaxSide), u8 texel
//               format, u8[3] 0, u32 bytes (width * height * the format's bytes a texel), u8[32]
//               SHA-256 of the file
//   per pass:   u8[32] SHA-256 of the vertex program, u8[32] of the fragment program (the game's own
//               program bytes: DXBC for Direct3D 11), u8 kind (kSamplesUV0 and/or kZeroIndependent),
//               u8 component mask (kZeroIndependent: bits 0-3 for x y z w, not 0; otherwise 0),
//               u16 property name length (kZeroIndependent: 1..64, otherwise 0), the name
//   per source: u64 size of the encoded bytes (> 0), u8[32] SHA-256 of them, u16 width, u16 height
//               (the decoded size: powers of two, 1..kMaxSide), u8 edge (an Edge), u8[3] 0, u32 frames;
//               per frame: u16 x, y, w, h in the source (y from the bottom, w and h > 0), u16 page,
//               u8 border (0..kMaxBorder), u8 0
//   and nothing after.
//
// A frame's place in its page is not stored: it is its place in the source modulo the page's size
// (x mod page width, y mod page height). Every page side divides the side of every source with a
// frame in it, and pages are sampled with Repeat. A UV u of the source is then u * (source width /
// page width) in the page: a power of two, so the product is exact, and the GPU interpolates and
// addresses the page exactly as it does the source (docs/texture-pack.md, "Why pages are tori").
// `border` texels around the frame, on every side, hold the source's own neighbours in the page
// too. Where those neighbours are past the source's edge, they are what `edge` says.
//
// Texel formats: 1 RGBA 4444, one u16 a texel in GXM's U4U4U4U4_ABGR order (R in bits 0-3, G 4-7,
// B 8-11, A 12-15); 2 RGBA8, bytes R G B A. Rows run bottom first, as Texture2D keeps them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::texture_pack {

enum TexelFormat : uint8_t { kRGBA4444 = 1, kRGBA8 = 2 };

// What a page's border texels past the source's edge hold.
enum Edge : uint8_t {
    kEdgeNone = 0,    // nothing usable: samples must stay inside the source
    kEdgeClamp = 1,   // the source's edge texels, as Clamp reads them
    kEdgeRepeat = 2,  // the texels on the source's other side, as Repeat reads them
};

// What a pass declaration says about the pass's programs, as the game port has established it.
enum PassKind : uint8_t {
    // The fragment program reads _MainTex only by sampling it once, with _MainTex's own sampler, at
    // the vertex program's TEXCOORD0 output, which is the mesh's uv0 as it is (or through
    // _MainTex_ST, which the engine requires to be the identity); the output depends on _MainTex
    // only through that sample; nothing else reads _MainTex or values derived from its texels.
    kSamplesUV0 = 1,
    // The output doesn't depend on _MainTex when the property `zero_property` is 0 in every
    // component of `mask` (as with a colour multiplier of 0).
    kZeroIndependent = 2,
};

struct ManifestPage {
    std::string file;
    int width = 0, height = 0;
    TexelFormat format = kRGBA8;
    uint32_t bytes = 0;
    uint8_t sha256[32] = {};
};

struct ManifestPass {
    uint8_t vs_sha256[32] = {}, ps_sha256[32] = {};
    uint8_t kind = 0, mask = 0;
    std::string zero_property;
};

struct ManifestFrame {
    uint16_t x, y, w, h;  // in the source, y from the bottom
    uint16_t page;
    uint8_t border;
};

struct ManifestSource {
    uint64_t size = 0;
    uint8_t sha256[32] = {};
    int width = 0, height = 0;
    Edge edge = kEdgeNone;
    std::vector<ManifestFrame> frames;
};

struct Manifest {
    std::vector<ManifestPage> pages;
    std::vector<ManifestPass> passes;
    std::vector<ManifestSource> sources;
    // The frame index texture_pack builds (kIndexCell squares per source, each listing the frames
    // whose rect and border overlap it): its size, computed and capped while parsing.
    uint64_t index_cells = 0, index_entries = 0;
};

constexpr uint32_t kManifestVersion = 2;
constexpr int kMaxSide = 16384;
constexpr int kMaxBorder = 16;
constexpr uint32_t kMaxSources = 4096;
constexpr uint32_t kMaxPages = 65535;
constexpr uint32_t kMaxPasses = 1024;
constexpr uint64_t kMaxFrames = uint64_t(1) << 21;
constexpr int kIndexCell = 64;
constexpr uint64_t kMaxIndexCells = uint64_t(1) << 22;
constexpr uint64_t kMaxIndexEntries = uint64_t(1) << 23;

// False with the reason in `why` if the bytes aren't a well-formed manifest. Counts are checked
// against what is left of the data, and against the caps above, before anything is allocated for
// them.
bool parse_manifest(const uint8_t* data, size_t size, Manifest& out, std::string& why);
int texel_bytes(TexelFormat f);
inline bool is_pow2(int v) { return v > 0 && (v & (v - 1)) == 0; }

}  // namespace radical::render::texture_pack

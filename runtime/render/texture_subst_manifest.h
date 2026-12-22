// A texture substitution pack's manifest (docs/texture-subst.md): Vita-ready texels for a game's serialized
// Texture2D assets, keyed by the game build, the asset's file and its path ID. Pure parsing, no engine state, so it is
// unit-tested on its own (tests/core/texture_subst_manifest_test.cpp). tools/texture-subst/subst.py writes and reads
// the same format with the same checks.
//
// Layout (format 1, little-endian):
//   "RTXS"  u32 format (1)  u32 flags (0)
//   u16 n, build[n]                     the port's name for the game build the pack was made from (1..128 bytes)
//   u32 containers  u32 names  u32 textures
//   containers: u16 n, name[n]  u64 size
//   names:      u16 n, name[n]          asset files and stream files, as the game's data names them
//   textures, strictly increasing by (file, path_id):
//     u32 file  i64 path_id             the key (file: an index into names)
//     -- what the asset says, checked against it before anything is read --
//     u16 n, asset_name[n]              m_Name, whole (0..65535 bytes)
//     u32 width  u32 height             m_Width, m_Height: the logical size, which stays the texture's
//     i32 texture_format  i32 mip_count  u32 complete_image_size
//     u8 data_kind (0 inline, 1 stream)  u8 flags  u8 reserved[2] (0)
//                                       flags: kApprovedReadable, or 0
//     u32 stream_file                   an index into names (stream), 0xFFFFFFFF (inline)
//     u64 data_offset  u64 data_size    m_StreamData's offset and size (stream); 0 and the image data's size (inline)
//     u8 source_sha256[32]              of the asset's own texel bytes (not all 0), checked against them when the
//                                       data isn't bound to the pack (texture_subst.h)
//     -- what is stored --
//     u8 format  u8 codec  u8 mips  u8 layout (0 linear, 1 GXM swizzled)
//     u16 width  u16 height             1 to 4096; powers of two of at least 4 for the block formats (DXT, whose top
//                                       level is whole blocks), and one mip when either
//                                       side isn't one
//     u32 container  u64 offset  u64 stored_size
//     u8 sha256[32]                     of the stored bytes
//   nothing after the last texture.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::render::texture_subst {

constexpr uint32_t kFormat = 1;
constexpr uint32_t kNone = 0xFFFFFFFFu;

// How the texels are stored. Every one is a format GXM samples as it is; D3D11 takes all but RGBA 4444, P4_ABGR and
// P8_ABGR, which the engine expands to RGBA8 at load on a device without them.
enum StoredFormat : uint8_t {
    kDXT1 = 1,      // BC1, opaque blocks
    kDXT1A = 2,     // BC1 with one-bit alpha: three-colour blocks whose index 3 is transparent black
    kDXT5 = 3,      // BC3
    kRGBA4444 = 4,  // u16 per texel, GXM's U4U4U4U4_ABGR (R in bits 0-3, A in 12-15)
    kRGBA8 = 5,     // bytes R G B A
    kA8 = 6,        // one byte, sampled as (0, 0, 0, a): only for an Alpha8 asset
    kR8 = 7,        // one byte, sampled as R8 is: only for an R8 asset
    kP4_ABGR = 8,   // 64B RGBA8 palette (16 entries) + ((w+1)/2)*h packed 4-bit indices (low=even x, high=odd x); mips==1
    kP8_ABGR = 9,   // 1024B RGBA8 palette (256 entries) + w*h 8-bit indices; mips==1
};
enum Codec : uint8_t { kCodecNone = 0, kCodecLz4 = 1 };
enum Layout : uint8_t {
    kLayoutLinear = 0,       // row-major (or block-row-major for DXT), mip 0 onward
    kLayoutGxmSwizzled = 1,  // DXT1/DXT1A/DXT5 only: GXM Morton-swizzled 4x4 blocks per mip for GXM levels
                             // (gxm::chain_levels), trailing PC levels kept linear
};
enum DataKind : uint8_t { kInline = 0, kStream = 1 };
// A texture's flags. kApprovedReadable: the asset is readable (m_IsReadable), and the port declares that the game never
// reads or writes its pixels on the CPU. The engine substitutes it and loads it as not readable (texture_subst.h);
// without the flag, a readable asset is never substituted. The only flag: any other bit is refused.
enum Flags : uint8_t { kApprovedReadable = 1 };

// Unity's TextureFormat values the checks name.
constexpr int32_t kTextureFormatAlpha8 = 1, kTextureFormatR8 = 63;

bool is_block(uint8_t f);
bool is_paletted(uint8_t f);
bool layout_supported(uint8_t layout, uint8_t f);
// Bytes of one w x h level of `f` (block formats round up to whole 4x4 blocks; paletted includes the RGBA8 palette).
uint64_t level_bytes(uint8_t f, uint32_t w, uint32_t h);
// Bytes of `mips` levels from w x h down.
uint64_t chain_bytes(uint8_t f, uint32_t w, uint32_t h, uint32_t mips);

struct Container {
    std::string name;
    uint64_t size = 0;
};

struct Texture {
    uint32_t file = 0;
    int64_t path_id = 0;
    // The asset's.
    std::string asset_name;
    uint32_t width = 0, height = 0;
    int32_t texture_format = 0, mip_count = 1;
    uint32_t complete_image_size = 0;
    uint8_t data_kind = kStream;
    uint8_t flags = 0;
    uint32_t stream_file = kNone;
    uint64_t data_offset = 0, data_size = 0;
    uint8_t source_sha256[32] = {};
    // The stored copy.
    uint8_t format = 0, codec = kCodecNone, mips = 1, layout = kLayoutLinear;
    uint16_t stored_width = 0, stored_height = 0;
    uint32_t container = 0;
    uint64_t offset = 0, stored_size = 0;
    uint64_t texel_bytes = 0;  // chain_bytes(format, stored size, mips): what the stored bytes are, or decode to
    uint8_t sha256[32] = {};
};

struct Manifest {
    uint32_t format = 0;
    std::string build;
    std::vector<Container> containers;
    std::vector<std::string> names;
    std::vector<Texture> textures;  // by (file, path_id)
    // The texture of (file name, path_id), or -1. File names compare as the game's data opens them: case ignored.
    long find(const std::string& file, int64_t path_id) const;
};

// Caps the parser holds every count to before it allocates for it.
constexpr uint32_t kMaxContainers = 256, kMaxNames = 65535, kMaxTextures = 1u << 20;
constexpr uint32_t kMaxSide = 4096, kMaxLogicalSide = 16384;

// Parses and checks a whole manifest. False, with the reason, for anything it refuses: any field out of its range or
// table, reserved bytes or header flags that aren't 0, a texture's unknown flags or unsupported layout/format pair,
// textures out of order or repeated, a stored size or mip count the rules above don't allow, a stored size that isn't
// its texels' (or LZ4's bound), and containers whose ranges overlap, leave gaps or don't add up to their sizes. Counts
// are checked against the bytes left before anything is allocated.
bool parse(const uint8_t* data, size_t size, Manifest& out, std::string& why);

}  // namespace radical::render::texture_subst

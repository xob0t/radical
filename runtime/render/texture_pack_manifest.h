// A texture pack's manifest (render/texture_pack.h, docs/texture-pack.md): which source textures it
// replaces, where each of their frames went, the pages that hold them, and the shader passes the
// game port declares may draw from pages. Pure parsing, no engine state, so it is unit-tested on its
// own (tests/core/texture_pack_manifest_test.cpp).
//
// Format 8, little-endian:
//   char[8] "RDTXPACK", u32 version (8), u32 sources, u32 pages, u32 passes, u32 flags (0), u32 groups,
//   u32 containers (1..kMaxContainers; 0 only with no pages)
//   per container: u16 name length (1..64), the name ([A-Za-z0-9_.-], not starting with '.': a file
//               next to the manifest; no two the same, letter case aside, since the PC's and the
//               Vita's file systems ignore it), u64 size (the file's, > 0)
//   per page:   u16 width, u16 height (powers of two, 1..kMaxPageSide), u8 texel format, u8 codec (a
//               Codec), u16 container (its index), u32 bytes (the texels: width * height * the
//               format's bytes a texel), u32 stored (`bytes` with kCodecNone, 1..lz4_bound(bytes) with
//               kCodecLz4), u64 offset (of its stored bytes in the container), u8[32] SHA-256 of the
//               stored bytes (compressed or not)
//   per pass:   u8[32] SHA-256 of the vertex program, u8[32] of the fragment program (the game's own
//               program bytes: DXBC for Direct3D 11); u8[32] and u8[32] the Cg digests of the
//               vertex and fragment programs Radical runs for them on GXM (render/program_source.h,
//               cg_program_digest; all zero: not declared for GXM); u8 kind (kSamplesUV0 and/or
//               kZeroIndependent), u8 component mask (kZeroIndependent: bits 0-3 for x y z w, not 0;
//               otherwise 0), u16 property name length (kZeroIndependent: 1..64, otherwise 0), the
//               name
//   per source: u64 size of the encoded bytes (> 0), u8[32] SHA-256 of them, u8[16] XXH3-128 of them
//               (core/xxh3.h's bytes), u16 width, u16 height (the decoded size: powers of two,
//               1..kMaxSide), u8 edge (an Edge), u8[3] 0, u32 frames;
//               per frame: u16 x, y, w, h in the source (y from the bottom, w and h > 0), u16 page,
//               u8 border (0..kMaxBorder), u8 0
//   per group:  u16 name length (1..64), the name ([A-Za-z0-9_.:,+-]; no two groups of one name),
//               u32 flags (kGroupNamed, or 0), u32 pages (1..the pack's pages), u16 page indices,
//               each once, in the order the group is read ahead (a draw group's strictly increasing)
//   and nothing after.
//
// A container holds its pages' stored bytes and nothing else: each page's [offset, offset + stored)
// lies in it, no two pages' ranges overlap, and together they cover it (its size is the sum of its
// pages' stored sizes). So every byte of a container is a byte of exactly one page, and is checked by
// that page's SHA-256 whenever it is read. Pages are in their containers in any order: a port lays
// them out in the order they are read (by group, say), and the engine reads a page at its offset on
// a handle opened once (texture_pack_file.h).
//
// Format 7 is format 8 without the group's flags (every group is a draw group), with every group's
// pages strictly increasing, and with names that may repeat.
//
// Format 6 is format 7 with a file per page and no containers: its header has no container count, and
// its page record is u16 name length (1..64), the name ([A-Za-z0-9_.-], not starting with '.': a file
// next to the manifest), u16 width, u16 height, u8 texel format, u8 codec, u8[2] 0, u32 bytes, u32
// stored (the file's size), u8[32] SHA-256 of the file. Format 5 is format 6 without the sources'
// XXH3-128. Format 4 is format 5 with every page kCodecNone: its page record has u8[3] 0 after the
// texel format and no `stored`. Format 3 is format 4 without the header's group count and without
// groups; it is read as a pack with no groups. Formats 1 and 2 are refused.
//
// Which bytes are a source (texture_pack::adopt, at LoadImage): from format 6, bytes of the source's
// size whose XXH3-128 is the source's; with 3 to 5, of its size and SHA-256. The SHA-256 stays in
// formats 6 and 7 for tools and for the full draw check, which checks both against the game's data
// (render/texture_pack_check.cpp). Why: docs/texture-pack.md, "Identifying sources".
//
// Codecs: kCodecNone, the stored bytes are the texels; kCodecLz4, they are one LZ4 block (the
// reference library's block format, no frame) that decodes to exactly `bytes` bytes. The SHA-256 is
// checked on the stored bytes before they are decoded, and a block that is malformed or decodes to any other
// size is damage, as a wrong digest is (render/texture_pack_preload.h, read_page).
//
// A page group is a set of pages the port expects to be drawn close together in time (such as the
// pages of one set of scenes). The first draw from a page of a group has the engine read and check
// the group's other pages ahead, on a background thread (texture_pack.h, preloading). A page may
// be in several groups, or in none. Groups are hints: they change when a page's bytes are read,
// never which bytes are drawn. A named group (kGroupNamed, format 8) is never read ahead at a draw:
// only when the game's code names it (texture_pack::preload_group), such as a port's hook that
// names the scene the game is about to cut to. Its pages are read in the group's order.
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

// How a page's file stores its texels.
enum Codec : uint8_t {
    kCodecNone = 0,  // the texels as they are
    kCodecLz4 = 1,   // one LZ4 block
};

// What a page's border texels past the source's edge hold.
enum Edge : uint8_t {
    kEdgeNone = 0,    // nothing usable: samples must stay inside the source
    kEdgeClamp = 1,   // the source's edge texels, as Clamp reads them
    kEdgeRepeat = 2,  // the texels on the source's other side, as Repeat reads them
};

// What a pass declaration says about the pass's programs, as the game port has established it from
// them (the game's DXBC, and on GXM the Cg programs Radical runs instead, named by their digests).
enum PassKind : uint8_t {
    // Every use of _MainTex and of the mesh's uv0 in the pass:
    //   - The fragment program reads _MainTex only by sampling it once, with _MainTex's own sampler,
    //     at an interpolant the vertex program writes from its TEXCOORD0 input, the mesh's uv0: as it
    //     is, or through _MainTex_ST, which the engine requires the GPU to get as (1, 1, 0, 0).
    //   - uv0 reaches nothing else: no other output of the vertex program (position, colour, other
    //     interpolants) depends on it, the fragment program uses that interpolant for nothing but
    //     the _MainTex sample, and no other texture is sampled at it.
    //   - The output depends on _MainTex only through that sample, and nothing else reads _MainTex
    //     or values derived from its texels.
    // The engine scales uv0 for such a pass, and for no other pass of the draw, and binds a page for
    // _MainTex; so only that sample sees the change, and it reads the very texels it would have.
    kSamplesUV0 = 1,
    // The output doesn't depend on _MainTex when the property `zero_property` is 0 in every
    // component of `mask` (as with a colour multiplier of 0).
    kZeroIndependent = 2,
};

struct ManifestPage {
    std::string file;    // formats 3 to 6: its own file; empty in format 7
    int container = -1;  // format 7: the container that holds it (an index into Manifest::containers)
    uint64_t offset = 0; // format 7: where its stored bytes start in the container
    int width = 0, height = 0;
    TexelFormat format = kRGBA8;
    Codec codec = kCodecNone;
    uint32_t bytes = 0;   // the texels
    uint32_t stored = 0;  // the stored bytes (what the SHA-256 covers): `bytes` with kCodecNone
    uint8_t sha256[32] = {};
};

struct ManifestPass {
    uint8_t vs_sha256[32] = {}, ps_sha256[32] = {};
    // The Cg programs GXM runs for this pair: what the declaration says holds of them too. All
    // zero: the port doesn't declare GXM's programs, and on GXM the pass decodes its source.
    uint8_t gxm_vs_sha256[32] = {}, gxm_ps_sha256[32] = {};
    bool gxm_declared() const;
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
    uint8_t xxh3[16] = {};  // format 6 on; all zero before
    int width = 0, height = 0;
    Edge edge = kEdgeNone;
    std::vector<ManifestFrame> frames;
};

// A file of a format 7 pack that holds pages' stored bytes.
struct ManifestContainer {
    std::string file;
    uint64_t size = 0;
};

// A group's flags (format 8).
enum GroupFlags : uint32_t {
    // Read ahead only when named (texture_pack::preload_group), never at a draw from one of its pages.
    kGroupNamed = 1,
};

struct ManifestGroup {
    std::string name;
    uint32_t flags = 0;           // GroupFlags; 0 before format 8
    std::vector<uint16_t> pages;  // each once, in read order; a draw group's strictly increasing
    bool named() const { return (flags & kGroupNamed) != 0; }
};

struct Manifest {
    uint32_t version = 0;  // the format read: 3 (no groups), 4 (no codecs), 5 (no XXH3-128), 6 (a file a page), 7 or 8
    // Sources are identified by size and XXH3-128 (format 6 on), not size and SHA-256.
    bool sources_by_xxh3() const { return version >= 6; }
    // Pages are ranges of containers (format 7), not files of their own.
    bool in_containers() const { return version >= 7; }
    // Groups have flags, and named groups (format 8).
    bool group_flags() const { return version >= 8; }
    std::vector<ManifestContainer> containers;
    std::vector<ManifestPage> pages;
    std::vector<ManifestPass> passes;
    std::vector<ManifestSource> sources;
    std::vector<ManifestGroup> groups;
    // The frame index texture_pack builds (kIndexCell squares per source, each listing the frames
    // whose rect and border overlap it): its size, computed and capped while parsing.
    uint64_t index_cells = 0, index_entries = 0;
};

constexpr uint32_t kManifestVersion = 8;
constexpr uint32_t kOldestManifestVersion = 3;  // read as a pack with no groups
constexpr int kMaxSide = 16384;     // sources
constexpr int kMaxPageSide = 4096;  // pages: every backend can make them (sceGxm's limit)
// The most bytes a page's file has (and its read takes): 4096 x 4096 RGBA8, 64 MiB.
constexpr uint64_t kMaxPageBytes = uint64_t(kMaxPageSide) * kMaxPageSide * 4;
// The most bytes an LZ4 block of `bytes` input bytes takes (LZ4_COMPRESSBOUND): a stored size past it
// can't be a block the compressor wrote.
constexpr uint64_t lz4_bound(uint64_t bytes) { return bytes + bytes / 255 + 16; }
constexpr int kMaxBorder = 16;
constexpr uint32_t kMaxSources = 4096;
constexpr uint32_t kMaxPages = 65535;
constexpr uint32_t kMaxPasses = 1024;
constexpr uint64_t kMaxFrames = uint64_t(1) << 21;
constexpr uint32_t kMaxGroups = 65535;
constexpr uint32_t kMaxContainers = 256;
constexpr uint64_t kMaxGroupEntries = uint64_t(1) << 20;  // page indices in all groups
constexpr int kIndexCell = 64;
constexpr uint64_t kMaxIndexCells = uint64_t(1) << 22;
constexpr uint64_t kMaxIndexEntries = uint64_t(1) << 23;

// False with the reason in `why` if the bytes aren't a well-formed manifest. Counts are checked
// against what is left of the data, and against the caps above, before anything is allocated for
// them.
bool parse_manifest(const uint8_t* data, size_t size, Manifest& out, std::string& why);
int texel_bytes(TexelFormat f);
// Where a page's bytes are, for messages: its file, or "<container>@<offset>".
std::string page_location(const Manifest& m, size_t page);
inline bool is_pow2(int v) { return v > 0 && (v & (v - 1)) == 0; }

}  // namespace radical::render::texture_pack

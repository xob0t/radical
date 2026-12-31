// Texture substitution (docs/texture-subst.md): a game port's pack of device-ready texels for the game's serialized
// Texture2D assets. A listed texture is read from the pack instead of its .resS range or inline image data, so a staged
// copy of the data needs none of the stream files only listed textures read. The stored size, format and mips are the
// port's; the logical size (Texture.width and height, sprite rects, UVs) stays the asset's, and shaders see the stored
// size in _TexelSize (Texture2D::sampled_size).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "serialize/classes.h"

namespace radical::gfx {
class Device;
enum class Format : uint8_t;
}
namespace radical::render {
class Texture2D;
}

namespace radical::render::texture_subst {

// A stager that leaves the game's bytes out writes this file in the data folder: the SHA-256 (hex) of the manifest it
// staged with them. The data then can't run without that pack.
constexpr const char* kRequiredName = "radical-textures.required";

// Opens the pack: `explicit_path` (an option or RADICAL_TEXTURE_SUBST) if given ("none": no pack), else the data
// folder's own <data>/radical-textures/manifest.bin if it has one. The manifest is checked whole and its containers
// (regular files beside it, of the manifest's sizes) are held open until close().
// With <data>/radical-textures.required the pack is bound to the data: it must open and be that manifest, and "none"
// is refused. Without it, each listed texture's own texels are checked against the manifest's SHA-256 of them before
// the pack stands in for them (load()).
// False, with the reason logged, when a pack that was asked for, or that the data folder has or requires, doesn't open
// or isn't the one required.
bool open_for_data(const std::string& data_dir, const std::string& explicit_path);
void close();

// Lower-case hex SHA-256 of the open manifest, or empty when no substitution pack is open.
const std::string& digest();

// Fast in-memory check: whether the open pack lists (file, path ID) with kApprovedReadable, before reading the asset.
bool is_approved_readable_listed(const std::string& file, int64_t path_id);

// Whether the pack lists the readable asset (file, path ID), already read as `asset`, as one the port approved (the
// manifest's kApprovedReadable), and the asset's fields are the ones the pack was made from. The port declares the
// game never reads or writes its pixels on the CPU. The texture stays readable until load() uses its stored texels,
// which makes it not readable (isReadable false, as for an asset imported without Read/Write); a substitution
// load() refuses leaves it readable with its own data.
bool approved_readable(const std::string& file, int64_t path_id, const serialize::unity::Texture2D& asset);

// The stored size of the texture (asset file, path ID) the pack lists, for _TexelSize before its texels are read.
bool stored_size(const std::string& file, int64_t path_id, int& width, int& height);
// The stored size, device format and mip count of a pack-listed texture, before its texels are read.
bool stored_desc(const std::string& file, int64_t path_id, int& width, int& height, gfx::Format& format, int& mips);
// Container index and byte range of a pack-listed texture's stored bytes, for ordering sequential reads.
bool stored_location(const std::string& file, int64_t path_id, uint32_t& container, uint64_t& offset,
                     uint64_t* stored_size = nullptr);

struct ReadSpan {
    uint32_t container = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
};

// Scopes coalesced read-ahead for a sorted sequence of pack reads on the main thread (e.g. scene_prewarm).
// Adjacent or nearby entries in the same container (gap <= 32 KiB, combined span <= 512 KiB) are read in one
// PackFolder::read_at call instead of one positional read per texture. Releases its buffer on destruction.
class SequentialReadScope {
public:
    explicit SequentialReadScope(std::vector<ReadSpan> spans);
    ~SequentialReadScope();
    SequentialReadScope(const SequentialReadScope&) = delete;
    SequentialReadScope& operator=(const SequentialReadScope&) = delete;

private:
    bool active_ = false;
};

enum class Load {
    NotListed,  // no pack, or the pack doesn't list it: read the asset's own data
    Loaded,     // the texture holds the stored texels
    Refused,    // listed, but readable and not approved: read the asset's own data
    Mismatch,   // listed, but not the asset the pack was made from: read the asset's own data
    Failed,     // listed and matched, but reading/verifying/decoding the pack's stored bytes failed (OOM, I/O, corrupt)
};

// Reuse the factory's validation of an immutable non-readable asset in a bound pack. On
// NotListed, run normal header validation. Failed means the stored read was already tried.
void remember_bound_header(Texture2D& tex, const serialize::unity::Texture2D& asset);
Load load_bound_header(Texture2D& tex);

// Computes the SHA-256 of the asset's own texel bytes (its stream range or inline image data) without buffering
// them all at once; false if they can't be read.
using SourceHasher = std::function<bool(uint8_t out_sha256[32])>;

// For Texture2D::load_source / stream_upload: the stored texels of the asset (file, path_id), already read as `asset`,
// into `tex`: its pixels, format, mips and stored size. The asset must be the one the pack was made from (name, size,
// format, mips, and its stream range or inline size; in data bound to the pack, inline data may be 0 bytes, which the
// stager cut) and not readable (its pixels are the game's to read and write) unless the pack marks it approved
// readable, which it must then be (approved_readable()). With data that isn't bound to the pack, hash_source's digest
// must match the manifest's SHA-256 of the asset's texels. The stored bytes' SHA-256 is checked and LZ4 decodes to
// exactly the texels' bytes. Loaded also clears `tex.readable`; Failed leaves `tex` as it was.
Load load(Texture2D& tex, const std::string& file, int64_t path_id, const serialize::unity::Texture2D& asset,
          const SourceHasher& hash_source);

// First-use read-ahead (player/first_use.h). find_listed: the manifest's index of the texture (file, path ID), and its
// stored bytes' size; -1 when the pack doesn't list it. prefetch_stored: reads the entry's stored bytes and checks
// their SHA-256, on any thread, and holds them until load() takes them (prefetched_bytes() counts them), unless
// serialize::prefetch::generation() has moved on from `gen` by then.
// drop_prefetched: frees what nothing took (but the indices in `keep`); returns the bytes.
long find_listed(const std::string& file, int64_t path_id, uint64_t* stored_bytes);
bool prefetch_stored(long index, uint64_t gen, bool* stage_open = nullptr);
size_t drop_prefetched(const std::unordered_set<long>* keep = nullptr);
// Non-blocking, zero-allocation drop of prefetched/staged entries for operator new's OOM handler.
// Uses try_lock on the read-ahead map, skips Busy entries safely, and frees buffers outside the lock.
size_t try_drop_prefetched_for_oom() noexcept;
size_t prefetched_bytes();

// Staging (RADICAL_TEXTURE_STAGE=0 turns it off; RADICAL_TEXTURE_STAGE_MIB, default 24): the read-ahead also does a
// big texture's decode, and lays its texels out as the device's memory holds them (gfx::Device::DeviceImageFn, in
// memory of the device's: on the Vita an uncached block outside the C heap), so its first use only copies them into
// device memory. Textures of at least 256 KiB of texels, up to the budget in all, while the C heap keeps 32 MiB free
// besides the decode (a device without an image keeps the decoded texels, in the C heap). prefetch_stored stages what it reads while there is room;
// stage_held stages an entry read earlier (Skip: not held as stored bytes, too small or over the whole budget;
// NoRoom: not now), so a reader can stage the list in order as first uses free room. Order is first use order: a reader
// passes prefetch_stored the same `stage_open` for a job's reads, which it clears at the first texture with no room, so
// none after that one is staged before it. staged_bytes() counts them
// (prefetched_bytes() doesn't); drop_prefetched drops them too, drop_staged only them.
// use_device: the device whose memory layout staging makes (main thread; null: decode only).
enum class Stage { Done, NoRoom, Skip };
Stage stage_held(long index, uint64_t gen);
size_t staged_bytes();
size_t drop_staged();
void use_device(gfx::Device* dev);

// Expands a P4 or P8 paletted payload ([RGBA8 palette | tightly packed row-major indices]) into RGBA8 pixels.
// Validates format, dimensions and input byte length; returns false without reading past src + src_size.
bool expand_paletted_to_rgba8(gfx::Format format, int width, int height, const uint8_t* src, size_t src_size,
                              std::vector<uint8_t>& out);

// The run's figures, logged at the end of the run (player/stats.cpp).
void log_run_end();

// Inspection hooks for unit tests.
bool verify_stored_enabled();
uint64_t stored_hashes_for_test();
uint64_t container_reads_for_test();
// Query C-heap free bytes via the active probe (platform::c_heap_free_bytes, overridable in tests).
int64_t c_heap_free_bytes();
// Test-only override for the C-heap free-bytes probe (default: platform::c_heap_free_bytes).
void set_c_heap_probe_for_test(int64_t (*probe)());
// Test-only helpers to transition a held read-ahead entry into/out of Kind::Busy deterministically.
bool mark_ahead_busy_for_test(long index, size_t busy_bytes);
void clear_ahead_busy_for_test(long index, size_t busy_bytes);

}  // namespace radical::render::texture_subst

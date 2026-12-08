// UnityFS asset bundles (data.unity3d, AssetBundles): compressed builds pack their serialized
// files into one of these.
//
// Layout (big-endian): "UnityFS\0", u32 format (6-8), engine version string, revision string,
// i64 bundle size, u32 compressed / uncompressed size of the blocks info, u32 flags
// (bits 0-5 compression of the blocks info: 0 none, 1 LZMA, 2 LZ4, 3 LZ4HC; 0x40 entries+blocks
// combined; 0x80 blocks info at the end of the file; 0x200 data padded to 16 after the info).
// Format 7+ aligns to 16 before the blocks info. The blocks info holds a 16-byte hash, the block
// list (uncompressed size, compressed size, u16 flags with the same compression bits) and the
// directory (i64 offset, i64 size, u32 flags, path) of members inside the concatenated
// uncompressed block stream.
//
// open_entry() returns an IFile over one member that decompresses blocks on demand (one block
// cached), so SerializedFile reads its metadata and objects without inflating the whole bundle.
// Status: uncompressed and LZ4/LZ4HC blocks are implemented; LZMA blocks return an error (needs a
// decoder such as the public-domain LZMA SDK). Not yet exercised on a real game bundle.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "serialize/io.h"

namespace radical::serialize {

class Bundle {
public:
    struct Block {
        uint32_t uncompressed_size;
        uint32_t compressed_size;
        uint16_t flags;
        uint64_t file_offset;    // where the compressed bytes start in the bundle file
        uint64_t stream_offset;  // where the uncompressed bytes start in the block stream
    };
    struct Entry {
        uint64_t offset;  // in the uncompressed block stream
        uint64_t size;
        uint32_t flags;   // 4 = serialized file
        std::string path;
    };

    static std::unique_ptr<Bundle> open(std::shared_ptr<IFile> file, std::string* error = nullptr);
    static bool is_bundle(IFile& file);

    const std::string& engine_version() const { return engine_version_; }
    const std::string& revision() const { return revision_; }
    uint32_t format() const { return format_; }
    const std::vector<Block>& blocks() const { return blocks_; }
    const std::vector<Entry>& entries() const { return entries_; }

    // An IFile over a member. The bundle must outlive it.
    std::unique_ptr<IFile> open_entry(const Entry& e);
    // Reads len bytes of the uncompressed block stream at offset.
    bool read_stream(uint64_t offset, void* dst, size_t len);

private:
    bool load_block(size_t index);

    std::shared_ptr<IFile> file_;
    std::string engine_version_, revision_;
    uint32_t format_ = 0;
    std::vector<Block> blocks_;
    std::vector<Entry> entries_;
    size_t cached_block_ = SIZE_MAX;
    std::vector<uint8_t> cache_;
};

// Raw LZ4 block decompression. Returns the number of bytes written, or -1 on malformed input.
long lz4_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len);

// Prefix LZ4 block decompression: decodes the first `target_len` bytes into `dst` and stops early,
// avoiding inflating the remainder of a multi-megabyte block when only an early slice is needed.
// Returns the number of bytes written (up to `target_len`), or -1 on malformed input.
long lz4_decompress_partial(const uint8_t* src, size_t src_len, uint8_t* dst, size_t target_len);

}  // namespace radical::serialize

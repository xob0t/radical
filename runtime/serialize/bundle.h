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
// open_entry() returns an IFile over one member that decompresses blocks on demand through a
// thread-safe, byte-bounded LRU block cache, so SerializedFile reads its metadata and objects
// without inflating the whole bundle.
// Status: uncompressed and LZ4/LZ4HC blocks are implemented; LZMA blocks return an error (needs a
// decoder such as the public-domain LZMA SDK).
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/heap_bytes.h"
#include "core/mutex.h"
#include "serialize/io.h"

namespace radical::serialize {

class Bundle : public std::enable_shared_from_this<Bundle> {
public:
#ifdef __vita__
    static constexpr size_t kDefaultCacheBytes = 2u << 20;    // 2 MiB steady-state
    // Bundle entries bypass BlockCache (no 8 MiB duplicate arena during scene load), so give Bundle
    // a 16 MiB scene-load LRU (128 x 128 KiB blocks) -- still 4 MiB lower peak RAM than 12 + 8 MiB.
    static constexpr size_t kSceneLoadCacheBytes = 16u << 20;
#else
    static constexpr size_t kDefaultCacheBytes = 4u << 20;    // 4 MiB steady-state
    static constexpr size_t kSceneLoadCacheBytes = 16u << 20; // 16 MiB during scene loads
#endif
    static constexpr size_t kMaxCoalesceBlocks = 16;
    static constexpr size_t kMaxCoalesceCompressedBytes = 1u << 20;  // 1 MiB max coalesced raw read
    static constexpr size_t kReadAheadStreams = 16;

    // RAII boost for open Bundles during scene loads; restores each bundle's steady budget on exit.
    struct ScopedBoost {
        ScopedBoost() = default;
        explicit ScopedBoost(size_t budget_bytes);
        ScopedBoost(ScopedBoost&& o) noexcept;
        ScopedBoost& operator=(ScopedBoost&& o) noexcept;
        ~ScopedBoost();
        ScopedBoost(const ScopedBoost&) = delete;
        ScopedBoost& operator=(const ScopedBoost&) = delete;
        static ScopedBoost for_scene_load();
    private:
        bool active_ = false;
    };

    // Extends the scene-load cache boost through the rest of the current frame (so post-load Awake,
    // Resources.LoadAll, shader warmup, and texture prewarm hit the warm bundle cache), released at
    // frame end by end_frame_boost() right alongside BlockCache::end_shared_frame().
    static void boost_for_frame();
    static void end_frame_boost();

    // Non-blocking emergency OOM eviction across all open bundles (try_lock only, never allocates).
    static size_t try_release_all_for_oom() noexcept;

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

    static std::shared_ptr<Bundle> open(std::shared_ptr<IFile> file, std::string* error = nullptr);
    static bool is_bundle(IFile& file);

    const std::string& engine_version() const { return engine_version_; }
    const std::string& revision() const { return revision_; }
    uint32_t format() const { return format_; }
    uint64_t stream_size() const { return stream_size_; }
    const std::vector<Block>& blocks() const { return blocks_; }
    const std::vector<Entry>& entries() const { return entries_; }

    // Finds a member by normalized ('\' -> '/', case-insensitive) exact path, falling back to its basename.
    const Entry* find_entry(const std::string& name) const;
    // An IFile over a member. Holds a shared_ptr to the bundle and supports concurrent reads.
    std::unique_ptr<IFile> open_entry(const Entry& e);
    // Reads len bytes of the uncompressed block stream at offset (thread-safe).
    bool read_stream(uint64_t offset, void* dst, size_t len);
    // Computes Unity's IEEE 802.3 CRC32 (poly 0xEDB88320) over the concatenated uncompressed block stream.
    bool compute_uncompressed_crc32(uint32_t& out_crc);

    // Adjusts the decompressed-block LRU cache byte budget (at least 1 block is still kept if larger than the cap).
    void set_cache_budget(size_t max_bytes);
    size_t cache_budget() const;
    size_t cache_bytes() const;
    size_t cached_blocks() const;
    HeapBytes memory_bytes() const;

private:
    Bundle();
public:
    ~Bundle();
private:

    struct CacheSlot {
        size_t index = 0;
        std::vector<uint8_t> data;
    };
    struct ReadAheadStream {
        size_t next_block = SIZE_MAX;
        uint32_t run = 0;
    };

    const std::vector<uint8_t>* load_block_locked(size_t index, size_t hint_end_block);
    bool decompress_into_slot_locked(size_t index, const uint8_t* src, size_t src_len, uint32_t method, size_t need,
                                     std::vector<uint8_t>& out_buf);
    const std::vector<uint8_t>* insert_slot_locked(size_t index, std::vector<uint8_t>&& buf);
    void apply_boost_budget(size_t boost_bytes);
    void restore_steady_budget();

    std::shared_ptr<IFile> file_;
    std::string engine_version_, revision_;
    uint32_t format_ = 0;
    uint64_t stream_size_ = 0;
    std::vector<Block> blocks_;
    std::vector<Entry> entries_;
    std::unordered_map<std::string, size_t> entry_by_path_;
    std::unordered_map<std::string, size_t> entry_by_base_;

    mutable platform::Mutex mutex_;
    std::vector<uint8_t> packed_;
    std::list<CacheSlot> cache_lru_;
    std::unordered_map<size_t, std::list<CacheSlot>::iterator> cache_map_;
    ReadAheadStream ra_streams_[kReadAheadStreams];
    size_t cache_bytes_ = 0;
    size_t cache_budget_ = kDefaultCacheBytes;
    size_t steady_budget_ = kDefaultCacheBytes;
};

// Raw LZ4 block decompression. Returns the number of bytes written, or -1 on malformed input.
long lz4_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len);

// Prefix LZ4 block decompression: decodes the first `target_len` bytes into `dst` and stops early,
// avoiding inflating the remainder of a multi-megabyte block when only an early slice is needed.
// Returns the number of bytes written (up to `target_len`), or -1 if the prefix cannot be decoded
// (truncated token/length/literal bytes needed for the `target_len` prefix or invalid match offset).
// Because liblz4's LZ4_decompress_safe_partial stops immediately once `target_len` output bytes are
// written, compressed bytes beyond what is consumed to produce the `target_len` prefix (including
// the unconsumed tail of a literal run extending past `target_len`) are not validated; callers
// requiring full-block validation must use `lz4_decompress()`.
long lz4_decompress_partial(const uint8_t* src, size_t src_len, uint8_t* dst, size_t target_len);

}  // namespace radical::serialize

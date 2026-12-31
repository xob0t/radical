// Unity SerializedFile reader (format versions 9 to 22; tested on 22, Unity 6).
//
// Layout: a header (big-endian; format 22 widens sizes and offsets to 64 bits), then metadata in
// the file's own endianness: Unity version, target platform, the type table (class id, script
// type index, hashes, optional embedded type tree), the object table (path id, offset, size,
// type index), script references, externals, ref types (20+) and user information. Object data
// follows at data_offset and is read on demand, so opening a 50 MB file only reads its metadata.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "serialize/block_cache.h"
#include "serialize/io.h"
#include "serialize/prefetch.h"
#include "serialize/typetree.h"
#include "core/mutex.h"

namespace radical::serialize {

#ifdef RADICAL_READ_ORDER_TRACE
// Installed on the recording thread only. Includes cache hits and partial object reads.
inline thread_local void (*read_order_observer)(const std::string&, uint64_t, size_t) = nullptr;
#endif

class Schema;
class SchemaSet;

struct SerializedType {
    int32_t class_id = 0;
    bool stripped = false;
    int16_t script_type_index = -1;  // into SerializedFile::scripts(), for MonoBehaviours
    bool has_script_id = false;
    uint8_t script_id[16] = {};
    uint8_t old_type_hash[16] = {};
    std::shared_ptr<const TypeTree> tree;  // embedded type tree, deduplicated across files when present
    std::vector<int32_t> dependencies;  // 21+: indices into ref types
    // ref types only (format 20+): the managed class this entry describes
    std::string class_name, name_space, assembly_name;
};

// Compact 16-byte object index record. Values that exceed the inline bit widths (files with
// objects past 4 GiB from data_offset, objects >= 1 MiB, >= 4095 types, or format < 16 objects
// without a matching type entry) spill into sparse sorted side tables on SerializedFile.
struct ObjectInfo {
    static constexpr uint32_t kOverflowOffset = 0xFFFFFFFFu;
    static constexpr uint32_t kSizeMask = 0x000FFFFFu;    // 20 bits: inline sizes 0..1,048,574
    static constexpr uint32_t kOverflowSize = kSizeMask;
    static constexpr uint32_t kTypeShift = 20;
    static constexpr uint32_t kTypeMask = 0xFFFu;         // 12 bits: inline type indices 0..4094
    static constexpr uint32_t kOverflowType = kTypeMask;

    int64_t path_id = 0;
    uint32_t rel_offset = 0;     // offset - data_offset_, or kOverflowOffset
    uint32_t size_and_type = 0;  // low 20 bits: size (or kOverflowSize); high 12 bits: type_index (or kOverflowType)
};
static_assert(sizeof(ObjectInfo) == 16, "ObjectInfo must stay 16 bytes");

struct ScriptRef {
    int32_t file_index = 0;  // 0 = this file, n = externals()[n - 1]
    int64_t path_id = 0;
};

struct External {
    std::string temp_empty;
    uint8_t guid[16] = {};
    int32_t type = 0;
    std::string path;
};

// Where a type's layout comes from and whether it matches the file's type hash.
struct TypeLayout {
    enum class Source : uint8_t { None, Embedded, Schema };
    const TypeTree* tree = nullptr;
    Source source = Source::None;
    // Schema trees: the tree's MD4 equals the type's OldTypeHash. Embedded trees are trusted.
    // Script types (MonoBehaviour with a script) hash the script's fields, so this stays false.
    bool hash_ok = false;
    bool hash_checked = false;
};

class SerializedFile {
public:
    ~SerializedFile();
    // Parses the header and metadata. The schema for the file's Unity version comes from schemas
    // (may be null: then only embedded type trees are available). When the file has a stripped Unity
    // version ("0.0.0" / empty) and `fallback_unity_version` is non-stripped, that version is stored
    // as `effective_unity_version()` and used to select the schema. On failure returns nullptr and
    // sets *error.
    static std::unique_ptr<SerializedFile> open(std::unique_ptr<IFile> file, std::string name, SchemaSet* schemas,
                                                std::string* error = nullptr,
                                                const std::string* fallback_unity_version = nullptr);
    // True when a SerializedFile's Unity version string was stripped by Unity (empty or "0.0.*").
    static bool is_stripped_version(const std::string& version);
    // A quick check of the header: plausible format version and sizes.
    static bool looks_serialized(IFile& file);

    const std::string& name() const { return name_; }
    uint32_t format() const { return format_; }
    bool big_endian() const { return big_endian_; }
    uint64_t file_size() const { return file_size_; }
    uint64_t data_offset() const { return data_offset_; }
    uint32_t metadata_size() const { return metadata_size_; }
    const std::string& unity_version() const { return unity_version_; }
    // Effective Unity version: `unity_version()` when non-stripped, otherwise the resolved fallback
    // (or loaded schema) version, or the raw `unity_version()` if none was available.
    const std::string& effective_unity_version() const {
        return effective_unity_version_.empty() ? unity_version_ : effective_unity_version_;
    }
    int32_t target_platform() const { return platform_; }
    bool has_type_trees() const { return enable_type_tree_; }
    const std::string& user_information() const { return user_info_; }
    bool is_closing() const noexcept { return closing_.load(std::memory_order_acquire); }
    void mark_closing() noexcept { closing_.store(true, std::memory_order_release); }

    const std::vector<SerializedType>& types() const { return types_; }
    const std::vector<SerializedType>& ref_types() const { return ref_types_; }
    const std::vector<ObjectInfo>& objects() const { return objects_; }
    const std::vector<ScriptRef>& scripts() const { return scripts_; }
    const std::vector<External>& externals() const { return externals_; }

    // Drops the parsed object table (objects_, sorted_indices_, overflow side tables) to reclaim
    // asset_index memory after a scene file finishes loading. File handle, types, scripts, and
    // externals stay intact so read_range() remains valid; ensure_object_table() reloads the table
    // from disk if the scene is loaded again.
    void release_object_table();
    bool ensure_object_table(std::string* error = nullptr);
    bool object_table_released() const { return objects_released_; }

    const ObjectInfo* find(int64_t path_id) const;
    uint64_t object_offset(const ObjectInfo& obj) const;
    uint32_t object_size(const ObjectInfo& obj) const;
    int32_t object_type_index(const ObjectInfo& obj) const;
    int32_t object_class_id(const ObjectInfo& obj) const;
    int16_t object_script_type_index(const ObjectInfo& obj) const;
    // Reads an object's bytes.
    bool read_object(const ObjectInfo& obj, std::vector<uint8_t>& out) const;
    // Reads any byte range of the underlying file (small reads through the shared block cache, block_cache.h).
    bool read_range(uint64_t offset, void* dst, size_t len) const;

    // Read-ahead (prefetch.h): reads `ranges` as few long reads (gaps up to `gap` bytes read through, each read at
    // most `max_run` bytes) and holds them, so read_range() serves them from memory until each object has been read
    // or drop_prefetched(). Safe from another thread while the loader reads the file. Returns the bytes read; stops
    // early (false in *ok) on a failed read or allocation.
    // Each read is kept only while prefetch::generation() is still `gen` (UINT64_MAX: the current one).
    size_t prefetch_ranges(const std::vector<prefetch::Range>& ranges, uint64_t gap, uint64_t max_run, bool* ok = nullptr,
                           uint64_t gen = UINT64_MAX);
    size_t drop_prefetched() { return prefetched_.clear(); }
    size_t prefetched_bytes() const { return prefetched_.bytes(); }
    uint64_t prefetch_served() const { return prefetched_.served(); }
    bool prefetch_holds(uint64_t offset, uint64_t len) const { return prefetched_.holds(offset, len); }

    // Layout for an object: its embedded type tree if the file has one, else the schema's.
    const Schema* schema() const { return schema_; }
    const TypeLayout& layout(const ObjectInfo& obj) const;
    const TypeLayout& layout_for_type(int32_t type_index, int32_t class_id) const;

    struct MemoryStats {
        HeapBytes index;
        HeapBytes types;
        HeapBytes read_cache;
        size_t object_count = 0;
        bool has_read_cache = false;
    };
    MemoryStats memory_stats(std::unordered_set<const TypeTree*>* seen_trees = nullptr) const;
    // True when the underlying IFile has its own block cache (e.g. a UnityFS Bundle entry) and bypasses BlockCache.
    bool is_self_cached() const { return file_ && file_->self_cached(); }
    // Total memory of the process-wide bounded read-ahead cache shared by all SerializedFiles.
    static void shared_read_cache_memory(HeapBytes& bytes, size_t& active_slots);

private:
    SerializedFile() = default;
    bool parse(SchemaSet* schemas, const std::string* fallback_unity_version, std::string* error);
    bool parse_objects(ByteReader& r, std::string* error);
    bool parse_type(ByteReader& r, bool is_ref, SerializedType& t);

    std::unique_ptr<IFile> file_;
    std::string name_;
    uint32_t format_ = 0;
    bool big_endian_ = false;
    uint32_t metadata_size_ = 0;
    uint64_t file_size_ = 0;
    uint64_t data_offset_ = 0;
    std::string unity_version_;
    std::string effective_unity_version_;
    int32_t platform_ = 0;
    bool enable_type_tree_ = true;
    int32_t big_id_enabled_ = 0;
    std::string user_info_;
    struct OverflowType {
        uint32_t index = 0;
        int32_t type_index = -1;
        int32_t class_id = 0;
        int16_t script_type_index = -1;
    };
    uint32_t object_index(const ObjectInfo& obj) const { return static_cast<uint32_t>(&obj - objects_.data()); }
    const OverflowType* find_overflow_type(uint32_t index) const;

    std::vector<SerializedType> types_;
    std::vector<SerializedType> ref_types_;
    std::vector<ObjectInfo> objects_;
    std::vector<std::pair<uint32_t, uint64_t>> overflow_offsets_;
    std::vector<std::pair<uint32_t, uint32_t>> overflow_sizes_;
    std::vector<OverflowType> overflow_types_;
    std::vector<ScriptRef> scripts_;
    std::vector<External> externals_;
    bool objects_sorted_ = true;
    bool objects_released_ = false;
    std::atomic<bool> closing_{false};
    size_t object_table_offset_ = 0;
    size_t object_table_bytes_ = 0;
    std::vector<uint32_t> sorted_indices_;  // populated only when objects_ is not strictly sorted by path_id

    const Schema* schema_ = nullptr;
    mutable std::vector<TypeLayout> layouts_;  // per type index, filled lazily
    mutable std::unordered_map<int32_t, TypeLayout> layouts_by_class_;  // formats < 16
    // Small reads go through the shared block cache (block_cache.h) under this key.
    const uint64_t cache_owner_ = BlockCache::new_owner();
    mutable BlockCache::ReadAhead read_ahead_;
    mutable platform::Mutex io_mutex_;  // a read of file_ through the cache (and any read, if file_ can't take two at once)
    mutable prefetch::Store prefetched_;
};

}  // namespace radical::serialize

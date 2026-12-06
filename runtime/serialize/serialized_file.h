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
#include <vector>

#include "serialize/block_cache.h"
#include "serialize/io.h"
#include "serialize/typetree.h"

namespace radical::serialize {

class Schema;
class SchemaSet;

struct SerializedType {
    int32_t class_id = 0;
    bool stripped = false;
    int16_t script_type_index = -1;  // into SerializedFile::scripts(), for MonoBehaviours
    bool has_script_id = false;
    uint8_t script_id[16] = {};
    uint8_t old_type_hash[16] = {};
    std::unique_ptr<TypeTree> tree;  // embedded type tree, when the file has them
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
    // (may be null: then only embedded type trees are available). On failure returns nullptr and
    // sets *error.
    static std::unique_ptr<SerializedFile> open(std::unique_ptr<IFile> file, std::string name, SchemaSet* schemas,
                                                std::string* error = nullptr);
    // A quick check of the header: plausible format version and sizes.
    static bool looks_serialized(IFile& file);

    const std::string& name() const { return name_; }
    uint32_t format() const { return format_; }
    bool big_endian() const { return big_endian_; }
    uint64_t file_size() const { return file_size_; }
    uint64_t data_offset() const { return data_offset_; }
    uint32_t metadata_size() const { return metadata_size_; }
    const std::string& unity_version() const { return unity_version_; }
    int32_t target_platform() const { return platform_; }
    bool has_type_trees() const { return enable_type_tree_; }
    const std::string& user_information() const { return user_info_; }

    const std::vector<SerializedType>& types() const { return types_; }
    const std::vector<SerializedType>& ref_types() const { return ref_types_; }
    const std::vector<ObjectInfo>& objects() const { return objects_; }
    const std::vector<ScriptRef>& scripts() const { return scripts_; }
    const std::vector<External>& externals() const { return externals_; }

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

    // Temporarily buffers [data_offset(), file_size()) in memory for a bulk random-access pass (such as
    // load_scene), replacing thousands of random block-cache misses with one sequential read. The buffer
    // is released immediately on scope exit (0 bytes retained); files larger than max_bytes fall back to
    // the shared block cache.
    class ScopedPreload {
    public:
        static constexpr size_t kDefaultMaxBytes =
#ifdef __vita__
            16u * 1024u * 1024u;
#else
            32u * 1024u * 1024u;
#endif
        explicit ScopedPreload(const SerializedFile& file, size_t max_bytes = kDefaultMaxBytes);
        ~ScopedPreload();
        ScopedPreload(const ScopedPreload&) = delete;
        ScopedPreload& operator=(const ScopedPreload&) = delete;
        bool active() const { return active_; }

    private:
        const SerializedFile* file_ = nullptr;
        bool active_ = false;
    };

    // Layout for an object: its embedded type tree if the file has one, else the schema's.
    void set_schema(const Schema* schema) { schema_ = schema; }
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
    MemoryStats memory_stats() const;
    // Total memory of the process-wide bounded read-ahead cache shared by all SerializedFiles.
    static void shared_read_cache_memory(HeapBytes& bytes, size_t& active_slots);

private:
    SerializedFile() = default;
    bool parse(SchemaSet* schemas, std::string* error);
    bool parse_type(ByteReader& r, bool is_ref, SerializedType& t);
    bool begin_preload(size_t max_bytes) const;
    void end_preload() const;

    std::unique_ptr<IFile> file_;
    std::string name_;
    uint32_t format_ = 0;
    bool big_endian_ = false;
    uint32_t metadata_size_ = 0;
    uint64_t file_size_ = 0;
    uint64_t data_offset_ = 0;
    std::string unity_version_;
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
    std::vector<uint32_t> sorted_indices_;  // populated only when objects_ is not strictly sorted by path_id

    const Schema* schema_ = nullptr;
    mutable std::vector<TypeLayout> layouts_;  // per type index, filled lazily
    mutable std::unordered_map<int32_t, TypeLayout> layouts_by_class_;  // formats < 16
    // Small reads go through the shared block cache (block_cache.h) under this key.
    const uint64_t cache_owner_ = BlockCache::new_owner();
    mutable BlockCache::ReadAhead read_ahead_;
    mutable std::mutex io_mutex_;  // a read of file_ through the cache
    mutable std::unique_ptr<uint8_t[]> preload_buf_;
    mutable uint64_t preload_offset_ = 0;
    mutable size_t preload_size_ = 0;
    mutable std::atomic<int> preload_depth_{0};
};

}  // namespace radical::serialize

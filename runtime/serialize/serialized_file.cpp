#include "serialize/serialized_file.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "core/log.h"
#include "serialize/schema.h"

namespace radical::serialize {

namespace {

bool fail(std::string* error, const std::string& msg) {
    if (error) *error = msg;
    return false;
}

uint32_t be32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           p[3];
}

// Unity's MonoBehaviour class id: its types carry a script id hash.
constexpr int32_t kMonoBehaviour = 114;

// Bounded process-wide LRU pool for small-object read-ahead windows across all SerializedFiles
// (caps read-cache memory at 4 * 256 KiB = 1 MiB regardless of how many files are touched).
struct ReadCacheSlot {
    const SerializedFile* owner = nullptr;
    uint64_t start = 0;
    size_t len = 0;
    uint64_t lru = 0;
    std::vector<uint8_t> buf;
};

struct ReadCachePool {
    static constexpr size_t kSlots = 4;
    std::mutex mu;
    uint64_t tick = 0;
    ReadCacheSlot slots[kSlots];
};

ReadCachePool& read_cache_pool() {
    static ReadCachePool pool;
    return pool;
}

}  // namespace

SerializedFile::~SerializedFile() {
    ReadCachePool& pool = read_cache_pool();
    std::lock_guard<std::mutex> lock(pool.mu);
    for (ReadCacheSlot& s : pool.slots) {
        if (s.owner == this) {
            s.owner = nullptr;
            s.start = 0;
            s.len = 0;
            s.lru = 0;
        }
    }
}

bool SerializedFile::looks_serialized(IFile& file) {
    uint8_t h[48];
    if (file.size() < 20 || !file.read(0, h, 20)) return false;
    uint32_t version = be32(h + 8);
    if (version < 9 || version > 50) return false;
    if (version >= 22) {
        if (file.size() < 48 || !file.read(0, h, 48)) return false;
        uint64_t size = 0;
        for (int i = 0; i < 8; ++i) size = size << 8 | h[24 + i];
        return size == file.size();
    }
    return be32(h + 4) == file.size();
}

std::unique_ptr<SerializedFile> SerializedFile::open(std::unique_ptr<IFile> file, std::string name,
                                                     SchemaSet* schemas, std::string* error) {
    std::unique_ptr<SerializedFile> sf(new SerializedFile());
    sf->file_ = std::move(file);
    sf->name_ = std::move(name);
    if (!sf->parse(schemas, error)) return nullptr;
    return sf;
}

bool SerializedFile::parse(SchemaSet* schemas, std::string* error) {
    uint8_t h[48] = {};
    if (file_->size() < 20 || !file_->read(0, h, 20)) return fail(error, "file too small for a header");
    metadata_size_ = be32(h + 0);
    file_size_ = be32(h + 4);
    format_ = be32(h + 8);
    data_offset_ = be32(h + 12);
    if (format_ < 9) return fail(error, "format " + std::to_string(format_) + " (metadata at end) not supported");
    if (format_ > 22) RWARN("serialize", "%s: format %u is newer than 22; reading as 22", name_.c_str(), format_);
    big_endian_ = h[16] != 0;
    size_t header_size = 20;
    if (format_ >= 22) {
        if (file_->size() < 48 || !file_->read(0, h, 48)) return fail(error, "truncated format 22 header");
        ByteReader hr(h, 48, true);
        hr.seek(20);
        metadata_size_ = hr.u32();
        file_size_ = hr.u64();
        data_offset_ = hr.u64();
        hr.u64();  // reserved
        header_size = 48;
    }
    if (file_size_ != file_->size())
        RWARN("serialize", "%s: header says %llu bytes, file has %llu", name_.c_str(),
              static_cast<unsigned long long>(file_size_), static_cast<unsigned long long>(file_->size()));
    uint64_t meta_end = header_size + static_cast<uint64_t>(metadata_size_);
    if (meta_end > file_->size() || meta_end > (uint64_t(1) << 31)) return fail(error, "metadata out of range");

    // Read from offset 0 so stream alignment matches absolute file offsets, like Unity's.
    std::vector<uint8_t> meta(static_cast<size_t>(meta_end));
    if (!file_->read(0, meta.data(), meta.size())) return fail(error, "metadata read failed");
    ByteReader r(meta.data(), meta.size(), big_endian_);
    r.seek(header_size);

    if (format_ >= 7) r.cstr(unity_version_);
    if (schemas) schema_ = schemas->get(unity_version_);
    if (format_ >= 8) platform_ = r.i32();
    if (format_ >= 13) enable_type_tree_ = r.boolean();

    int32_t type_count = r.i32();
    if (!r.ok() || type_count < 0 || static_cast<size_t>(type_count) > r.remaining()) return fail(error, "bad type count");
    types_.resize(static_cast<size_t>(type_count));
    for (SerializedType& t : types_)
        if (!parse_type(r, false, t)) return fail(error, "bad type table");

    if (format_ >= 7 && format_ < 14) big_id_enabled_ = r.i32();

    int32_t object_count = r.i32();
    if (!r.ok() || object_count < 0 || static_cast<size_t>(object_count) > r.remaining())
        return fail(error, "bad object count");
    objects_.resize(static_cast<size_t>(object_count));
    objects_sorted_ = true;
    for (uint32_t idx = 0; idx < static_cast<uint32_t>(object_count); ++idx) {
        ObjectInfo& o = objects_[idx];
        if (big_id_enabled_) o.path_id = r.i64();
        else if (format_ < 14) o.path_id = r.i32();
        else {
            r.align(4);
            o.path_id = r.i64();
        }
        if (idx > 0 && objects_[idx - 1].path_id >= o.path_id) objects_sorted_ = false;
        const uint64_t start = format_ >= 22 ? r.u64() : r.u32();
        const uint64_t abs_offset = data_offset_ + start;
        const uint32_t size = r.u32();
        const int32_t type_id = r.i32();
        int32_t type_index = -1;
        int32_t class_id = 0;
        int16_t script_type_index = -1;
        if (format_ < 16) {
            class_id = r.u16();
            for (size_t i = 0; i < types_.size(); ++i)
                if (types_[i].class_id == type_id) { type_index = static_cast<int32_t>(i); break; }
        } else {
            if (type_id < 0 || static_cast<size_t>(type_id) >= types_.size()) return fail(error, "object type index out of range");
            type_index = type_id;
            class_id = types_[static_cast<size_t>(type_id)].class_id;
            script_type_index = types_[static_cast<size_t>(type_id)].script_type_index;
        }
        if (format_ < 11) r.u16();  // isDestroyed
        if (format_ >= 11 && format_ < 17) {
            script_type_index = r.i16();
            if (type_index >= 0) types_[static_cast<size_t>(type_index)].script_type_index = script_type_index;
        }
        if (format_ == 15 || format_ == 16) r.u8();  // stripped
        if (abs_offset > file_->size() || size > file_->size() - abs_offset) return fail(error, "object data out of range");

        if (start < ObjectInfo::kOverflowOffset) {
            o.rel_offset = static_cast<uint32_t>(start);
        } else {
            o.rel_offset = ObjectInfo::kOverflowOffset;
            overflow_offsets_.push_back({idx, abs_offset});
        }
        uint32_t packed_size = size;
        if (size >= ObjectInfo::kOverflowSize) {
            packed_size = ObjectInfo::kOverflowSize;
            overflow_sizes_.push_back({idx, size});
        }
        const bool inline_type =
            type_index >= 0 && static_cast<uint32_t>(type_index) < ObjectInfo::kOverflowType &&
            types_[static_cast<size_t>(type_index)].class_id == class_id &&
            types_[static_cast<size_t>(type_index)].script_type_index == script_type_index;
        uint32_t packed_type = ObjectInfo::kOverflowType;
        if (inline_type) {
            packed_type = static_cast<uint32_t>(type_index);
        } else {
            overflow_types_.push_back({idx, type_index, class_id, script_type_index});
        }
        o.size_and_type = (packed_type << ObjectInfo::kTypeShift) | packed_size;
    }
    if (!r.ok()) return fail(error, "truncated object table");

    if (format_ >= 11) {
        int32_t n = r.i32();
        if (!r.ok() || n < 0 || static_cast<size_t>(n) > r.remaining()) return fail(error, "bad script count");
        scripts_.resize(static_cast<size_t>(n));
        for (ScriptRef& s : scripts_) {
            s.file_index = r.i32();
            if (format_ < 14) s.path_id = r.i32();
            else {
                r.align(4);
                s.path_id = r.i64();
            }
        }
    }

    int32_t ext_count = r.i32();
    if (!r.ok() || ext_count < 0 || static_cast<size_t>(ext_count) > r.remaining()) return fail(error, "bad externals count");
    externals_.resize(static_cast<size_t>(ext_count));
    for (External& e : externals_) {
        if (format_ >= 6) r.cstr(e.temp_empty);
        if (format_ >= 5) {
            r.bytes(e.guid, 16);
            e.type = r.i32();
        }
        r.cstr(e.path);
    }
    if (!r.ok()) return fail(error, "truncated externals");

    if (format_ >= 20) {
        int32_t n = r.i32();
        if (!r.ok() || n < 0 || static_cast<size_t>(n) > r.remaining()) return fail(error, "bad ref type count");
        ref_types_.resize(static_cast<size_t>(n));
        for (SerializedType& t : ref_types_)
            if (!parse_type(r, true, t)) return fail(error, "bad ref type table");
    }
    if (format_ >= 5) r.cstr(user_info_);
    if (!r.ok()) return fail(error, "truncated metadata");

    if (!objects_sorted_) {
        sorted_indices_.resize(objects_.size());
        for (uint32_t i = 0; i < objects_.size(); ++i) sorted_indices_[i] = i;
        std::sort(sorted_indices_.begin(), sorted_indices_.end(), [this](uint32_t a, uint32_t b) {
            const int64_t pa = objects_[a].path_id, pb = objects_[b].path_id;
            return pa != pb ? pa < pb : a < b;
        });
    }
    layouts_.resize(types_.size());
    return true;
}

bool SerializedFile::parse_type(ByteReader& r, bool is_ref, SerializedType& t) {
    t.class_id = r.i32();
    if (format_ >= 16) t.stripped = r.boolean();
    if (format_ >= 17) t.script_type_index = r.i16();
    if (format_ >= 13) {
        if ((is_ref && t.script_type_index >= 0) || (format_ < 16 && t.class_id < 0) ||
            (format_ >= 16 && t.class_id == kMonoBehaviour)) {
            r.bytes(t.script_id, 16);
            t.has_script_id = true;
        }
        r.bytes(t.old_type_hash, 16);
    }
    if (enable_type_tree_) {
        if (format_ >= 12 || format_ == 10) {
            t.tree.reset(new TypeTree());
            const std::unordered_map<uint32_t, std::string>* common = schema_ ? &schema_->common_strings() : nullptr;
            if (!TypeTree::parse_blob(r, format_, common, *t.tree)) return false;
            t.tree->class_id = t.class_id;
        } else {
            RERROR("serialize", "%s: legacy (pre-blob) type trees are not supported", name_.c_str());
            return false;
        }
        if (format_ >= 21) {
            if (is_ref) {
                r.cstr(t.class_name);
                r.cstr(t.name_space);
                r.cstr(t.assembly_name);
            } else {
                int32_t n = r.i32();
                if (n < 0 || static_cast<size_t>(n) > r.remaining() / 4) { r.fail(); return false; }
                t.dependencies.resize(static_cast<size_t>(n));
                for (int32_t& d : t.dependencies) d = r.i32();
            }
        }
    }
    return r.ok();
}

const ObjectInfo* SerializedFile::find(int64_t path_id) const {
    if (objects_sorted_) {
        auto it = std::lower_bound(objects_.begin(), objects_.end(), path_id,
                                   [](const ObjectInfo& o, int64_t id) { return o.path_id < id; });
        return (it != objects_.end() && it->path_id == path_id) ? &(*it) : nullptr;
    }
    auto it = std::upper_bound(sorted_indices_.begin(), sorted_indices_.end(), path_id,
                               [this](int64_t id, uint32_t idx) { return id < objects_[idx].path_id; });
    if (it == sorted_indices_.begin()) return nullptr;
    --it;
    return objects_[*it].path_id == path_id ? &objects_[*it] : nullptr;
}

const SerializedFile::OverflowType* SerializedFile::find_overflow_type(uint32_t index) const {
    auto it = std::lower_bound(overflow_types_.begin(), overflow_types_.end(), index,
                               [](const OverflowType& e, uint32_t idx) { return e.index < idx; });
    return (it != overflow_types_.end() && it->index == index) ? &(*it) : nullptr;
}

uint64_t SerializedFile::object_offset(const ObjectInfo& obj) const {
    if (obj.rel_offset != ObjectInfo::kOverflowOffset) return data_offset_ + obj.rel_offset;
    const uint32_t idx = object_index(obj);
    auto it = std::lower_bound(overflow_offsets_.begin(), overflow_offsets_.end(), idx,
                               [](const auto& p, uint32_t i) { return p.first < i; });
    return (it != overflow_offsets_.end() && it->first == idx) ? it->second : data_offset_;
}

uint32_t SerializedFile::object_size(const ObjectInfo& obj) const {
    const uint32_t sz = obj.size_and_type & ObjectInfo::kSizeMask;
    if (sz != ObjectInfo::kOverflowSize) return sz;
    const uint32_t idx = object_index(obj);
    auto it = std::lower_bound(overflow_sizes_.begin(), overflow_sizes_.end(), idx,
                               [](const auto& p, uint32_t i) { return p.first < i; });
    return (it != overflow_sizes_.end() && it->first == idx) ? it->second : 0;
}

int32_t SerializedFile::object_type_index(const ObjectInfo& obj) const {
    const uint32_t ti = obj.size_and_type >> ObjectInfo::kTypeShift;
    if (ti != ObjectInfo::kOverflowType) return static_cast<int32_t>(ti);
    const OverflowType* ov = find_overflow_type(object_index(obj));
    return ov ? ov->type_index : -1;
}

int32_t SerializedFile::object_class_id(const ObjectInfo& obj) const {
    const uint32_t ti = obj.size_and_type >> ObjectInfo::kTypeShift;
    if (ti != ObjectInfo::kOverflowType) return types_[ti].class_id;
    const OverflowType* ov = find_overflow_type(object_index(obj));
    return ov ? ov->class_id : 0;
}

int16_t SerializedFile::object_script_type_index(const ObjectInfo& obj) const {
    const uint32_t ti = obj.size_and_type >> ObjectInfo::kTypeShift;
    if (ti != ObjectInfo::kOverflowType) return types_[ti].script_type_index;
    const OverflowType* ov = find_overflow_type(object_index(obj));
    return ov ? ov->script_type_index : -1;
}

bool SerializedFile::read_range(uint64_t offset, void* dst, size_t len) const {
    const uint64_t total = file_->size();
    if (offset > total || len > total - offset) return false;
    if (len == 0) return true;
    constexpr size_t kWindow = 256 * 1024;
    constexpr size_t kMaxBuffered = 32 * 1024;
    constexpr uint64_t kAlign = 16 * 1024;
    if (len > kMaxBuffered) return file_->read(offset, dst, len);

    ReadCachePool& pool = read_cache_pool();
    std::lock_guard<std::mutex> lock(pool.mu);
    ReadCacheSlot* own_slot = nullptr;
    ReadCacheSlot* victim = &pool.slots[0];
    for (ReadCacheSlot& s : pool.slots) {
        if (s.owner == this) {
            own_slot = &s;
            if (s.len > 0 && offset >= s.start && offset - s.start <= s.len &&
                len <= s.len - size_t(offset - s.start)) {
                s.lru = ++pool.tick;
                std::memcpy(dst, s.buf.data() + size_t(offset - s.start), len);
                return true;
            }
        }
        if (victim->owner != nullptr && (s.owner == nullptr || s.lru < victim->lru)) victim = &s;
    }

    // Prefer reusing this file's existing slot so one file seeking never evicts other hot files.
    ReadCacheSlot* slot = own_slot ? own_slot : victim;
    const uint64_t fill_start = offset & ~(kAlign - 1);
    const uint64_t avail = total - fill_start;
    const size_t chunk = avail < kWindow ? size_t(avail) : kWindow;
    slot->buf.resize(chunk);
    if (!file_->read(fill_start, slot->buf.data(), chunk)) {
        slot->owner = nullptr;
        slot->start = 0;
        slot->len = 0;
        slot->lru = 0;
        return false;
    }
    slot->owner = this;
    slot->start = fill_start;
    slot->len = chunk;
    slot->lru = ++pool.tick;
    std::memcpy(dst, slot->buf.data() + size_t(offset - fill_start), len);
    return true;
}

bool SerializedFile::read_object(const ObjectInfo& obj, std::vector<uint8_t>& out) const {
    const uint32_t sz = object_size(obj);
    out.resize(sz);
    return read_range(object_offset(obj), out.data(), sz);
}

const TypeLayout& SerializedFile::layout(const ObjectInfo& obj) const {
    return layout_for_type(object_type_index(obj), object_class_id(obj));
}

namespace {
// Whether this is the first file to report class_id's hash mismatch with this schema version.
bool first_mismatch(const std::string& schema_version, int32_t class_id) {
    static std::mutex mu;
    static std::set<std::pair<std::string, int32_t>> seen;
    std::lock_guard<std::mutex> lock(mu);
    return seen.insert({schema_version, class_id}).second;
}
}  // namespace

const TypeLayout& SerializedFile::layout_for_type(int32_t type_index, int32_t class_id) const {
    const bool indexed = format_ >= 16 && type_index >= 0 && static_cast<size_t>(type_index) < layouts_.size();
    TypeLayout& l = indexed ? layouts_[static_cast<size_t>(type_index)] : layouts_by_class_[class_id];
    if (l.hash_checked) return l;
    l.hash_checked = true;
    const SerializedType* t =
        type_index >= 0 && static_cast<size_t>(type_index) < types_.size() ? &types_[static_cast<size_t>(type_index)] : nullptr;
    if (t && t->tree) {
        l.tree = t->tree.get();
        l.source = TypeLayout::Source::Embedded;
        l.hash_ok = true;
        return l;
    }
    if (schema_) l.tree = schema_->tree(class_id);
    if (!l.tree) {
        if (schema_) RWARN("serialize", "%s: no layout for class %d", name_.c_str(), class_id);
        return l;
    }
    l.source = TypeLayout::Source::Schema;
    if (t && format_ >= 13) {
        const bool script = t->class_id == kMonoBehaviour && t->script_type_index >= 0;
        l.hash_ok = !script && std::memcmp(l.tree->layout_hash(), t->old_type_hash, 16) == 0;
        // Once per class and schema, not per file: every file holding the class says the same. The hash is the
        // whole tree's (names, types, versions, flags), so a schema can still read the objects field for field
        // when it differs (Rubinite's Sprite, Texture2D and Mesh read byte-exact with theirs); a layout that
        // doesn't fit shows as read errors.
        if (!script && !l.hash_ok && first_mismatch(schema_->unity_version(), class_id))
            RWARN("serialize",
                  "%s: schema %s's layout of class %d (%s) does not match the file's type hash (logged once per class)",
                  name_.c_str(), schema_->unity_version().c_str(), class_id,
                  schema_->class_name(class_id) ? schema_->class_name(class_id) : "?");
    }
    return l;
}

SerializedFile::MemoryStats SerializedFile::memory_stats() const {
    MemoryStats m;
    m.object_count = objects_.size();
    m.index.add(objects_.capacity() * sizeof(ObjectInfo));
    m.index.add(sorted_indices_.capacity() * sizeof(uint32_t));
    m.index.add(overflow_offsets_.capacity() * sizeof(std::pair<uint32_t, uint64_t>));
    m.index.add(overflow_sizes_.capacity() * sizeof(std::pair<uint32_t, uint32_t>));
    m.index.add(overflow_types_.capacity() * sizeof(OverflowType));

    m.types.add(sizeof(SerializedFile));
    m.types.add(string_heap_bytes(name_));
    m.types.add(string_heap_bytes(unity_version_));
    m.types.add(string_heap_bytes(user_info_));
    auto add_types = [&](const std::vector<SerializedType>& tv) {
        m.types.add(tv.capacity() * sizeof(SerializedType));
        for (const auto& t : tv) {
            if (t.tree) m.types.add(t.tree->memory_bytes());
            m.types.add(t.dependencies.capacity() * sizeof(int32_t));
            m.types.add(string_heap_bytes(t.class_name));
            m.types.add(string_heap_bytes(t.name_space));
            m.types.add(string_heap_bytes(t.assembly_name));
        }
    };
    add_types(types_);
    add_types(ref_types_);
    m.types.add(scripts_.capacity() * sizeof(ScriptRef));
    m.types.add(externals_.capacity() * sizeof(External));
    for (const auto& e : externals_) {
        m.types.add(string_heap_bytes(e.temp_empty));
        m.types.add(string_heap_bytes(e.path));
    }
    m.types.add(layouts_.capacity() * sizeof(TypeLayout));
    m.types.add(layouts_by_class_.bucket_count() * sizeof(void*));
    m.types.add_repeated(layouts_by_class_.size(), sizeof(void*) + sizeof(std::pair<const int32_t, TypeLayout>));

    ReadCachePool& pool = read_cache_pool();
    std::lock_guard<std::mutex> lock(pool.mu);
    for (const ReadCacheSlot& s : pool.slots) {
        if (s.owner == this && s.buf.capacity() > 0) {
            m.has_read_cache = true;
            m.read_cache.add(s.buf.capacity());
        }
    }
    return m;
}

void SerializedFile::shared_read_cache_memory(HeapBytes& bytes, size_t& active_slots) {
    bytes = HeapBytes{};
    active_slots = 0;
    ReadCachePool& pool = read_cache_pool();
    std::lock_guard<std::mutex> lock(pool.mu);
    for (const ReadCacheSlot& s : pool.slots) {
        if (s.buf.capacity() > 0) bytes.add(s.buf.capacity());
        if (s.owner != nullptr && s.len > 0) active_slots++;
    }
}

}  // namespace radical::serialize

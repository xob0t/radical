#include "serialize/schema.h"

#include <cstring>

#include "core/log.h"

namespace radical::serialize {

namespace {

bool read_str(ByteReader& r, std::string& out) {
    uint32_t len = r.u32();
    if (!r.ok() || len > r.remaining()) { r.fail(); return false; }
    out.assign(reinterpret_cast<const char*>(r.cursor()), len);
    r.skip(len);
    return true;
}

bool set_error(std::string* error, const char* msg) {
    if (error) *error = msg;
    return false;
}

}  // namespace

bool Schema::load(IFileSystem& fs, const std::string& path, std::string* error) {
    std::unique_ptr<IFile> f = fs.open(path);
    if (!f) return set_error(error, "schema file not found");
    if (f->size() > (uint64_t(1) << 30)) return set_error(error, "schema file too large");
    std::vector<uint8_t> data(static_cast<size_t>(f->size()));
    if (!f->read(0, data.data(), data.size())) return set_error(error, "schema read failed");
    return load_memory(data.data(), data.size(), error);
}

bool Schema::load_memory(const uint8_t* data, size_t size, std::string* error) {
    ByteReader r(data, size, false);
    char magic[4];
    r.bytes(magic, 4);
    if (!r.ok() || std::memcmp(magic, "RTTS", 4) != 0) return set_error(error, "not an RTTS schema");
    if (r.u32() != 1) return set_error(error, "unsupported schema format version");
    read_str(r, version_);
    read_str(r, source_);

    uint32_t nstr = r.u32();
    if (!r.ok() || nstr > r.remaining() / 4) return set_error(error, "bad string table");
    strings_.resize(nstr);
    for (uint32_t i = 0; i < nstr && r.ok(); ++i) read_str(r, strings_[i]);

    uint32_t ncommon = r.u32();
    if (!r.ok() || ncommon > r.remaining() / 8) return set_error(error, "bad common string table");
    for (uint32_t i = 0; i < ncommon; ++i) {
        uint32_t off = r.u32(), s = r.u32();
        if (s < nstr) common_[off] = strings_[s];
    }

    uint32_t nclass = r.u32();
    if (!r.ok() || nclass > r.remaining() / 28) return set_error(error, "bad class table");
    classes_.resize(nclass);
    for (uint32_t i = 0; i < nclass && r.ok(); ++i) {
        ClassInfo& c = classes_[i];
        c.class_id = r.i32();
        uint32_t name = r.u32(), base = r.u32();
        c.flags = r.u32();
        c.tpk_version = r.u64();
        c.node_count = r.u32();
        if (name >= nstr || base >= nstr) return set_error(error, "bad class string index");
        c.name = strings_[name];
        c.base = strings_[base];
        if (c.node_count > r.remaining() / 20) return set_error(error, "bad node count");
        c.first_node = static_cast<uint32_t>(nodes_.size());
        for (uint32_t k = 0; k < c.node_count; ++k) {
            RawNode n;
            n.level = r.u8();
            n.type_flags = r.u8();
            n.version = r.i16();
            n.type = r.u32();
            n.name = r.u32();
            n.byte_size = r.i32();
            n.meta_flag = r.u32();
            if (n.type >= nstr || n.name >= nstr) return set_error(error, "bad node string index");
            nodes_.push_back(n);
        }
        by_id_[c.class_id] = i;
    }
    if (!r.ok()) return set_error(error, "truncated schema");
    trees_.resize(classes_.size());
    return true;
}

const Schema::ClassInfo* Schema::info(int32_t class_id) const {
    auto it = by_id_.find(class_id);
    return it == by_id_.end() ? nullptr : &classes_[it->second];
}

const char* Schema::class_name(int32_t class_id) const {
    const ClassInfo* c = info(class_id);
    return c ? c->name.c_str() : nullptr;
}

const TypeTree* Schema::tree(int32_t class_id) const {
    auto it = by_id_.find(class_id);
    if (it == by_id_.end()) return nullptr;
    const ClassInfo& c = classes_[it->second];
    if (c.node_count == 0) return nullptr;
    std::unique_ptr<TypeTree>& slot = trees_[it->second];
    if (!slot) {
        std::unique_ptr<TypeTree> t(new TypeTree());
        t->class_id = class_id;
        t->nodes.reserve(c.node_count);
        for (uint32_t k = 0; k < c.node_count; ++k) {
            const RawNode& n = nodes_[c.first_node + k];
            t->add_node(n.level, strings_[n.type].c_str(), strings_[n.name].c_str(), n.byte_size, n.meta_flag,
                        n.version, n.type_flags);
        }
        if (!t->finish()) {
            RERROR("serialize", "schema %s: malformed tree for class %d", version_.c_str(), class_id);
            return nullptr;
        }
        slot = std::move(t);
    }
    return slot.get();
}

SchemaSet::SchemaSet(IFileSystem& fs, std::string dirs) : fs_(fs), dir_(std::move(dirs)) {
    size_t start = 0;
    while (start <= dir_.size()) {
        size_t end = dir_.find(';', start);
        if (end == std::string::npos) end = dir_.size();
        if (end > start) dirs_.push_back(dir_.substr(start, end - start));
        start = end + 1;
    }
    if (dirs_.empty()) dirs_.push_back(dir_);
}

const Schema* SchemaSet::get(const std::string& unity_version) {
    auto r = resolved_.find(unity_version);
    if (r != resolved_.end()) return r->second;

    std::string error;
    const Schema* result = nullptr;
    for (const std::string& dir : dirs_) {
        std::unique_ptr<Schema> s(new Schema());
        std::string e;
        if (s->load(fs_, join_path(dir, unity_version + ".bin"), &e)) {
            if (dirs_.size() > 1) RLOG("serialize", "schema for Unity %s from %s", unity_version.c_str(), dir.c_str());
            result = s.get();
            if (!first_) first_ = result;
            loaded_[unity_version] = std::move(s);
            break;
        }
        if (!error.empty()) error += "; ";
        error += e;
    }
    if (!result && first_) {
        if (same_release(unity_version, first_->unity_version()))
            RLOG("serialize",
                 "no schema for Unity %s; using %s, a build of the same release, whose layouts rarely differ "
                 "(tools/typetrees/gen_schema.py %s writes the exact one)",
                 unity_version.c_str(), first_->unity_version().c_str(), unity_version.c_str());
        else
            RWARN("serialize", "no schema for Unity %s (%s); using %s", unity_version.c_str(), error.c_str(),
                  first_->unity_version().c_str());
        result = first_;
    } else if (!result) {
        RWARN("serialize", "no schema for Unity %s in %s (%s)", unity_version.c_str(), dir_.c_str(), error.c_str());
    }
    resolved_[unity_version] = result;
    return result;
}

bool SchemaSet::same_release(const std::string& a, const std::string& b) {
    // major.minor: up to the second '.'; a version without two dots is no release to compare.
    auto release = [](const std::string& v) {
        const size_t first = v.find('.');
        const size_t second = first == std::string::npos ? std::string::npos : v.find('.', first + 1);
        return second == std::string::npos ? std::string() : v.substr(0, second);
    };
    const std::string ra = release(a);
    return !ra.empty() && ra == release(b);
}

bool SchemaSet::exact(const std::string& unity_version) const {
    return loaded_.count(unity_version) != 0;
}

HeapBytes Schema::memory_bytes() const {
    HeapBytes h;
    h.add(sizeof(Schema));
    h.add(string_heap_bytes(version_));
    h.add(string_heap_bytes(source_));
    h.add(strings_.capacity() * sizeof(std::string));
    for (const auto& s : strings_) h.add(string_heap_bytes(s));
    h.add(common_.bucket_count() * sizeof(void*));
    for (const auto& kv : common_) {
        h.add(sizeof(void*) + sizeof(std::pair<const uint32_t, std::string>));
        h.add(string_heap_bytes(kv.second));
    }
    h.add(classes_.capacity() * sizeof(ClassInfo));
    for (const auto& c : classes_) {
        h.add(string_heap_bytes(c.name));
        h.add(string_heap_bytes(c.base));
    }
    h.add(by_id_.bucket_count() * sizeof(void*));
    h.add_repeated(by_id_.size(), sizeof(void*) + sizeof(std::pair<const int32_t, uint32_t>));
    h.add(nodes_.capacity() * sizeof(RawNode));
    h.add(trees_.capacity() * sizeof(std::unique_ptr<TypeTree>));
    for (const auto& t : trees_)
        if (t) h.add(t->memory_bytes());
    return h;
}

HeapBytes SchemaSet::memory_bytes() const {
    HeapBytes h;
    h.add(loaded_.bucket_count() * sizeof(void*));
    for (const auto& kv : loaded_) {
        h.add(sizeof(void*) + sizeof(size_t) + sizeof(std::pair<const std::string, std::unique_ptr<Schema>>));
        h.add(string_heap_bytes(kv.first));
        if (kv.second) h.add(kv.second->memory_bytes());
    }
    h.add(resolved_.bucket_count() * sizeof(void*));
    for (const auto& kv : resolved_) {
        h.add(sizeof(void*) + sizeof(size_t) + sizeof(std::pair<const std::string, const Schema*>));
        h.add(string_heap_bytes(kv.first));
    }
    return h;
}

}  // namespace radical::serialize

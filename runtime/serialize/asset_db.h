// The set of serialized files of one game's data folder: opens files lazily, resolves PPtrs
// through each file's externals, loads typed objects on demand (cached), reads streamed data
// from .resS/.resource files, and answers Resources.Load lookups from the ResourceManager.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "serialize/classes.h"
#include "serialize/io.h"
#include "serialize/program.h"
#include "serialize/schema.h"
#include "serialize/serialized_file.h"
#include "serialize/value.h"

namespace radical::serialize {

struct ObjectHandle {
    SerializedFile* file = nullptr;
    const ObjectInfo* info = nullptr;
    explicit operator bool() const { return file && info; }
};

class AssetDatabase {
public:
    // data_dir: the game's *_Data folder. schema_dir: where <version>.bin schemas live.
    AssetDatabase(IFileSystem& fs, std::string data_dir, std::string schema_dir);
    ~AssetDatabase();
    AssetDatabase(const AssetDatabase&) = delete;
    AssetDatabase& operator=(const AssetDatabase&) = delete;

    // A file by its name relative to the data folder ("level0", "Resources/unity default
    // resources"), opened on first use. nullptr if it doesn't exist or doesn't parse.
    SerializedFile* file(const std::string& name);
    // Opens globalgamemanagers, every level the BuildSettings lists, and all of their externals.
    // Returns the number of files open.
    size_t discover();
    const std::vector<SerializedFile*>& files() const { return order_; }
    const std::string& data_dir() const { return data_dir_; }
    IFileSystem& file_system() { return fs_; }
    SchemaSet& schemas() { return schemas_; }

    // The data-folder name an external path refers to ("Library/unity default resources" ->
    // "Resources/unity default resources").
    static std::string external_name(const std::string& path);
    SerializedFile* external(SerializedFile* from, int32_t file_id);
    ObjectHandle resolve(SerializedFile* from, const unity::PPtr& p);
    ObjectHandle find(SerializedFile* file, int64_t path_id);

    // Typed load, cached per object. nullptr if the object is missing, of another class, or
    // fails to read.
    template <class T>
    const T* get(ObjectHandle h) {
        if (!h || h.info->class_id != T::kClassId) return nullptr;
        auto it = cache_.find(h.info);
        if (it != cache_.end()) return static_cast<const T*>(it->second.ptr);
        T* obj = new T();
        if (!load_into(h, T::kFields, obj, remainder_of(obj))) {
            delete obj;
            cache_[h.info] = Cached{nullptr, nullptr};
            return nullptr;
        }
        cache_[h.info] = Cached{obj, [](void* p) { delete static_cast<T*>(p); }};
        return obj;
    }
    template <class T>
    const T* get(SerializedFile* from, const unity::PPtr& p) {
        return get<T>(resolve(from, p));
    }

    // Loads into a caller-owned struct, uncached. remainder (optional) receives the bytes the
    // program didn't consume (MonoBehaviour managed fields).
    bool load_into(ObjectHandle h, const FieldTable& table, void* out, std::vector<uint8_t>* remainder = nullptr);
    // The compiled program for an object's type and a table (cached; null if no layout).
    const Program* program(SerializedFile* f, const ObjectInfo& o, const FieldTable& table, bool quiet = false);

    // Generic decode with the walker.
    WalkResult walk(ObjectHandle h, Value& out);
    // m_Name of an object, if its class has one at the top level.
    std::string object_name(ObjectHandle h);

    // Reads streamed bytes (.resS/.resource). The path is resolved like an external.
    bool read_stream(const unity::StreamRef& s, std::vector<uint8_t>& out);
    // Reads bytes inside a serialized file (e.g. Texture2D image data).
    bool read_blob(SerializedFile* f, const BlobRef& b, std::vector<uint8_t>& out);
    // The same from `skip` bytes in: the rest only (false if skip is past the end).
    bool read_stream(const unity::StreamRef& s, uint64_t skip, std::vector<uint8_t>& out);
    bool read_blob(SerializedFile* f, const BlobRef& b, uint64_t skip, std::vector<uint8_t>& out);

    // The ResourceManager from globalgamemanagers.
    const unity::ResourceManager* resource_manager();
    // Resources.Load(path): every container entry whose path matches (case-insensitive).
    // Unity keeps several objects per path when their types differ (e.g. a Texture2D and its Sprite).
    std::vector<ObjectHandle> find_resources(const std::string& path);
    // Resources.LoadAll(path): every container entry whose path equals `path` or starts with `path + "/"`
    // (or all entries when `path` is empty).
    std::vector<ObjectHandle> find_resources_prefix(const std::string& path);

private:
    struct Cached {
        void* ptr;
        void (*del)(void*);
    };
    template <class T>
    static std::vector<uint8_t>* remainder_of(T*) { return nullptr; }
    static std::vector<uint8_t>* remainder_of(unity::MonoBehaviour* m) { return &m->raw; }

    IFile* stream_file(const std::string& path);

    IFileSystem& fs_;
    std::string data_dir_;
    SchemaSet schemas_;
    std::unordered_map<std::string, std::unique_ptr<SerializedFile>> files_;  // by lower-case name
    std::unordered_map<std::string, bool> missing_;
    std::vector<SerializedFile*> order_;
    std::unordered_map<const ObjectInfo*, Cached> cache_;
    std::map<std::pair<const void*, const void*>, std::unique_ptr<Program>> programs_;
    std::unordered_map<std::string, std::unique_ptr<IFile>> streams_;
    std::unordered_map<std::string, std::vector<std::pair<SerializedFile*, unity::PPtr>>> resource_index_;
    bool resource_index_built_ = false;
    std::vector<uint8_t> scratch_;
};

}  // namespace radical::serialize

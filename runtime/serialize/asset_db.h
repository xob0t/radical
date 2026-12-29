// The set of serialized files of one game's data folder: opens files lazily, resolves PPtrs
// through each file's externals, loads typed objects on demand (cached), reads streamed data
// from .resS/.resource files, and answers Resources.Load lookups from the ResourceManager.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "serialize/bundle.h"
#include "serialize/classes.h"
#include "serialize/io.h"
#include "serialize/object_handle.h"
#include "serialize/program.h"
#include "serialize/schema.h"
#include "serialize/serialized_file.h"
#include "serialize/value.h"

namespace radical::serialize {

class AssetDatabase {
public:
    // data_dir: the game's *_Data folder. schema_dir: where <version>.bin schemas live.
    AssetDatabase(IFileSystem& fs, std::string data_dir, std::string schema_dir);
    ~AssetDatabase();
    AssetDatabase(const AssetDatabase&) = delete;
    AssetDatabase& operator=(const AssetDatabase&) = delete;

    // Mounts a runtime UnityFS Bundle (e.g. from AssetBundle.LoadFromFile) alongside data.unity3d
    // and loose files so its members (CAB-* serialized files and .resS/.resource streams) resolve
    // in file(), has_file(), external(), and open_stream(). Rejects the mount (returning false
    // without modifying active maps) if any member path or basename conflicts with an actively
    // mounted bundle, open SerializedFile, or open stream. Idempotent for the exact same Bundle*.
    bool mount_bundle(std::shared_ptr<Bundle> bundle, std::string* conflict_entry = nullptr);
    bool is_bundle_mounted(const Bundle* bundle) const;
    // Unmounts a runtime Bundle. Always removes the bundle and its files/streams from ALL active
    // lookup maps (mounted_bundles_, files_, streams_, order_, and incoming external_cache_ slots)
    // immediately so subsequent loads or reloads of the same CAB-* resolve fresh data.
    // - When `close_files` is true (Unload(true)): destroys the bundle's SerializedFiles/streams and
    //   evicts cached structs and embedded-tree programs. Callers must retire loaded objects first.
    // - When `close_files` is false (Unload(false)): moves the Bundle and any opened SerializedFiles
    //   and streams into a RetiredBundle record (never consulted by active lookups, only by
    //   origin-scoped stream reads for existing assets) until reclaim_retired_bundles() frees it.
    void unmount_bundle(const std::shared_ptr<Bundle>& bundle, bool close_files = true);
    // Reclaims any retired bundles none of whose SerializedFiles appear in `referenced_files`,
    // evicting their caches/programs and freeing their SerializedFiles, streams, and Bundle.
    // If `reclaimed_files` is non-null, appends the raw SerializedFile* pointers being freed so
    // callers can purge any side-table entries (e.g. g_retired_persistent_ids) before reuse.
    size_t reclaim_retired_bundles(const std::unordered_set<const SerializedFile*>& referenced_files,
                                   std::vector<SerializedFile*>* reclaimed_files = nullptr);
    size_t retired_bundle_count() const { return retired_bundles_.size(); }
    // Pins a SerializedFile* across operations that run managed callbacks while holding raw pointers
    // to it (e.g. load_scene_file()). While pin count > 0, unmount_bundle(..., true) immediately
    // removes the bundle from all active lookup maps but defers freeing its SerializedFiles until
    // unpin_file() drops the pin count to 0 and reclaim_retired_bundles() runs.
    void pin_file(const SerializedFile* f);
    void unpin_file(const SerializedFile* f);
    bool is_file_pinned(const SerializedFile* f) const;
    // True when `f` belongs to a bundle whose Unload(true) was deferred only because a file was pinned.
    bool is_file_closing(const SerializedFile* f) const;
    // Returns all files belonging to force-reclaim retired bundles that are now completely unpinned.
    std::vector<SerializedFile*> unpinned_force_reclaim_files() const;
    const std::vector<std::shared_ptr<Bundle>>& mounted_bundles() const { return mounted_bundles_; }
    // All currently open SerializedFiles that were opened from `bundle`.
    std::vector<SerializedFile*> files_from_bundle(const Bundle* bundle) const;
    // The game's Unity version from globalgamemanagers (used as schema fallback for stripped "0.0.0" bundle files).
    const std::string& game_unity_version();

    // A file by its name relative to the data folder ("level0", "Resources/unity default
    // resources") or a mounted bundle member ("CAB-..." / "archive:/CAB-.../CAB-..."),
    // opened on first use. nullptr if it doesn't exist or doesn't parse.
    SerializedFile* file(const std::string& name);
    // Opens/returns `name` strictly from the actively mounted `bundle` generation (returns nullptr
    // if `bundle` is not actively mounted, lacks `name`, or `name` resolves to another source).
    SerializedFile* file_in_bundle(const Bundle* bundle, const std::string& name);
    // Whether a member exists in the overlay dir, loose in data_dir, in data.unity3d, or in a mounted bundle.
    bool has_file(const std::string& name);
    // Opens globalgamemanagers, every level the BuildSettings lists, and all of their externals.
    // Returns the number of files open.
    size_t discover();
    // Opens globalgamemanagers, sharedassets*.assets for every scene in BuildSettings, resources.assets,
    // and all of their externals, without eagerly opening level* scene files. Idempotent.
    size_t discover_shared();
    bool shared_discovered() const { return shared_discovered_; }
    // Drops a file's parsed object table and evicts any decoded cache entries keyed into it.
    // Call only after all ObjectHandles into f have been released (e.g. after load_scene() ends).
    void release_object_table(SerializedFile* f);
    const std::vector<SerializedFile*>& files() const { return order_; }
    const std::string& data_dir() const { return data_dir_; }
    // A folder whose files stand in for the data folder's files of the same name (a port's build output, such as
    // level files without their dead subtrees, docs/scene-cuts.md): file() opens <overlay>/<name> when it exists.
    // Set before the first file() call. Empty: none.
    void set_overlay_dir(std::string dir) { overlay_dir_ = std::move(dir); }
    const std::string& overlay_dir() const { return overlay_dir_; }
    IFileSystem& file_system() { return fs_; }
    SchemaSet& schemas() { return schemas_; }

    // The data-folder name an external path refers to ("Library/unity default resources" ->
    // "Resources/unity default resources").
    static std::string external_name(const std::string& path);
    SerializedFile* external(SerializedFile* from, int32_t file_id);
    // Like external(), but returns nullptr instead of opening an unopened file.
    SerializedFile* external_if_open(SerializedFile* from, int32_t file_id) const;
    ObjectHandle resolve(SerializedFile* from, const unity::PPtr& p);
    ObjectHandle find(SerializedFile* file, int64_t path_id);

    // Typed load, cached per object. nullptr if the object is missing, of another class, or
    // fails to read.
    template <class T>
    const T* get(ObjectHandle h) {
        if (!h || h.class_id() != T::kClassId) return nullptr;
        auto it = cache_.find(h.info);
        if (it != cache_.end()) return static_cast<const T*>(it->second.ptr);
        T* obj = new T();
        if (!load_into(h, T::kFields, obj, remainder_of(obj))) {
            delete obj;
            cache_[h.info] = Cached{nullptr, nullptr, nullptr};
            return nullptr;
        }
        cache_[h.info] = Cached{obj, [](void* p) { delete static_cast<T*>(p); },
                                [](const void* p, HeapBytes& structs, HeapBytes& raw_blobs) {
                                    cached_memory_of(static_cast<const T*>(p), structs, raw_blobs);
                                }};
        return obj;
    }
    template <class T>
    const T* get(SerializedFile* from, const unity::PPtr& p) {
        return get<T>(resolve(from, p));
    }

    // Loads into a caller-owned struct, uncached. remainder (optional) receives the bytes the
    // program didn't consume (MonoBehaviour managed fields).
    bool load_into(ObjectHandle h, const FieldTable& table, void* out, std::vector<uint8_t>* remainder = nullptr);
    // Typed uncached load into a caller-owned struct. Prefer this over get<T>() for one-shot
    // factories so deserialized staging structs and raw MonoBehaviour payloads aren't pinned in cache_.
    template <class T>
    bool load(ObjectHandle h, T& out, bool with_remainder = true) {
        if (!h || h.class_id() != T::kClassId) return false;
        return load_into(h, T::kFields, &out, with_remainder ? remainder_of(&out) : nullptr);
    }
    // The compiled program for an object's type and a table (cached; null if no layout).
    const Program* program(SerializedFile* f, const ObjectInfo& o, const FieldTable& table, bool quiet = false);

    // Generic decode with the walker.
    WalkResult walk(ObjectHandle h, Value& out);
    // m_Name of an object, if its class has one at the top level.
    std::string object_name(ObjectHandle h);

    // Opens a fresh IFile handle for a stream path (.resS/.resource), resolving through external_name
    // and falling back to data.unity3d when present.
    std::unique_ptr<IFile> open_stream(const std::string& path);
    // Origin-scoped variant: if `origin` came from an active or retired bundle that contains `path`,
    // opens the stream from `origin`'s OWN bundle generation (surviving Unload(false) and avoiding
    // aliasing with a replacement bundle loaded at the same CAB-* name), falling back to active lookup.
    std::unique_ptr<IFile> open_stream(const SerializedFile* origin, const std::string& path);
    // Opens `path` strictly from `origin`'s owning active or retired bundle (returns nullptr if
    // `origin` is not bundle-backed or its bundle does not contain `path`).
    std::unique_ptr<IFile> open_bundle_stream(const SerializedFile* origin, const std::string& path);
    // Reads streamed bytes (.resS/.resource). The path is resolved like an external.
    bool read_stream(const unity::StreamRef& s, std::vector<uint8_t>& out);
    bool read_stream(const SerializedFile* origin, const unity::StreamRef& s, std::vector<uint8_t>& out);
    // Reads bytes inside a serialized file (e.g. Texture2D image data).
    bool read_blob(SerializedFile* f, const BlobRef& b, std::vector<uint8_t>& out);
    // The same from `skip` bytes in: the rest only (false if skip is past the end).
    bool read_stream(const unity::StreamRef& s, uint64_t skip, std::vector<uint8_t>& out);
    bool read_stream(const SerializedFile* origin, const unity::StreamRef& s, uint64_t skip, std::vector<uint8_t>& out);
    bool read_blob(SerializedFile* f, const BlobRef& b, uint64_t skip, std::vector<uint8_t>& out);
    // Reads `len` bytes starting `skip` bytes into a stream or blob directly into `dst`.
    bool read_stream_range(const unity::StreamRef& s, uint64_t skip, void* dst, size_t len);
    bool read_stream_range(const SerializedFile* origin, const unity::StreamRef& s, uint64_t skip, void* dst,
                           size_t len);
    bool read_blob_range(SerializedFile* f, const BlobRef& b, uint64_t skip, void* dst, size_t len);

    // The ResourceManager from globalgamemanagers.
    const unity::ResourceManager* resource_manager();
    // Resources.Load(path): every container entry whose path matches (case-insensitive).
    // Unity keeps several objects per path when their types differ (e.g. a Texture2D and its Sprite).
    std::vector<ObjectHandle> find_resources(const std::string& path);
    // Resources.LoadAll(path): every container entry whose path equals `path` or starts with `path + "/"`
    // (or all entries when `path` is empty).
    std::vector<ObjectHandle> find_resources_prefix(const std::string& path);

    struct MemoryStats {
        HeapBytes file_index;
        HeapBytes file_types;
        HeapBytes file_read_caches;
        HeapBytes data_bundle;
        HeapBytes schemas;
        HeapBytes programs;
        HeapBytes cached_structs;
        HeapBytes cached_raw_blobs;
        HeapBytes resource_index;
        HeapBytes scratch;
        size_t total_files = 0;
        size_t read_cache_files = 0;
        size_t total_indexed_objects = 0;
        size_t cached_objects = 0;
        size_t cached_raw_count = 0;
    };
    MemoryStats memory_stats() const;

private:
    struct Cached {
        void* ptr;
        void (*del)(void*);
        void (*mem)(const void*, HeapBytes&, HeapBytes&);
    };
    template <class T>
    static void cached_memory_of(const T*, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(T));
    }
    static void cached_memory_of(const unity::GameObject* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::GameObject));
        structs.add(o->components.capacity() * sizeof(unity::PPtr));
        structs.add(string_heap_bytes(o->name));
    }
    static void cached_memory_of(const unity::Transform* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::Transform));
        structs.add(o->children.capacity() * sizeof(unity::PPtr));
    }
    static void cached_memory_of(const unity::RectTransform* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::RectTransform));
        structs.add(o->children.capacity() * sizeof(unity::PPtr));
    }
    static void cached_memory_of(const unity::PlayableDirector* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::PlayableDirector));
        structs.add(o->scene_bindings.capacity() * sizeof(unity::PlayableDirector::Binding));
        structs.add(o->exposed_references.references.capacity() * sizeof(unity::PlayableDirector::ExposedReference));
        for (const auto& e : o->exposed_references.references) structs.add(string_heap_bytes(e.name));
    }
    static void cached_memory_of(const unity::MonoBehaviour* o, HeapBytes& structs, HeapBytes& raw_blobs) {
        structs.add(sizeof(unity::MonoBehaviour));
        structs.add(string_heap_bytes(o->name));
        raw_blobs.add(o->raw.capacity());
    }
    static void cached_memory_of(const unity::MonoScript* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::MonoScript));
        structs.add(string_heap_bytes(o->name));
        structs.add(string_heap_bytes(o->class_name));
        structs.add(string_heap_bytes(o->name_space));
        structs.add(string_heap_bytes(o->assembly_name));
    }
    static void cached_memory_of(const unity::Texture2D* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::Texture2D));
        structs.add(string_heap_bytes(o->name));
        structs.add(string_heap_bytes(o->stream_data.path));
    }
    static void cached_memory_of(const unity::Material* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::Material));
        structs.add(string_heap_bytes(o->name));
        structs.add(string_heap_bytes(o->shader_keywords));
        structs.add(o->valid_keywords.capacity() * sizeof(std::string));
        for (const auto& k : o->valid_keywords) structs.add(string_heap_bytes(k));
        structs.add(o->tex_envs.capacity() * sizeof(unity::Material::TexProp));
        for (const auto& p : o->tex_envs) structs.add(string_heap_bytes(p.name));
        structs.add(o->ints.capacity() * sizeof(unity::Material::IntProp));
        for (const auto& p : o->ints) structs.add(string_heap_bytes(p.name));
        structs.add(o->floats.capacity() * sizeof(unity::Material::FloatProp));
        for (const auto& p : o->floats) structs.add(string_heap_bytes(p.name));
        structs.add(o->colors.capacity() * sizeof(unity::Material::ColorProp));
        for (const auto& p : o->colors) structs.add(string_heap_bytes(p.name));
    }
    static void cached_memory_of(const unity::Shader* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::Shader));
        structs.add(string_heap_bytes(o->name));
    }
    static void cached_memory_of(const unity::ResourceManager* o, HeapBytes& structs, HeapBytes&) {
        structs.add(sizeof(unity::ResourceManager));
        structs.add(o->container.capacity() * sizeof(unity::ResourceManager::Entry));
        for (const auto& e : o->container) structs.add(string_heap_bytes(e.path));
    }
    template <class T>
    static std::vector<uint8_t>* remainder_of(T*) { return nullptr; }
    static std::vector<uint8_t>* remainder_of(unity::MonoBehaviour* m) { return &m->raw; }

    Bundle* ensure_data_bundle();
    std::unique_ptr<IFile> open_member(const std::string& name, bool check_overlay, bool try_loose_basename,
                                       bool* from_overlay = nullptr, const Bundle** from_bundle = nullptr);
    IFile* stream_file(const std::string& path);
    IFile* stream_file(const SerializedFile* origin, const std::string& path);
    void evict_file_caches(SerializedFile* f);

    struct RetiredBundle {
        // Declared BEFORE files and streams so EntryFiles backed by `bundle` destroy before `bundle`.
        std::shared_ptr<Bundle> bundle;
        std::vector<std::unique_ptr<SerializedFile>> files;
        std::unordered_map<std::string, SerializedFile*> files_by_key;
        std::unordered_map<std::string, std::unique_ptr<IFile>> streams;
        // True when Unload(true) deferred destruction only because a file was pinned on the stack.
        bool force_reclaim_when_unpinned = false;
    };
    SerializedFile* file_in_retired_bundle(RetiredBundle& rb, const std::string& name);

    IFileSystem& fs_;
    std::string data_dir_;
    std::string overlay_dir_;
    SchemaSet schemas_;
    // Declared before files_, streams_, and retired_bundles_ so EntryFiles backed by data.unity3d
    // or mounted bundles are destroyed before the bundles themselves.
    std::shared_ptr<Bundle> data_bundle_;
    bool data_bundle_probed_ = false;
    std::vector<std::shared_ptr<Bundle>> mounted_bundles_;
    std::vector<std::unique_ptr<RetiredBundle>> retired_bundles_;
    std::unordered_map<const SerializedFile*, RetiredBundle*> retired_file_owner_;
    std::unordered_map<const SerializedFile*, uint32_t> file_pins_;
    std::string game_unity_version_;
    bool probing_ggm_ = false;
    std::unordered_map<std::string, std::unique_ptr<SerializedFile>> files_;  // by lower-case name
    std::unordered_map<const SerializedFile*, const Bundle*> file_bundle_;
    std::unordered_map<std::string, bool> missing_;
    std::vector<SerializedFile*> order_;
    struct ExternalSlot {
        bool resolved = false;
        SerializedFile* target = nullptr;
    };
    std::unordered_map<const SerializedFile*, std::vector<ExternalSlot>> external_cache_;
    std::unordered_map<const ObjectInfo*, Cached> cache_;
    std::map<std::pair<const void*, const void*>, std::unique_ptr<Program>> programs_;
    std::unordered_map<std::string, std::unique_ptr<IFile>> streams_;
    std::unordered_map<std::string, const Bundle*> stream_bundle_;
    std::unordered_map<std::string, std::vector<std::pair<SerializedFile*, unity::PPtr>>> resource_index_;
    bool resource_index_built_ = false;
    bool shared_discovered_ = false;
    std::vector<uint8_t> scratch_;
};

}  // namespace radical::serialize

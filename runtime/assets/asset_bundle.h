// Native UnityEngine.AssetBundle object, runtime bundle mounting, asset lookup (m_Container,
// m_MainAsset, m_PreloadTable), and streamed-scene AssetBundle resolution.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/object.h"
#include "serialize/bundle.h"
#include "serialize/classes.h"
#include "serialize/object_handle.h"

struct Il2CppClass;

namespace radical::serialize {
class AssetDatabase;
class SerializedFile;
}  // namespace radical::serialize

namespace radical {

class AssetBundle final : public Object {
public:
    struct ContainerEntry {
        std::string raw_path;
        std::string lower_path;
        serialize::unity::AssetBundle::AssetInfo info;
    };
    struct SceneEntry {
        std::string path;        // e.g. "assets/scenes/foo.unity"
        std::string lower_path;  // normalized lowercase '/'
        std::string name;        // e.g. "foo"
        std::string lower_name;  // lowercase short scene name
        std::string file_name;   // bundle entry path for AssetDatabase::file()
    };

    AssetBundle() : Object(ClassID::AssetBundle, DeferRegister{}) {
        persistent_asset = true;
        register_object();
    }
    ~AssetBundle() override;
    void on_retire() override;

    const std::string& file_path() const { return file_path_; }
    const std::string& canonical_path() const { return canonical_path_; }
    uint64_t file_offset() const { return file_offset_; }
    const std::shared_ptr<serialize::Bundle>& bundle() const { return bundle_; }
    serialize::SerializedFile* main_file() const { return main_file_; }
    bool is_streamed_scene() const { return is_streamed_scene_; }
    const std::vector<ContainerEntry>& container() const { return container_; }
    const std::vector<SceneEntry>& scenes() const { return scenes_; }

    std::vector<std::string> all_asset_names() const;
    std::vector<std::string> all_scene_paths() const;
    bool contains(const std::string& name) const;

    // Resolves `name` (case-insensitive full path, filename, stem, or suffix; empty = all container entries)
    // to serialized ObjectHandles inside this bundle (or cross-bundle externals via `db`).
    std::vector<serialize::ObjectHandle> find_asset_handles(const std::string& name,
                                                            serialize::AssetDatabase& db) const;
    serialize::ObjectHandle main_asset_handle(serialize::AssetDatabase& db) const;

    // Loads native Unity objects matching `name` and optional managed `type` filter via assets::load().
    Object* main_asset() const;
    Object* load_asset(const std::string& name, Il2CppClass* type) const;
    std::vector<Object*> load_asset_with_sub_assets(const std::string& name, Il2CppClass* type) const;

    // Populates metadata from `bundle` mounted in `db`. Exposed for both runtime loading and unit tests.
    bool init_from_bundle(std::shared_ptr<serialize::Bundle> bundle, serialize::AssetDatabase& db,
                          const std::string& source_path, uint64_t source_offset = 0,
                          const std::string& canonical_path = {});

    // Releases bundle references; called by assets::unload_asset_bundle().
    void detach_bundle() {
        bundle_.reset();
        db_ = nullptr;
        main_file_ = nullptr;
        file_offset_ = 0;
        canonical_path_.clear();
        container_.clear();
        scenes_.clear();
        by_path_.clear();
        by_base_.clear();
        by_stem_.clear();
    }
    serialize::AssetDatabase* mounted_db() const { return db_; }

private:
    void cleanup_on_retire_or_destroy();

    std::string file_path_;
    std::string canonical_path_;
    uint64_t file_offset_ = 0;
    std::shared_ptr<serialize::Bundle> bundle_;
    serialize::AssetDatabase* db_ = nullptr;
    serialize::SerializedFile* main_file_ = nullptr;
    serialize::unity::AssetBundle meta_;
    bool is_streamed_scene_ = false;
    std::vector<ContainerEntry> container_;
    std::vector<SceneEntry> scenes_;
    std::unordered_map<std::string, std::vector<size_t>> by_path_;
    std::unordered_map<std::string, std::vector<size_t>> by_base_;
    std::unordered_map<std::string, std::vector<size_t>> by_stem_;
};

RADICAL_OBJECT_CAST_CLASS_ID(AssetBundle, ClassID::AssetBundle);

namespace assets {

struct StreamedSceneMatch {
    AssetBundle* bundle = nullptr;
    std::string scene_path;
    std::string file_name;
};

// Opens a UnityFS bundle from disk (optional byte offset) and mounts it into assets::db().
AssetBundle* load_asset_bundle_from_file(const std::string& path, uint32_t crc = 0, uint64_t offset = 0);
// Opens a UnityFS bundle from an in-memory buffer and mounts it into assets::db().
AssetBundle* load_asset_bundle_from_memory(const uint8_t* data, size_t size, uint32_t crc = 0);
// Mounts an already-opened Bundle into `db` and registers a native AssetBundle object.
AssetBundle* mount_asset_bundle(std::shared_ptr<serialize::Bundle> bundle, serialize::AssetDatabase& db,
                                const std::string& source_path = {}, uint64_t source_offset = 0,
                                const std::string& canonical_path = {});
// Unloads an AssetBundle, unmounting it from AssetDatabase (and destroying loaded assets from it when
// `unload_all_loaded_objects` is true). Destroys `ab`.
void unload_asset_bundle(AssetBundle* ab, bool unload_all_loaded_objects, serialize::AssetDatabase* db_override = nullptr);
void unload_all_asset_bundles(bool unload_all_loaded_objects);
std::vector<AssetBundle*> all_loaded_asset_bundles();

// Reclaims any retired Unload(false) bundles in `db_override` (default: global assets::db()) that no
// live native object still references. Fast O(1) no-op when retired_bundle_count() == 0.
size_t reclaim_unused_retired_bundles(serialize::AssetDatabase* db_override = nullptr);
// Called by deferred asset on_retire() / player::retire(): triggers reclamation immediately unless
// deferred by a RetiredBundleReclaimBatch scope.
void note_possible_retired_bundle_release();

class RetiredBundleReclaimBatch {
public:
    explicit RetiredBundleReclaimBatch(bool active = true);
    ~RetiredBundleReclaimBatch();
    RetiredBundleReclaimBatch(const RetiredBundleReclaimBatch&) = delete;
    RetiredBundleReclaimBatch& operator=(const RetiredBundleReclaimBatch&) = delete;

private:
    bool active_ = false;
};

// Resolves a scene path or name ("Assets/Scenes/Foo.unity", "Scenes/Foo.unity", "Foo", case-insensitive)
// against all currently mounted streamed-scene AssetBundles.
bool find_streamed_scene(const std::string& name_or_path, StreamedSceneMatch& out);

}  // namespace assets

}  // namespace radical

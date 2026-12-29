#include "assets/asset_bundle.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "assets/assets.h"
#include "core/log.h"
#include "core/mutex.h"
#include "player/player.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/block_cache.h"
#include "serialize/io.h"

namespace radical {

namespace {

constexpr uint16_t kDontUnloadUnusedAsset = 32u;

std::string normalize_slash_lower(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return s;
}

std::string strip_leading_slashes(std::string s) {
    size_t i = 0;
    while (i < s.size() && s[i] == '/') ++i;
    return i ? s.substr(i) : s;
}

std::string file_base_name(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string file_stem(const std::string& path) {
    std::string base = file_base_name(path);
    size_t dot = base.find_last_of('.');
    return dot == std::string::npos ? base : base.substr(0, dot);
}

bool ends_with_str(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string strip_unity_ext(const std::string& path) {
    if (path.size() > 6 && ends_with_str(normalize_slash_lower(path), ".unity"))
        return path.substr(0, path.size() - 6);
    return path;
}

std::string scene_short_name(const std::string& path) {
    std::string base = file_base_name(path);
    return strip_unity_ext(base);
}

std::string normalize_fs_path(const std::string& raw) {
    std::string p = raw;
    // Strip file:// URI prefix when Addressables local paths supply one.
    if (p.size() >= 8 && p.compare(0, 8, "file:///") == 0) {
        // On Windows file:///C:/... -> C:/...; on POSIX/Vita file:///path -> /path.
        if (p.size() >= 10 && std::isalpha(static_cast<unsigned char>(p[8])) && p[9] == ':')
            p = p.substr(8);
        else
            p = p.substr(7);
    } else if (p.size() >= 7 && p.compare(0, 7, "file://") == 0) {
        p = p.substr(7);
    }
    return p;
}

// Offset wrapper for AssetBundle.LoadFromFile(path, crc, offset) with offset > 0.
class SliceFile final : public serialize::IFile {
public:
    SliceFile(std::unique_ptr<serialize::IFile> base, uint64_t offset)
        : base_(std::move(base)),
          offset_(offset),
          size_(base_ && offset <= base_->size() ? base_->size() - offset : 0) {}

    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) override {
        if (!base_ || offset > size_ || len > size_ - offset) return false;
        return base_->read(offset_ + offset, dst, len);
    }
    bool concurrent_reads() const override { return base_ && base_->concurrent_reads(); }
    bool self_cached() const override { return base_ && base_->self_cached(); }

private:
    std::unique_ptr<serialize::IFile> base_;
    uint64_t offset_ = 0;
    uint64_t size_ = 0;
};

platform::Mutex g_bundles_mutex;
std::vector<AssetBundle*> g_loaded_bundles;

bool is_shared_assets_entry(const std::string& entry_path) {
    return ends_with_str(normalize_slash_lower(entry_path), ".sharedassets");
}

bool is_stream_entry(const std::string& entry_path) {
    const std::string lower = normalize_slash_lower(entry_path);
    return ends_with_str(lower, ".ress") || ends_with_str(lower, ".resource");
}

// Resolves a streamed scene path inside `bundle` to its scene SerializedFile entry name.
std::string resolve_bundle_scene_file(const serialize::Bundle& bundle,
                                      const serialize::unity::AssetBundle& meta,
                                      const std::string& manifest_file_name,
                                      const std::string& scene_path,
                                      const std::string& lower_scene_path,
                                      const std::string& short_name,
                                      const std::string& lower_short_name) {
    // 1. Check m_SceneHashes (Unity 5.5+ / Unity 6 maps scene path or BuildPlayer-<name> -> CAB hash).
    for (const auto& sh : meta.scene_hashes) {
        const std::string k = strip_leading_slashes(normalize_slash_lower(sh.path));
        if (k == lower_scene_path || k == lower_short_name || k == ("buildplayer-" + lower_short_name) ||
            strip_unity_ext(k) == strip_unity_ext(lower_scene_path)) {
            if (const auto* e = bundle.find_entry(sh.hash)) return e->path;
            if (const auto* e = bundle.find_entry("CAB-" + sh.hash)) return e->path;
        }
    }
    // 2. Classic Unity naming: BuildPlayer-<SceneName> or <SceneName>.
    if (const auto* e = bundle.find_entry("BuildPlayer-" + short_name)) return e->path;
    if (const auto* e = bundle.find_entry(short_name)) return e->path;
    if (const auto* e = bundle.find_entry(scene_path)) return e->path;

    // 3. Fallback: inspect serialized entries (flags & 4) other than the manifest CAB and .sharedAssets.
    const std::string lower_manifest = normalize_slash_lower(file_base_name(manifest_file_name));
    std::vector<std::string> candidates;
    for (const serialize::Bundle::Entry& e : bundle.entries()) {
        if (is_stream_entry(e.path) || is_shared_assets_entry(e.path)) continue;
        if (normalize_slash_lower(file_base_name(e.path)) == lower_manifest) continue;
        if ((e.flags & 4u) != 0u || candidates.empty()) candidates.push_back(e.path);
    }
    if (candidates.size() == 1) return candidates[0];
    for (const std::string& c : candidates) {
        const std::string lc = normalize_slash_lower(file_base_name(c));
        if (lc == lower_short_name || lc == ("buildplayer-" + lower_short_name) ||
            lc.find(lower_short_name) != std::string::npos) {
            return c;
        }
    }
    return candidates.empty() ? std::string() : candidates[0];
}

void boost_io_cache_for_handle(const serialize::ObjectHandle& h) {
    if (h.file && h.file->is_self_cached()) serialize::Bundle::boost_for_frame();
    else serialize::BlockCache::boost_shared_for_frame();
}

}  // namespace

bool AssetBundle::init_from_bundle(std::shared_ptr<serialize::Bundle> bundle, serialize::AssetDatabase& db,
                                   const std::string& source_path) {
    if (!bundle) return false;
    file_path_ = source_path;
    bundle_ = std::move(bundle);
    db_ = &db;
    hide_flags |= kDontUnloadUnusedAsset;

    db.mount_bundle(bundle_);

    // Locate the SerializedFile inside the bundle that contains the AssetBundle metadata object (class 142).
    serialize::SerializedFile* fallback_sf = nullptr;
    const serialize::ObjectInfo* ab_info = nullptr;
    for (const serialize::Bundle::Entry& e : bundle_->entries()) {
        if (is_stream_entry(e.path)) continue;
        // Entries with flags & 4 are serialized files; also probe unmarked entries if no flagged one matched.
        if ((e.flags & 4u) == 0u && fallback_sf != nullptr) continue;
        serialize::SerializedFile* sf = db.file(e.path);
        if (!sf) continue;
        if (!fallback_sf) fallback_sf = sf;
        for (const serialize::ObjectInfo& o : sf->objects()) {
            if (sf->object_class_id(o) == serialize::unity::AssetBundle::kClassId) {
                main_file_ = sf;
                ab_info = &o;
                break;
            }
        }
        if (ab_info) break;
    }
    if (!main_file_) main_file_ = fallback_sf;

    meta_ = serialize::unity::AssetBundle{};
    if (main_file_ && ab_info) {
        db.load(serialize::ObjectHandle{main_file_, ab_info}, meta_);
    }

    if (!meta_.name.empty()) name = meta_.name;
    else if (!meta_.asset_bundle_name.empty()) name = meta_.asset_bundle_name;
    else name = file_base_name(source_path);

    is_streamed_scene_ = meta_.is_streamed_scene;
    container_.clear();
    scenes_.clear();
    by_path_.clear();
    by_base_.clear();
    by_stem_.clear();

    // Detect streamed-scene bundles even if an older Unity version omitted m_IsStreamedSceneAssetBundle.
    if (!is_streamed_scene_ && !meta_.container.empty()) {
        bool all_unity_scenes = true;
        for (const auto& ce : meta_.container) {
            if (!ce.info.asset.null() || !ends_with_str(normalize_slash_lower(ce.path), ".unity")) {
                all_unity_scenes = false;
                break;
            }
        }
        if (all_unity_scenes) is_streamed_scene_ = true;
    }

    std::unordered_set<std::string> seen_scenes;
    const std::string manifest_name = main_file_ ? main_file_->name() : std::string();
    for (const auto& ce : meta_.container) {
        std::string lower = strip_leading_slashes(normalize_slash_lower(ce.path));
        if (is_streamed_scene_) {
            if (!lower.empty() && seen_scenes.insert(lower).second) {
                SceneEntry se;
                se.path = ce.path;
                se.lower_path = lower;
                se.name = scene_short_name(ce.path);
                se.lower_name = normalize_slash_lower(se.name);
                se.file_name = resolve_bundle_scene_file(*bundle_, meta_, manifest_name, se.path, se.lower_path,
                                                         se.name, se.lower_name);
                scenes_.push_back(std::move(se));
            }
        } else {
            const size_t idx = container_.size();
            ContainerEntry entry;
            entry.raw_path = ce.path;
            entry.lower_path = lower;
            entry.info = ce.info;
            container_.push_back(std::move(entry));
            by_path_[lower].push_back(idx);
            const std::string base = file_base_name(lower);
            if (!base.empty()) by_base_[base].push_back(idx);
            const std::string stem = file_stem(lower);
            if (!stem.empty()) by_stem_[stem].push_back(idx);
        }
    }

    if (managed::classes.object) {
        managed_class = assets::engine_class(int32_t(ClassID::AssetBundle));
    }
    RLOG("assetbundle", "mounted '%s' (%s, %zu entries, %zu container assets, %zu scenes)",
         name.c_str(), is_streamed_scene_ ? "streamed-scene" : "assets", bundle_->entries().size(),
         container_.size(), scenes_.size());
    return true;
}

std::vector<std::string> AssetBundle::all_asset_names() const {
    std::vector<std::string> out;
    if (is_streamed_scene_) return out;
    std::unordered_set<std::string> seen;
    out.reserve(container_.size());
    for (const ContainerEntry& e : container_) {
        if (seen.insert(e.lower_path).second) out.push_back(e.raw_path);
    }
    return out;
}

std::vector<std::string> AssetBundle::all_scene_paths() const {
    std::vector<std::string> out;
    out.reserve(scenes_.size());
    for (const SceneEntry& s : scenes_) out.push_back(s.path);
    return out;
}

bool AssetBundle::contains(const std::string& raw_name) const {
    if (is_streamed_scene_ || raw_name.empty()) return false;
    const std::string want = strip_leading_slashes(normalize_slash_lower(raw_name));
    if (by_path_.count(want) || by_base_.count(want) || by_stem_.count(want)) return true;
    for (const ContainerEntry& e : container_) {
        if (e.lower_path.size() > want.size() && e.lower_path[e.lower_path.size() - want.size() - 1] == '/' &&
            ends_with_str(e.lower_path, want)) {
            return true;
        }
        const std::string no_ext = file_stem(e.lower_path);
        if (no_ext == want) return true;
    }
    return false;
}

serialize::ObjectHandle AssetBundle::main_asset_handle(serialize::AssetDatabase& db) const {
    if (!main_file_ || meta_.main_asset.asset.null()) return {};
    return db.resolve(main_file_, meta_.main_asset.asset);
}

std::vector<serialize::ObjectHandle> AssetBundle::find_asset_handles(const std::string& raw_name,
                                                                     serialize::AssetDatabase& db) const {
    std::vector<serialize::ObjectHandle> out;
    if (!main_file_ || is_streamed_scene_) return out;

    auto append_indices = [&](const std::vector<size_t>& idxs) {
        for (size_t idx : idxs) {
            serialize::ObjectHandle h = db.resolve(main_file_, container_[idx].info.asset);
            if (h) out.push_back(h);
        }
    };

    if (raw_name.empty()) {
        // Empty name == LoadAllAssets: return every container entry in order (fallback to main_file objects if none).
        for (const ContainerEntry& e : container_) {
            serialize::ObjectHandle h = db.resolve(main_file_, e.info.asset);
            if (h) out.push_back(h);
        }
        if (out.empty()) {
            for (const serialize::ObjectInfo& o : main_file_->objects()) {
                if (main_file_->object_class_id(o) == serialize::unity::AssetBundle::kClassId) continue;
                out.push_back(serialize::ObjectHandle{main_file_, &o});
            }
        }
        return out;
    }

    const std::string want = strip_leading_slashes(normalize_slash_lower(raw_name));
    // 1. Exact container path match.
    if (auto it = by_path_.find(want); it != by_path_.end()) {
        append_indices(it->second);
        return out;
    }
    // 2. Filename with extension match.
    if (auto it = by_base_.find(want); it != by_base_.end()) {
        append_indices(it->second);
        return out;
    }
    // 3. Filename stem (without extension) match.
    if (auto it = by_stem_.find(want); it != by_stem_.end()) {
        append_indices(it->second);
        return out;
    }
    // 4. Relative suffix match at a '/' boundary (with or without extension).
    for (size_t i = 0; i < container_.size(); ++i) {
        const std::string& lp = container_[i].lower_path;
        if (lp.size() > want.size() && lp[lp.size() - want.size() - 1] == '/' && ends_with_str(lp, want)) {
            if (serialize::ObjectHandle h = db.resolve(main_file_, container_[i].info.asset)) out.push_back(h);
            continue;
        }
        const size_t dot = lp.find_last_of('.');
        if (dot != std::string::npos) {
            const std::string no_ext = lp.substr(0, dot);
            if (no_ext == want ||
                (no_ext.size() > want.size() && no_ext[no_ext.size() - want.size() - 1] == '/' &&
                 ends_with_str(no_ext, want))) {
                if (serialize::ObjectHandle h = db.resolve(main_file_, container_[i].info.asset)) out.push_back(h);
            }
        }
    }
    if (!out.empty()) return out;

    // 5. Fallback: match m_Name of objects directly in main_file_ (covers sub-assets or custom bundles).
    for (const serialize::ObjectInfo& o : main_file_->objects()) {
        if (main_file_->object_class_id(o) == serialize::unity::AssetBundle::kClassId) continue;
        serialize::ObjectHandle h{main_file_, &o};
        if (normalize_slash_lower(db.object_name(h)) == want) out.push_back(h);
    }
    return out;
}

Object* AssetBundle::main_asset() const {
    if (!assets::is_open()) return nullptr;
    serialize::ObjectHandle h = main_asset_handle(assets::db());
    if (!h) return nullptr;
    if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
    return assets::load(h);
}

Object* AssetBundle::load_asset(const std::string& raw_name, Il2CppClass* type) const {
    if (!assets::is_open() || is_streamed_scene_) return nullptr;
    if (raw_name.empty()) {
        Object* m = main_asset();
        if (!m || !type) return m;
        Il2CppClass* k = m->managed_class.load(std::memory_order_acquire);
        if (!k) k = assets::engine_class(assets::class_id_of(m));
        return managed::is_subclass(k, type) ? m : nullptr;
    }
    std::vector<serialize::ObjectHandle> found = find_asset_handles(raw_name, assets::db());
    for (serialize::ObjectHandle h : found) {
        Il2CppClass* k = assets::managed_class_of(h);
        if (!type || managed::is_subclass(k, type)) {
            if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
            return assets::load(h);
        }
    }
    // Asking for a Component subclass on a prefab returns the component on its root GameObject (matching Unity).
    if (type && managed::classes.component && managed::is_subclass(type, managed::classes.component)) {
        for (serialize::ObjectHandle h : found) {
            if (h.class_id() != int32_t(ClassID::GameObject)) continue;
            if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
            if (Component* c = player::get_component(fast_object_cast<GameObject>(assets::load(h)), type)) return c;
        }
    }
    return nullptr;
}

std::vector<Object*> AssetBundle::load_asset_with_sub_assets(const std::string& raw_name, Il2CppClass* type) const {
    std::vector<Object*> out;
    if (!assets::is_open() || is_streamed_scene_) return out;
    std::vector<serialize::ObjectHandle> found = find_asset_handles(raw_name, assets::db());
    std::unordered_set<Object*> seen;
    const bool want_comp = type && managed::classes.component && managed::is_subclass(type, managed::classes.component);
    for (serialize::ObjectHandle h : found) {
        Il2CppClass* k = assets::managed_class_of(h);
        if (!type || managed::is_subclass(k, type)) {
            if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
            if (Object* o = assets::load(h); o && seen.insert(o).second) out.push_back(o);
        } else if (want_comp && h.class_id() == int32_t(ClassID::GameObject)) {
            if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
            if (Component* c = player::get_component(fast_object_cast<GameObject>(assets::load(h)), type);
                c && seen.insert(c).second) {
                out.push_back(c);
            }
        }
    }
    return out;
}

namespace assets {

AssetBundle* mount_asset_bundle(std::shared_ptr<serialize::Bundle> bundle, serialize::AssetDatabase& db,
                                const std::string& source_path) {
    if (!bundle) return nullptr;
    auto* ab = new AssetBundle();
    if (!ab->init_from_bundle(std::move(bundle), db, source_path)) {
        player::destroy_immediate(ab);
        return nullptr;
    }
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        g_loaded_bundles.push_back(ab);
    }
    return ab;
}

AssetBundle* load_asset_bundle_from_file(const std::string& raw_path, uint32_t /*crc*/, uint64_t offset) {
    if (raw_path.empty()) return nullptr;
    const std::string path = normalize_fs_path(raw_path);
    const std::string norm_key = normalize_slash_lower(path);

    // Check if an identical bundle file is already mounted (Unity refuses duplicate mounts of the same bundle).
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        for (AssetBundle* existing : g_loaded_bundles) {
            if (existing && !existing->is_destroyed() && normalize_slash_lower(existing->file_path()) == norm_key) {
                RWARN("assetbundle", "AssetBundle '%s' is already loaded; returning existing instance", path.c_str());
                return existing;
            }
        }
    }

    serialize::AssetDatabase& database = db();
    std::unique_ptr<serialize::IFile> f = database.file_system().open(path);
    if (!f && !database.data_dir().empty()) {
        f = database.file_system().open(serialize::join_path(database.data_dir(), path));
    }
    if (!f) {
        RERROR("assetbundle", "LoadFromFile('%s'): file not found", path.c_str());
        return nullptr;
    }
    if (offset > 0) {
        if (offset >= f->size()) {
            RERROR("assetbundle", "LoadFromFile('%s'): offset %llu exceeds file size %llu", path.c_str(),
                   (unsigned long long)offset, (unsigned long long)f->size());
            return nullptr;
        }
        f = std::make_unique<SliceFile>(std::move(f), offset);
    }
    std::string error;
    std::shared_ptr<serialize::Bundle> bundle = serialize::Bundle::open(std::shared_ptr<serialize::IFile>(std::move(f)), &error);
    if (!bundle) {
        RERROR("assetbundle", "LoadFromFile('%s'): %s", path.c_str(), error.c_str());
        return nullptr;
    }
    return mount_asset_bundle(std::move(bundle), database, path);
}

AssetBundle* load_asset_bundle_from_memory(const uint8_t* data, size_t size, uint32_t /*crc*/) {
    if (!data || size == 0) return nullptr;
    auto mem = std::make_shared<serialize::MemoryFile>(std::vector<uint8_t>(data, data + size));
    std::string error;
    std::shared_ptr<serialize::Bundle> bundle = serialize::Bundle::open(mem, &error);
    if (!bundle) {
        RERROR("assetbundle", "LoadFromMemory(%zu bytes): %s", size, error.c_str());
        return nullptr;
    }
    return mount_asset_bundle(std::move(bundle), db(), "<memory>");
}

void unload_asset_bundle(AssetBundle* ab, bool unload_all_loaded_objects, serialize::AssetDatabase* db_override) {
    if (!ab || ab->is_destroyed()) return;
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        g_loaded_bundles.erase(std::remove(g_loaded_bundles.begin(), g_loaded_bundles.end(), ab),
                               g_loaded_bundles.end());
    }

    std::shared_ptr<serialize::Bundle> bundle = ab->bundle();
    serialize::AssetDatabase* database = db_override ? db_override : ab->mounted_db();
    if (bundle && database) {
        if (unload_all_loaded_objects) {
            std::vector<serialize::SerializedFile*> owned = database->files_from_bundle(bundle.get());
            if (!owned.empty()) {
                std::unordered_set<const serialize::SerializedFile*> owned_set(owned.begin(), owned.end());
                std::vector<int32_t> doomed_ids;
                for (Object* o : loaded()) {
                    if (!o || o->is_destroyed() || o == ab) continue;
                    serialize::ObjectHandle h = handle_of(o);
                    if (h && owned_set.count(h.file)) doomed_ids.push_back(o->instance_id);
                }
                for (int32_t id : doomed_ids) {
                    if (Object* o = find_object(id)) player::destroy_immediate(o);
                }
            }
            database->unmount_bundle(bundle, /*close_files=*/true);
        } else {
            // Keep open SerializedFiles alive if loaded objects still hold lazy references into them,
            // while removing the bundle from mounted_bundles_ so new lookups no longer see it.
            database->unmount_bundle(bundle, /*close_files=*/false);
        }
    }
    ab->detach_bundle();
    player::destroy_immediate(ab);
}

void unload_all_asset_bundles(bool unload_all_loaded_objects) {
    std::vector<AssetBundle*> copy = all_loaded_asset_bundles();
    for (AssetBundle* ab : copy) unload_asset_bundle(ab, unload_all_loaded_objects);
}

std::vector<AssetBundle*> all_loaded_asset_bundles() {
    std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
    std::vector<AssetBundle*> out;
    out.reserve(g_loaded_bundles.size());
    for (AssetBundle* ab : g_loaded_bundles) {
        if (ab && !ab->is_destroyed()) out.push_back(ab);
    }
    return out;
}

bool find_streamed_scene(const std::string& name_or_path, StreamedSceneMatch& out) {
    out = {};
    if (name_or_path.empty()) return false;
    const std::string want = strip_leading_slashes(normalize_slash_lower(name_or_path));
    const std::string want_no_ext = strip_unity_ext(want);

    std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
    // Pass 1: exact full path match ("assets/scenes/foo.unity" or "assets/scenes/foo").
    // Pass 2: path without "assets/" prefix or '/' suffix match ("scenes/foo.unity" or "scenes/foo").
    // Pass 3: short scene name match ("foo").
    for (int pass = 0; pass < 3; ++pass) {
        for (AssetBundle* ab : g_loaded_bundles) {
            if (!ab || ab->is_destroyed() || !ab->is_streamed_scene()) continue;
            for (const AssetBundle::SceneEntry& se : ab->scenes()) {
                if (se.file_name.empty()) continue;
                const std::string sp_no_ext = strip_unity_ext(se.lower_path);
                bool match = false;
                if (pass == 0) {
                    match = (se.lower_path == want || sp_no_ext == want);
                } else if (pass == 1) {
                    if (se.lower_path.size() > want.size() &&
                        se.lower_path[se.lower_path.size() - want.size() - 1] == '/' &&
                        ends_with_str(se.lower_path, want)) {
                        match = true;
                    } else if (sp_no_ext.size() > want_no_ext.size() &&
                               sp_no_ext[sp_no_ext.size() - want_no_ext.size() - 1] == '/' &&
                               ends_with_str(sp_no_ext, want_no_ext)) {
                        match = true;
                    }
                } else {
                    match = (se.lower_name == want || se.lower_name == want_no_ext);
                }
                if (match) {
                    out.bundle = ab;
                    out.scene_path = se.path;
                    out.file_name = se.file_name;
                    return true;
                }
            }
        }
    }
    return false;
}

}  // namespace assets

}  // namespace radical

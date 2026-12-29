#include "assets/asset_bundle.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#ifndef __vita__
#include <filesystem>
#endif
#include <mutex>
#include <unordered_set>

#include "animation/data.h"
#include "animation/objects.h"
#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "core/log.h"
#include "core/mutex.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/shader.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/block_cache.h"
#include "serialize/io.h"
#include "text/font.h"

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

std::string lexical_canonical_path(const std::string& raw) {
    std::string s = raw;
    for (char& c : s)
        if (c == '\\') c = '/';
    std::string prefix;
    size_t pos = 0;
    if (s.size() >= 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':') {
        prefix = s.substr(0, 2);
        pos = 2;
        if (pos < s.size() && s[pos] == '/') {
            prefix.push_back('/');
            ++pos;
        }
    } else if (!s.empty() && s[0] == '/') {
        prefix = "/";
        pos = 1;
    }
    std::vector<std::string> parts;
    while (pos < s.size()) {
        while (pos < s.size() && s[pos] == '/') ++pos;
        if (pos >= s.size()) break;
        size_t end = s.find('/', pos);
        if (end == std::string::npos) end = s.size();
        std::string seg = s.substr(pos, end - pos);
        pos = end;
        if (seg == ".") continue;
        if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") parts.pop_back();
            else if (prefix.empty()) parts.push_back("..");
        } else {
            parts.push_back(std::move(seg));
        }
    }
    std::string out = prefix;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.push_back('/');
        out += parts[i];
    }
#if defined(_WIN32) || defined(__vita__)
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
#endif
    return out;
}

std::string canonical_bundle_path(const std::string& path) {
    if (path.empty()) return {};
#ifndef __vita__
    std::error_code ec;
    auto can = std::filesystem::weakly_canonical(std::filesystem::u8path(path), ec);
    if (!ec) return lexical_canonical_path(can.u8string());
#endif
    return lexical_canonical_path(path);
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
int g_reclaim_batch_depth = 0;
bool g_reclaim_batch_dirty = false;

void collect_live_referenced_files(std::unordered_set<const serialize::SerializedFile*>& referenced) {
    for (Object* o : assets::loaded()) {
        if (!o || o->is_destroyed()) continue;
        if (serialize::ObjectHandle h = assets::handle_of(o)) referenced.insert(h.file);
    }
    auto scan_class = [&](ClassID id, auto&& extract) {
        ObjectSnapshot snap = objects_of_class_raw(id);
        for (Object* o : snap) {
            if (!o || o->is_destroyed()) continue;
            extract(o);
        }
    };
    scan_class(ClassID::TextAsset, [&](Object* o) {
        if (const auto* f = static_cast<const TextAsset*>(o)->lazy_file) referenced.insert(f);
    });
    scan_class(ClassID::AudioClip, [&](Object* o) {
        if (const auto* f = static_cast<const AudioClip*>(o)->resource_file) referenced.insert(f);
    });
    scan_class(ClassID::Texture2D, [&](Object* o) {
        if (const auto* f = static_cast<const render::Texture2D*>(o)->source.file) referenced.insert(f);
    });
    scan_class(ClassID::Cubemap, [&](Object* o) {
        if (const auto* f = static_cast<const render::Cubemap*>(o)->source.file) referenced.insert(f);
    });
    scan_class(ClassID::Mesh, [&](Object* o) {
        if (const auto* f = static_cast<const render::Mesh*>(o)->source().file) referenced.insert(f);
    });
    scan_class(ClassID::AnimationClip, [&](Object* o) {
        const auto* clip = static_cast<const AnimationClip*>(o);
        if (clip->source.file) referenced.insert(clip->source.file);
        if (clip->data && clip->data->file) referenced.insert(clip->data->file);
    });
    scan_class(ClassID::Font, [&](Object* o) {
        const auto* font = static_cast<const text::Font*>(o);
        if (font->data_file) referenced.insert(font->data_file);
        if (font->ref_file) referenced.insert(font->ref_file);
    });
    scan_class(ClassID::Shader, [&](Object* o) {
        const auto* sh = static_cast<const render::Shader*>(o);
        if (sh->data && sh->data->source.file) referenced.insert(sh->data->source.file);
    });
}

bool is_shared_assets_entry(const std::string& entry_path) {
    return ends_with_str(normalize_slash_lower(entry_path), ".sharedassets");
}

bool is_stream_entry(const std::string& entry_path) {
    const std::string lower = normalize_slash_lower(entry_path);
    return ends_with_str(lower, ".ress") || ends_with_str(lower, ".resource");
}

// Resolves a streamed scene path inside `bundle` to its scene SerializedFile entry name.
// Requires an unambiguous match (never silently picks candidates[0] when multiple scenes exist).
std::string resolve_bundle_scene_file(const serialize::Bundle& bundle,
                                      const serialize::unity::AssetBundle& meta,
                                      const std::string& manifest_file_name,
                                      const std::string& bundle_label,
                                      size_t total_scenes_in_bundle,
                                      const std::string& scene_path,
                                      const std::string& lower_scene_path,
                                      const std::string& short_name,
                                      const std::string& lower_short_name) {
    const std::string lower_scene_no_ext = strip_unity_ext(lower_scene_path);

    // 1. Check m_SceneHashes (Unity 5.5+ / Unity 6 maps scene path or BuildPlayer-<name> -> CAB hash).
    // Pass 0: exact path match (with or without .unity); Pass 1: short name / BuildPlayer-<name>.
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<std::string> matches;
        for (const auto& sh : meta.scene_hashes) {
            const std::string k = strip_leading_slashes(normalize_slash_lower(sh.path));
            const bool hit = (pass == 0)
                                 ? (k == lower_scene_path || strip_unity_ext(k) == lower_scene_no_ext)
                                 : (k == lower_short_name || k == ("buildplayer-" + lower_short_name));
            if (!hit) continue;
            const serialize::Bundle::Entry* e = bundle.find_entry(sh.hash);
            if (!e) e = bundle.find_entry("CAB-" + sh.hash);
            if (e && std::find(matches.begin(), matches.end(), e->path) == matches.end())
                matches.push_back(e->path);
        }
        if (matches.size() == 1) return matches[0];
        if (matches.size() > 1) {
            RERROR("assetbundle",
                   "streamed scene '%s' in bundle '%s' matches %zu distinct m_SceneHashes entries ambiguously",
                   scene_path.c_str(), bundle_label.c_str(), matches.size());
            return {};
        }
    }

    // 2. Classic Unity exact entry naming: exact scene path, BuildPlayer-<SceneName>, or <SceneName>.
    if (const auto* e = bundle.find_entry(scene_path)) return e->path;
    if (const auto* e = bundle.find_entry("BuildPlayer-" + short_name)) return e->path;
    if (const auto* e = bundle.find_entry(short_name)) return e->path;

    // 3. Fallback: inspect serialized entries (flags & 4) other than the manifest CAB and .sharedAssets.
    const std::string lower_manifest = normalize_slash_lower(file_base_name(manifest_file_name));
    std::vector<std::string> flagged_candidates;
    std::vector<std::string> unflagged_candidates;
    for (const serialize::Bundle::Entry& e : bundle.entries()) {
        if (is_stream_entry(e.path) || is_shared_assets_entry(e.path)) continue;
        if (normalize_slash_lower(file_base_name(e.path)) == lower_manifest) continue;
        if ((e.flags & 4u) != 0u) flagged_candidates.push_back(e.path);
        else unflagged_candidates.push_back(e.path);
    }
    const std::vector<std::string>& candidates =
        !flagged_candidates.empty() ? flagged_candidates : unflagged_candidates;
    if (candidates.size() == 1 && total_scenes_in_bundle <= 1) return candidates[0];

    // Require a unique exact basename or '/' path-boundary suffix match; never silently pick candidates[0].
    std::vector<std::string> suffix_matches;
    for (const std::string& c : candidates) {
        const std::string lc_full = strip_leading_slashes(normalize_slash_lower(c));
        const std::string lc_base = file_base_name(lc_full);
        const std::string lc_no_ext = strip_unity_ext(lc_full);
        const bool exact_base = (lc_base == lower_short_name || lc_base == ("buildplayer-" + lower_short_name));
        const bool path_suffix =
            (lc_full == lower_scene_path || lc_no_ext == lower_scene_no_ext ||
             (lc_full.size() > lower_scene_path.size() &&
              lc_full[lc_full.size() - lower_scene_path.size() - 1] == '/' &&
              ends_with_str(lc_full, lower_scene_path)) ||
             (lc_no_ext.size() > lower_scene_no_ext.size() &&
              lc_no_ext[lc_no_ext.size() - lower_scene_no_ext.size() - 1] == '/' &&
              ends_with_str(lc_no_ext, lower_scene_no_ext)));
        if (exact_base || path_suffix) suffix_matches.push_back(c);
    }
    if (suffix_matches.size() == 1) return suffix_matches[0];

    RERROR("assetbundle",
           "streamed scene '%s' in bundle '%s' could not be resolved unambiguously (%zu candidate files, %zu matches)",
           scene_path.c_str(), bundle_label.c_str(), candidates.size(), suffix_matches.size());
    return {};
}

void boost_io_cache_for_handle(const serialize::ObjectHandle& h) {
    if (h.file && h.file->is_self_cached()) serialize::Bundle::boost_for_frame();
    else serialize::BlockCache::boost_shared_for_frame();
}

}  // namespace

AssetBundle::~AssetBundle() {
    begin_destroy();
    if (!retired_) cleanup_on_retire_or_destroy();
}

void AssetBundle::on_retire() { cleanup_on_retire_or_destroy(); }

void AssetBundle::cleanup_on_retire_or_destroy() {
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        g_loaded_bundles.erase(std::remove(g_loaded_bundles.begin(), g_loaded_bundles.end(), this),
                               g_loaded_bundles.end());
    }
    std::shared_ptr<serialize::Bundle> bundle = std::move(bundle_);
    serialize::AssetDatabase* database = db_;
    detach_bundle();
    if (bundle && database) {
        database->unmount_bundle(bundle, /*close_files=*/false);
        assets::reclaim_unused_retired_bundles(database);
    }
}

bool AssetBundle::init_from_bundle(std::shared_ptr<serialize::Bundle> bundle, serialize::AssetDatabase& db,
                                   const std::string& source_path, uint64_t source_offset,
                                   const std::string& canonical_path) {
    if (!bundle) return false;
    const std::string label = !source_path.empty() ? source_path : "<memory>";

    // Match Unity: fail cleanly if this Bundle instance or any of its archive member names (CAB-*)
    // are already actively mounted in AssetDatabase, so two AssetBundles never alias main_file_.
    if (db.is_bundle_mounted(bundle.get())) {
        RERROR("assetbundle",
               "The AssetBundle '%s' can't be loaded because another AssetBundle with the same files is already loaded.",
               label.c_str());
        return false;
    }
    std::string conflict;
    if (!db.mount_bundle(bundle, &conflict)) {
        RERROR("assetbundle",
               "The AssetBundle '%s' can't be loaded because another AssetBundle with the same files is already loaded.",
               label.c_str());
        return false;
    }

    file_path_ = source_path;
    canonical_path_ = canonical_path;
    file_offset_ = source_offset;
    bundle_ = std::move(bundle);
    db_ = &db;
    hide_flags |= kDontUnloadUnusedAsset;

    // Locate the SerializedFile inside the bundle that contains the AssetBundle metadata object (class 142).
    const serialize::ObjectInfo* ab_info = nullptr;
    bool probed_flagged = false;
    for (int pass = 0; pass < 2 && !ab_info; ++pass) {
        if (pass == 1 && probed_flagged) break;
        for (const serialize::Bundle::Entry& e : bundle_->entries()) {
            if (is_stream_entry(e.path)) continue;
            const bool flagged = (e.flags & 4u) != 0u;
            if (pass == 0 && !flagged) continue;
            if (pass == 1 && flagged) continue;
            if (flagged) probed_flagged = true;
            serialize::SerializedFile* sf = db.file(e.path);
            if (!sf) continue;
            for (const serialize::ObjectInfo& o : sf->objects()) {
                if (sf->object_class_id(o) == serialize::unity::AssetBundle::kClassId) {
                    main_file_ = sf;
                    ab_info = &o;
                    break;
                }
            }
            if (ab_info) break;
        }
    }

    meta_ = serialize::unity::AssetBundle{};
    if (!main_file_ || !ab_info || !db.load(serialize::ObjectHandle{main_file_, ab_info}, meta_)) {
        RERROR("assetbundle", "Failed to load AssetBundle manifest (class 142) from '%s'", label.c_str());
        db.unmount_bundle(bundle_, /*close_files=*/true);
        detach_bundle();
        return false;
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
    size_t unique_scene_count = 0;
    if (is_streamed_scene_) {
        std::unordered_set<std::string> count_seen;
        for (const auto& ce : meta_.container) {
            std::string lower = strip_leading_slashes(normalize_slash_lower(ce.path));
            if (!lower.empty() && count_seen.insert(lower).second) ++unique_scene_count;
        }
    }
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
                se.file_name = resolve_bundle_scene_file(*bundle_, meta_, manifest_name, name.str(),
                                                         unique_scene_count, se.path, se.lower_path, se.name,
                                                         se.lower_name);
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
                                const std::string& source_path, uint64_t source_offset,
                                const std::string& canonical_path) {
    if (!bundle) return nullptr;
    auto* ab = new AssetBundle();
    if (!ab->init_from_bundle(std::move(bundle), db, source_path, source_offset, canonical_path)) {
        player::destroy_immediate(ab, /*allow_destroying_assets=*/true);
        return nullptr;
    }
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        g_loaded_bundles.push_back(ab);
    }
    return ab;
}

AssetBundle* load_asset_bundle_from_file(const std::string& raw_path, uint32_t crc, uint64_t offset) {
    if (raw_path.empty()) return nullptr;
    const std::string path = normalize_fs_path(raw_path);

    serialize::AssetDatabase& database = db();
    std::string resolved_path = path;
    std::unique_ptr<serialize::IFile> f = database.file_system().open(resolved_path);
    if (!f && !database.data_dir().empty()) {
        resolved_path = serialize::join_path(database.data_dir(), path);
        f = database.file_system().open(resolved_path);
    }
    if (!f) {
        RERROR("assetbundle", "LoadFromFile('%s'): file not found", path.c_str());
        return nullptr;
    }

    const std::string canon_key = canonical_bundle_path(resolved_path);
    // Reject duplicate mounts of the exact same (canonical_path, offset) cleanly (matching Unity).
    // Different offsets in the same container file proceed to open and are checked for CAB-* conflicts.
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        for (AssetBundle* existing : g_loaded_bundles) {
            if (existing && !existing->is_destroyed() && !existing->canonical_path().empty() &&
                existing->canonical_path() == canon_key && existing->file_offset() == offset) {
                RERROR("assetbundle",
                       "The AssetBundle '%s' can't be loaded because another AssetBundle with the same files is already loaded.",
                       path.c_str());
                return nullptr;
            }
        }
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
    std::shared_ptr<serialize::Bundle> bundle =
        serialize::Bundle::open(std::shared_ptr<serialize::IFile>(std::move(f)), &error);
    if (!bundle) {
        RERROR("assetbundle", "LoadFromFile('%s'): %s", path.c_str(), error.c_str());
        return nullptr;
    }
    if (crc != 0) {
        uint32_t actual = 0;
        if (!bundle->compute_uncompressed_crc32(actual) || actual != crc) {
            RERROR("assetbundle", "CRC Mismatch. Provided %x, calculated %x from data. Will not load AssetBundle '%s'",
                   crc, actual, path.c_str());
            return nullptr;
        }
    }
    return mount_asset_bundle(std::move(bundle), database, resolved_path, offset, canon_key);
}

AssetBundle* load_asset_bundle_from_memory(const uint8_t* data, size_t size, uint32_t crc) {
    if (!data || size == 0) return nullptr;
    auto mem = std::make_shared<serialize::MemoryFile>(std::vector<uint8_t>(data, data + size));
    std::string error;
    std::shared_ptr<serialize::Bundle> bundle = serialize::Bundle::open(mem, &error);
    if (!bundle) {
        RERROR("assetbundle", "LoadFromMemory(%zu bytes): %s", size, error.c_str());
        return nullptr;
    }
    if (crc != 0) {
        uint32_t actual = 0;
        if (!bundle->compute_uncompressed_crc32(actual) || actual != crc) {
            RERROR("assetbundle", "CRC Mismatch. Provided %x, calculated %x from data. Will not load AssetBundle '<memory>'",
                   crc, actual);
            return nullptr;
        }
    }
    return mount_asset_bundle(std::move(bundle), db(), "<memory>");
}

namespace {
void retire_assets_backed_by_files(const std::vector<serialize::SerializedFile*>& owned, const Object* exclude = nullptr) {
    if (owned.empty()) return;
    std::unordered_set<const serialize::SerializedFile*> owned_set(owned.begin(), owned.end());
    std::unordered_set<Object*> seen;
    std::vector<Object*> doomed;
    auto add = [&](Object* o) {
        if (o && !o->is_destroyed() && o != exclude && seen.insert(o).second) doomed.push_back(o);
    };
    for (Object* o : loaded()) {
        if (!o || o->is_destroyed() || o == exclude) continue;
        serialize::ObjectHandle h = handle_of(o);
        if (h && owned_set.count(h.file) != 0) add(o);
    }
    auto scan_class = [&](ClassID id, auto&& check) {
        ObjectSnapshot snap = objects_of_class_raw(id);
        for (Object* o : snap) {
            if (o && !o->is_destroyed() && check(o)) add(o);
        }
    };
    scan_class(ClassID::TextAsset, [&](Object* o) {
        return owned_set.count(static_cast<const TextAsset*>(o)->lazy_file) != 0;
    });
    scan_class(ClassID::AudioClip, [&](Object* o) {
        return owned_set.count(static_cast<const AudioClip*>(o)->resource_file) != 0;
    });
    scan_class(ClassID::Texture2D, [&](Object* o) {
        return owned_set.count(static_cast<const render::Texture2D*>(o)->source.file) != 0;
    });
    scan_class(ClassID::Cubemap, [&](Object* o) {
        return owned_set.count(static_cast<const render::Cubemap*>(o)->source.file) != 0;
    });
    scan_class(ClassID::Mesh, [&](Object* o) {
        return owned_set.count(static_cast<const render::Mesh*>(o)->source().file) != 0;
    });
    scan_class(ClassID::AnimationClip, [&](Object* o) {
        const auto* clip = static_cast<const AnimationClip*>(o);
        return owned_set.count(clip->source.file) != 0 ||
               (clip->data && owned_set.count(clip->data->file) != 0);
    });
    scan_class(ClassID::Font, [&](Object* o) {
        const auto* f = static_cast<const text::Font*>(o);
        return owned_set.count(f->data_file) != 0 || owned_set.count(f->ref_file) != 0;
    });
    scan_class(ClassID::Shader, [&](Object* o) {
        const auto* sh = static_cast<const render::Shader*>(o);
        return sh->data && owned_set.count(sh->data->source.file) != 0;
    });
    // Retire all persistent & deferred assets backed by these files BEFORE closing them
    // (player::destroy_immediate refuses persistent_asset objects).
    player::retire_assets_batch(std::move(doomed));
    purge_closed_files(owned);
}

bool g_in_reclaim_retired = false;
}  // namespace

void unload_asset_bundle(AssetBundle* ab, bool unload_all_loaded_objects, serialize::AssetDatabase* db_override) {
    if (!ab || ab->is_destroyed()) return;
    {
        std::lock_guard<platform::Mutex> lock(g_bundles_mutex);
        g_loaded_bundles.erase(std::remove(g_loaded_bundles.begin(), g_loaded_bundles.end(), ab),
                               g_loaded_bundles.end());
    }

    std::shared_ptr<serialize::Bundle> bundle = ab->bundle();
    serialize::AssetDatabase* database = db_override ? db_override : ab->mounted_db();
    // Detach BEFORE unmount/destroy so AssetBundle::on_retire() sees an already-detached bundle
    // and never double-unmounts reentrantly.
    ab->detach_bundle();
    if (bundle && database) {
        if (unload_all_loaded_objects) {
            std::vector<serialize::SerializedFile*> owned = database->files_from_bundle(bundle.get());
            retire_assets_backed_by_files(owned, ab);
            database->unmount_bundle(bundle, /*close_files=*/true);
        } else {
            // Remove the bundle and its CAB-* entries from all active lookup maps immediately,
            // moving its backing storage to retired_bundles_ ONLY if live objects still reference it.
            database->unmount_bundle(bundle, /*close_files=*/false);
            reclaim_unused_retired_bundles(database);
        }
    }
    player::destroy_immediate(ab, /*allow_destroying_assets=*/true);
}

size_t reclaim_unused_retired_bundles(serialize::AssetDatabase* db_override) {
    serialize::AssetDatabase* database = db_override ? db_override : (is_open() ? &db() : nullptr);
    if (!database || database->retired_bundle_count() == 0 || g_in_reclaim_retired) return 0;
    struct ReclaimGuard {
        bool& flag;
        explicit ReclaimGuard(bool& f) : flag(f) { flag = true; }
        ~ReclaimGuard() { flag = false; }
    } guard{g_in_reclaim_retired};
    // If an Unload(true) was deferred only because a SerializedFile was pinned on the stack
    // (e.g. inside load_scene_file()), retire any persistent/deferred assets still referencing
    // those closing files now that they are unpinned, BEFORE freeing the SerializedFiles.
    std::vector<serialize::SerializedFile*> force_files = database->unpinned_force_reclaim_files();
    if (!force_files.empty()) retire_assets_backed_by_files(force_files);
    std::unordered_set<const serialize::SerializedFile*> referenced;
    collect_live_referenced_files(referenced);
    std::vector<serialize::SerializedFile*> reclaimed_files;
    const size_t n = database->reclaim_retired_bundles(referenced, &reclaimed_files);
    if (!reclaimed_files.empty()) purge_closed_files(reclaimed_files);
    return n;
}

void note_possible_retired_bundle_release() {
    if (!is_open() || db().retired_bundle_count() == 0) return;
    if (g_reclaim_batch_depth > 0) {
        g_reclaim_batch_dirty = true;
        return;
    }
    reclaim_unused_retired_bundles();
}

RetiredBundleReclaimBatch::RetiredBundleReclaimBatch(bool active) : active_(active) {
    if (active_) ++g_reclaim_batch_depth;
}

RetiredBundleReclaimBatch::~RetiredBundleReclaimBatch() {
    if (!active_) return;
    if (--g_reclaim_batch_depth == 0 && g_reclaim_batch_dirty) {
        g_reclaim_batch_dirty = false;
        reclaim_unused_retired_bundles();
    }
}

namespace {
const bool g_retire_hook_registered = [] {
    set_object_retire_hook([](Object*) { note_possible_retired_bundle_release(); });
    return true;
}();
}  // namespace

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

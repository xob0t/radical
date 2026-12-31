#include "serialize/asset_db.h"

#include <algorithm>
#include <unordered_set>

#include "core/log.h"
#include "serialize/deferred_source.h"

namespace radical::serialize {

namespace {

bool starts_with(const std::string& s, const char* prefix) {
    size_t n = std::char_traits<char>::length(prefix);
    return s.size() >= n && s.compare(0, n, prefix) == 0;
}

const Field kNameOnlyFields[] = {{"m_Name", FieldKind::String, 0}};
const FieldTable kNameOnly = {"name", kNameOnlyFields, 1};

}  // namespace

void DeferredSourceInfo::remember(ObjectHandle h) {
    file_ = nullptr;
    // Overflow records depend on their original index into the file's side tables.
    // A duplicate path ID must resolve to the same row as an ordinary db.find().
    if (!h || h.info->rel_offset == ObjectInfo::kOverflowOffset ||
        (h.info->size_and_type & ObjectInfo::kSizeMask) == ObjectInfo::kOverflowSize ||
        (h.info->size_and_type >> ObjectInfo::kTypeShift) == ObjectInfo::kOverflowType ||
        h.file->find(h.path_id()) != h.info)
        return;
    info_ = *h.info;
    file_ = h.file;
}

ScopedSourceRead::ScopedSourceRead(AssetDatabase& db, ObjectRef source, const DeferredSourceInfo& saved)
    : db_(db) {
    auto* file = source.file;
    if (!file) return;
    if (file->object_table_released()) {
        if (saved.file_ == file && saved.info_.path_id == source.path_id) {
            handle = {file, &saved.info_};
            return;
        }
        if (!file->ensure_object_table()) return;
        release_ = file;
    }
    handle = db.find(file, source.path_id);
}

ScopedSourceRead::~ScopedSourceRead() {
    if (release_) db_.release_object_table(release_);
}

AssetDatabase::AssetDatabase(IFileSystem& fs, std::string data_dir, std::string schema_dir)
    : fs_(fs), data_dir_(std::move(data_dir)), schemas_(fs, std::move(schema_dir)) {}

AssetDatabase::~AssetDatabase() {
    for (auto& kv : cache_)
        if (kv.second.ptr) kv.second.del(kv.second.ptr);
}

std::string AssetDatabase::external_name(const std::string& path) {
    std::string norm = path;
    for (char& c : norm)
        if (c == '\\') c = '/';
    std::string lower = to_lower(norm);
    // The editor's built-in resources live in Library/ at build time and ship in Resources/.
    if (starts_with(lower, "library/")) return "Resources/" + norm.substr(8);
    if (starts_with(lower, "resources/")) return "Resources/" + norm.substr(10);
    // Bundle members ("archive:/CAB-.../CAB-...") have no folder layout; use the member name.
    if (starts_with(lower, "archive:/")) return base_name(norm);
    return norm;
}

Bundle* AssetDatabase::ensure_data_bundle() {
    if (data_bundle_probed_) return data_bundle_.get();
    data_bundle_probed_ = true;
    std::unique_ptr<IFile> f = fs_.open(join_path(data_dir_, "data.unity3d"));
    if (!f || !Bundle::is_bundle(*f)) return nullptr;
    std::string error;
    data_bundle_ = Bundle::open(std::shared_ptr<IFile>(std::move(f)), &error);
    if (!data_bundle_) {
        RWARN("serialize", "data.unity3d: %s", error.c_str());
        return nullptr;
    }
    RLOG("serialize", "mounted data.unity3d (%zu entries, %zu blocks)", data_bundle_->entries().size(),
         data_bundle_->blocks().size());
    return data_bundle_.get();
}

bool AssetDatabase::is_bundle_mounted(const Bundle* bundle) const {
    if (!bundle) return false;
    for (const auto& existing : mounted_bundles_)
        if (existing.get() == bundle) return true;
    return false;
}

bool AssetDatabase::mount_bundle(std::shared_ptr<Bundle> bundle, std::string* conflict_entry) {
    if (!bundle) return false;
    if (is_bundle_mounted(bundle.get())) return true;

    // Reject duplicate archive member names BEFORE modifying active maps so two bundles never
    // alias the same SerializedFile* or stream in files_ / streams_ (which would UAF on unload).
    for (const Bundle::Entry& e : bundle->entries()) {
        std::string norm = to_lower(e.path);
        for (char& c : norm)
            if (c == '\\') c = '/';
        size_t lead = 0;
        while (lead < norm.size() && norm[lead] == '/') ++lead;
        if (lead) norm.erase(0, lead);
        const std::string base = base_name(norm);

        for (const auto& existing : mounted_bundles_) {
            if (existing->find_entry(e.path) != nullptr ||
                (!base.empty() && existing->find_entry(base) != nullptr)) {
                if (conflict_entry) *conflict_entry = e.path;
                return false;
            }
        }
        if (files_.count(norm) != 0 || (!base.empty() && files_.count(base) != 0)) {
            if (conflict_entry) *conflict_entry = e.path;
            return false;
        }
        if (auto it = streams_.find(norm); it != streams_.end() && it->second != nullptr) {
            if (conflict_entry) *conflict_entry = e.path;
            return false;
        }
        if (!base.empty()) {
            if (auto it = streams_.find(base); it != streams_.end() && it->second != nullptr) {
                if (conflict_entry) *conflict_entry = e.path;
                return false;
            }
        }
    }

    mounted_bundles_.push_back(std::move(bundle));
    // Clear negative lookups so previously missing cross-bundle externals and streams now resolve.
    missing_.clear();
    for (auto& kv : external_cache_) {
        for (ExternalSlot& slot : kv.second) {
            if (slot.resolved && !slot.target) slot.resolved = false;
        }
    }
    for (auto it = streams_.begin(); it != streams_.end();) {
        if (!it->second) it = streams_.erase(it);
        else ++it;
    }
    return true;
}

std::vector<SerializedFile*> AssetDatabase::files_from_bundle(const Bundle* bundle) const {
    std::vector<SerializedFile*> out;
    if (!bundle) return out;
    for (SerializedFile* sf : order_) {
        auto it = file_bundle_.find(sf);
        if (it != file_bundle_.end() && it->second == bundle) out.push_back(sf);
    }
    return out;
}

void AssetDatabase::evict_file_caches(SerializedFile* f) {
    if (!f) return;
    const auto& objs = f->objects();
    if (!objs.empty()) {
        const uintptr_t begin = reinterpret_cast<uintptr_t>(objs.data());
        const uintptr_t end = reinterpret_cast<uintptr_t>(objs.data() + objs.size());
        for (auto it = cache_.begin(); it != cache_.end();) {
            const uintptr_t p = reinterpret_cast<uintptr_t>(it->first);
            if (p >= begin && p < end) {
                if (it->second.ptr) it->second.del(it->second.ptr);
                it = cache_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Embedded TypeTrees may be shared across open files via the TypeTree intern cache.
    // Evict compiled Programs keyed by a TypeTree* only when no surviving SerializedFile in this
    // AssetDatabase still references that TypeTree*.
    std::unordered_set<const void*> dead_trees;
    for (const SerializedType& t : f->types())
        if (t.tree) dead_trees.insert(t.tree.get());
    for (const SerializedType& t : f->ref_types())
        if (t.tree) dead_trees.insert(t.tree.get());
    if (!dead_trees.empty() && !programs_.empty()) {
        auto keep_from = [&](const SerializedFile* other) {
            if (!other || other == f) return;
            for (const SerializedType& t : other->types())
                if (t.tree) dead_trees.erase(t.tree.get());
            for (const SerializedType& t : other->ref_types())
                if (t.tree) dead_trees.erase(t.tree.get());
        };
        for (const auto& kv : files_) {
            if (dead_trees.empty()) break;
            keep_from(kv.second.get());
        }
        for (const auto& rb : retired_bundles_) {
            if (dead_trees.empty()) break;
            if (!rb) continue;
            for (const auto& sf : rb->files) {
                if (dead_trees.empty()) break;
                keep_from(sf.get());
            }
        }
        if (!dead_trees.empty()) {
            for (auto it = programs_.begin(); it != programs_.end();) {
                if (dead_trees.count(it->first.first)) it = programs_.erase(it);
                else ++it;
            }
        }
    }
}

void AssetDatabase::pin_file(const SerializedFile* f) {
    if (f) ++file_pins_[f];
}

void AssetDatabase::unpin_file(const SerializedFile* f) {
    if (!f) return;
    auto it = file_pins_.find(f);
    if (it == file_pins_.end()) return;
    if (--it->second == 0) file_pins_.erase(it);
}

bool AssetDatabase::is_file_pinned(const SerializedFile* f) const {
    if (!f) return false;
    auto it = file_pins_.find(f);
    return it != file_pins_.end() && it->second > 0;
}

bool AssetDatabase::is_file_closing(const SerializedFile* f) const {
    if (!f) return false;
    auto it = retired_file_owner_.find(f);
    return it != retired_file_owner_.end() && it->second && it->second->force_reclaim_when_unpinned;
}

std::vector<SerializedFile*> AssetDatabase::unpinned_force_reclaim_files() const {
    std::vector<SerializedFile*> out;
    for (const auto& rb : retired_bundles_) {
        if (!rb || !rb->force_reclaim_when_unpinned) continue;
        bool any_pinned = false;
        for (const auto& sf : rb->files) {
            if (is_file_pinned(sf.get())) {
                any_pinned = true;
                break;
            }
        }
        if (any_pinned) continue;
        for (const auto& sf : rb->files) {
            if (sf) out.push_back(sf.get());
        }
    }
    return out;
}

void AssetDatabase::unmount_bundle(const std::shared_ptr<Bundle>& bundle, bool close_files) {
    if (!bundle) return;
    const Bundle* target = bundle.get();
    mounted_bundles_.erase(std::remove_if(mounted_bundles_.begin(), mounted_bundles_.end(),
                                          [target](const std::shared_ptr<Bundle>& b) { return b.get() == target; }),
                           mounted_bundles_.end());

    std::unordered_set<SerializedFile*> owned_files;
    for (auto it = file_bundle_.begin(); it != file_bundle_.end();) {
        if (it->second == target) {
            owned_files.insert(const_cast<SerializedFile*>(it->first));
            it = file_bundle_.erase(it);
        } else {
            ++it;
        }
    }
    bool any_pinned = false;
    for (SerializedFile* sf : owned_files) {
        if (is_file_pinned(sf)) {
            any_pinned = true;
            break;
        }
    }
    const bool destroy_now = close_files && !any_pinned;

    if (!owned_files.empty()) {
        std::vector<std::unique_ptr<SerializedFile>> closing_files;
        if (destroy_now) {
            // Detach all closing files from files_ first (while keeping them alive in closing_files)
            // so evict_file_caches() only preserves Programs referenced by surviving files.
            for (auto it = files_.begin(); it != files_.end();) {
                if (owned_files.count(it->second.get())) {
                    closing_files.push_back(std::move(it->second));
                    it = files_.erase(it);
                } else {
                    ++it;
                }
            }
            for (const auto& sf : closing_files) {
                sf->mark_closing();
                evict_file_caches(sf.get());
                external_cache_.erase(sf.get());
            }
            for (auto& kv : external_cache_) {
                for (ExternalSlot& slot : kv.second) {
                    if (slot.target && owned_files.count(slot.target)) {
                        slot.target = nullptr;
                        slot.resolved = false;
                    }
                }
            }
        } else {
            // Preserve intra-bundle external_cache_ links between SerializedFiles of the SAME
            // retiring bundle; clear cross-bundle links in both directions so active files never
            // stay bound to retired files and retired files do not hold stale external links.
            for (auto& kv : external_cache_) {
                const bool owner_in_bundle = (owned_files.count(const_cast<SerializedFile*>(kv.first)) != 0);
                for (ExternalSlot& slot : kv.second) {
                    if (!slot.target) continue;
                    const bool target_in_bundle = (owned_files.count(slot.target) != 0);
                    if (owner_in_bundle != target_in_bundle) {
                        slot.target = nullptr;
                        slot.resolved = false;
                    }
                }
            }
        }
        order_.erase(std::remove_if(order_.begin(), order_.end(),
                                    [&](SerializedFile* sf) { return owned_files.count(sf) != 0; }),
                     order_.end());
    }
    if (destroy_now) {
        for (auto it = stream_bundle_.begin(); it != stream_bundle_.end();) {
            if (it->second == target) {
                streams_.erase(it->first);
                it = stream_bundle_.erase(it);
            } else {
                ++it;
            }
        }
        missing_.clear();
        return;
    }

    auto rb = std::make_unique<RetiredBundle>();
    rb->bundle = bundle;
    rb->force_reclaim_when_unpinned = close_files;
    if (!owned_files.empty()) {
        for (auto it = files_.begin(); it != files_.end();) {
            if (owned_files.count(it->second.get())) {
                SerializedFile* raw = it->second.get();
                if (close_files) raw->mark_closing();
                const std::string key = it->first;
                const std::string base = to_lower(base_name(key));
                rb->files.push_back(std::move(it->second));
                rb->files_by_key[key] = raw;
                if (!base.empty()) rb->files_by_key.emplace(base, raw);
                retired_file_owner_[raw] = rb.get();
                it = files_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto it = stream_bundle_.begin(); it != stream_bundle_.end();) {
        if (it->second == target) {
            if (auto sit = streams_.find(it->first); sit != streams_.end()) {
                if (sit->second) rb->streams[it->first] = std::move(sit->second);
                streams_.erase(sit);
            }
            it = stream_bundle_.erase(it);
        } else {
            ++it;
        }
    }
    retired_bundles_.push_back(std::move(rb));
    missing_.clear();
}

size_t AssetDatabase::reclaim_retired_bundles(const std::unordered_set<const SerializedFile*>& referenced_files,
                                              std::vector<SerializedFile*>* reclaimed_files) {
    if (retired_bundles_.empty()) return 0;
    size_t reclaimed = 0;
    std::vector<std::unique_ptr<RetiredBundle>> closing_bundles;
    for (auto it = retired_bundles_.begin(); it != retired_bundles_.end();) {
        RetiredBundle& rb = **it;
        bool pinned = false;
        bool in_use = false;
        for (const auto& sf : rb.files) {
            if (is_file_pinned(sf.get())) {
                pinned = true;
                break;
            }
            if (!rb.force_reclaim_when_unpinned && referenced_files.count(sf.get()) != 0) {
                in_use = true;
            }
        }
        if (pinned || in_use) {
            ++it;
            continue;
        }
        closing_bundles.push_back(std::move(*it));
        it = retired_bundles_.erase(it);
        ++reclaimed;
    }
    std::unordered_set<const SerializedFile*> dead_files;
    for (const auto& rb : closing_bundles) {
        for (const auto& sf : rb->files) {
            SerializedFile* raw = sf.get();
            dead_files.insert(raw);
            if (reclaimed_files) reclaimed_files->push_back(raw);
            evict_file_caches(raw);
            external_cache_.erase(raw);
            retired_file_owner_.erase(raw);
        }
    }
    if (!dead_files.empty()) {
        for (auto& kv : external_cache_) {
            for (ExternalSlot& slot : kv.second) {
                if (slot.target && dead_files.count(slot.target)) {
                    slot.target = nullptr;
                    slot.resolved = false;
                }
            }
        }
    }
    return reclaimed;
}

const std::string& AssetDatabase::game_unity_version() {
    if (game_unity_version_.empty() && !probing_ggm_) {
        probing_ggm_ = true;
        if (SerializedFile* ggm = file("globalgamemanagers")) {
            if (!SerializedFile::is_stripped_version(ggm->effective_unity_version()))
                game_unity_version_ = ggm->effective_unity_version();
        }
        probing_ggm_ = false;
    }
    return game_unity_version_;
}

std::unique_ptr<IFile> AssetDatabase::open_member(const std::string& name, bool check_overlay, bool try_loose_basename,
                                                  bool* from_overlay, const Bundle** from_bundle) {
    if (from_overlay) *from_overlay = false;
    if (from_bundle) *from_bundle = nullptr;
    if (check_overlay && !overlay_dir_.empty()) {
        if (std::unique_ptr<IFile> f = fs_.open(join_path(overlay_dir_, name))) {
            if (from_overlay) *from_overlay = true;
            return f;
        }
    }
    if (std::unique_ptr<IFile> f = fs_.open(join_path(data_dir_, name))) return f;
    if (try_loose_basename) {
        const std::string base = base_name(name);
        if (base != name) {
            if (std::unique_ptr<IFile> f = fs_.open(join_path(data_dir_, base))) return f;
        }
    }
    if (Bundle* b = ensure_data_bundle()) {
        if (const Bundle::Entry* e = b->find_entry(name)) return b->open_entry(*e);
    }
    for (const std::shared_ptr<Bundle>& b : mounted_bundles_) {
        if (const Bundle::Entry* e = b->find_entry(name)) {
            if (from_bundle) *from_bundle = b.get();
            return b->open_entry(*e);
        }
    }
    return nullptr;
}

bool AssetDatabase::has_file(const std::string& name) {
    std::string resolved = name;
    std::string lower = to_lower(resolved);
    for (char& c : lower)
        if (c == '\\') c = '/';
    if (starts_with(lower, "archive:/")) {
        resolved = external_name(resolved);
        lower = to_lower(resolved);
        for (char& c : lower)
            if (c == '\\') c = '/';
    }
    if (files_.count(lower)) return true;
    return open_member(resolved, true, false) != nullptr;
}

SerializedFile* AssetDatabase::file(const std::string& name) {
    std::string resolved = name;
    std::string key = to_lower(resolved);
    for (char& c : key)
        if (c == '\\') c = '/';
    if (starts_with(key, "archive:/")) {
        resolved = external_name(resolved);
        key = to_lower(resolved);
        for (char& c : key)
            if (c == '\\') c = '/';
    }
    auto it = files_.find(key);
    if (it != files_.end()) return it->second.get();
    if (missing_.count(key)) return nullptr;
    bool from_overlay = false;
    const Bundle* owner_bundle = nullptr;
    std::unique_ptr<IFile> f = open_member(resolved, true, false, &from_overlay, &owner_bundle);
    if (from_overlay) RLOG("serialize", "%s: from the overlay %s", resolved.c_str(), overlay_dir_.c_str());
    if (!f) {
        missing_[key] = true;
        return nullptr;
    }
    // Provide the game's Unity version (from globalgamemanagers, or the bundle's revision if unavailable)
    // as a fallback for SerializedFiles whose Unity version was stripped to "0.0.0".
    const std::string* fallback_ver = nullptr;
    if (key != "globalgamemanagers") {
        const std::string& gv = game_unity_version();
        if (!gv.empty()) {
            fallback_ver = &gv;
        } else if (owner_bundle && !SerializedFile::is_stripped_version(owner_bundle->revision())) {
            fallback_ver = &owner_bundle->revision();
        } else if (data_bundle_ && !SerializedFile::is_stripped_version(data_bundle_->revision())) {
            fallback_ver = &data_bundle_->revision();
        }
    } else if (data_bundle_ && !SerializedFile::is_stripped_version(data_bundle_->revision())) {
        fallback_ver = &data_bundle_->revision();
    }
    std::string error;
    std::unique_ptr<SerializedFile> sf = SerializedFile::open(std::move(f), resolved, &schemas_, &error, fallback_ver);
    if (!sf) {
        RWARN("serialize", "%s: %s", resolved.c_str(), error.c_str());
        missing_[key] = true;
        return nullptr;
    }
    if (key == "globalgamemanagers" && !SerializedFile::is_stripped_version(sf->effective_unity_version())) {
        game_unity_version_ = sf->effective_unity_version();
    }
    SerializedFile* raw = sf.get();
    files_[key] = std::move(sf);
    if (owner_bundle) file_bundle_[raw] = owner_bundle;
    order_.push_back(raw);
    return raw;
}

SerializedFile* AssetDatabase::file_in_bundle(const Bundle* bundle, const std::string& name) {
    if (!bundle || !is_bundle_mounted(bundle)) return nullptr;
    std::string resolved = name;
    std::string key = to_lower(resolved);
    for (char& c : key)
        if (c == '\\') c = '/';
    if (starts_with(key, "archive:/")) {
        resolved = external_name(resolved);
        key = to_lower(resolved);
        for (char& c : key)
            if (c == '\\') c = '/';
    }
    if (!bundle->find_entry(resolved)) return nullptr;
    SerializedFile* sf = file(resolved);
    if (!sf) return nullptr;
    auto it = file_bundle_.find(sf);
    return (it != file_bundle_.end() && it->second == bundle) ? sf : nullptr;
}

SerializedFile* AssetDatabase::file_in_retired_bundle(RetiredBundle& rb, const std::string& name) {
    if (!rb.bundle) return nullptr;
    std::string resolved = name;
    std::string key = to_lower(resolved);
    for (char& c : key)
        if (c == '\\') c = '/';
    if (starts_with(key, "archive:/")) {
        resolved = external_name(resolved);
        key = to_lower(resolved);
        for (char& c : key)
            if (c == '\\') c = '/';
    }
    const std::string base = to_lower(base_name(key));
    if (auto it = rb.files_by_key.find(key); it != rb.files_by_key.end()) return it->second;
    if (!base.empty()) {
        if (auto it = rb.files_by_key.find(base); it != rb.files_by_key.end()) return it->second;
    }
    const Bundle::Entry* e = rb.bundle->find_entry(resolved);
    if (!e && !base.empty()) e = rb.bundle->find_entry(base);
    if (!e) return nullptr;
    std::unique_ptr<IFile> f = rb.bundle->open_entry(*e);
    if (!f) return nullptr;
    const std::string* fallback_ver = nullptr;
    const std::string& gv = game_unity_version();
    if (!gv.empty()) fallback_ver = &gv;
    else if (!SerializedFile::is_stripped_version(rb.bundle->revision())) fallback_ver = &rb.bundle->revision();
    std::string error;
    std::unique_ptr<SerializedFile> sf = SerializedFile::open(std::move(f), e->path, &schemas_, &error, fallback_ver);
    if (!sf) {
        RWARN("serialize", "%s (retired bundle): %s", e->path.c_str(), error.c_str());
        return nullptr;
    }
    SerializedFile* raw = sf.get();
    rb.files.push_back(std::move(sf));
    rb.files_by_key[key] = raw;
    if (!base.empty()) rb.files_by_key[base] = raw;
    std::string entry_key = to_lower(e->path);
    for (char& c : entry_key)
        if (c == '\\') c = '/';
    rb.files_by_key[entry_key] = raw;
    retired_file_owner_[raw] = &rb;
    return raw;
}

size_t AssetDatabase::discover() {
    SerializedFile* ggm = file("globalgamemanagers");
    if (!ggm) {
        RERROR("serialize", "no globalgamemanagers in %s", data_dir_.c_str());
        return order_.size();
    }
    for (const ObjectInfo& o : ggm->objects()) {
        if (ggm->object_class_id(o) != unity::BuildSettings::kClassId) continue;
        if (const unity::BuildSettings* bs = get<unity::BuildSettings>(ObjectHandle{ggm, &o}))
            for (size_t i = 0; i < bs->scenes.size(); ++i) file("level" + std::to_string(i));
    }
    // Follow externals until nothing new opens (the list grows while we walk it).
    for (size_t i = 0; i < order_.size(); ++i) {
        SerializedFile* f = order_[i];
        for (const External& e : f->externals()) file(external_name(e.path));
    }
    shared_discovered_ = true;
    return order_.size();
}

size_t AssetDatabase::discover_shared() {
    if (shared_discovered_) return order_.size();
    shared_discovered_ = true;
    SerializedFile* ggm = file("globalgamemanagers");
    if (!ggm) return order_.size();
    file("globalgamemanagers.assets");
    file("resources.assets");
    for (const ObjectInfo& o : ggm->objects()) {
        if (ggm->object_class_id(o) != unity::BuildSettings::kClassId) continue;
        if (const unity::BuildSettings* bs = get<unity::BuildSettings>(ObjectHandle{ggm, &o}))
            for (size_t i = 0; i < bs->scenes.size(); ++i)
                file("sharedassets" + std::to_string(i) + ".assets");
    }
    // Follow externals until nothing new opens (scene files are never referenced as externals).
    for (size_t i = 0; i < order_.size(); ++i) {
        SerializedFile* f = order_[i];
        for (const External& e : f->externals()) file(external_name(e.path));
    }
    return order_.size();
}

void AssetDatabase::release_object_table(SerializedFile* f) {
    if (!f) return;
    const auto& objs = f->objects();
    if (!objs.empty()) {
        const uintptr_t begin = reinterpret_cast<uintptr_t>(objs.data());
        const uintptr_t end = reinterpret_cast<uintptr_t>(objs.data() + objs.size());
        for (auto it = cache_.begin(); it != cache_.end();) {
            const uintptr_t p = reinterpret_cast<uintptr_t>(it->first);
            if (p >= begin && p < end) {
                if (it->second.ptr) it->second.del(it->second.ptr);
                it = cache_.erase(it);
            } else {
                ++it;
            }
        }
    }
    f->release_object_table();
}

namespace {

bool bundle_owns_entry(const Bundle* b, const std::string& ext_name) {
    if (!b) return false;
    if (b->find_entry(ext_name) != nullptr) return true;
    const std::string base = base_name(ext_name);
    return !base.empty() && b->find_entry(base) != nullptr;
}

}  // namespace

SerializedFile* AssetDatabase::external(SerializedFile* from, int32_t file_id) {
    if (!from) return nullptr;
    if (file_id == 0) return from;
    const size_t n = from->externals().size();
    if (file_id < 0 || static_cast<size_t>(file_id) > n) return nullptr;
    auto& slots = external_cache_[from];
    if (slots.size() != n) slots.resize(n);
    ExternalSlot& slot = slots[static_cast<size_t>(file_id - 1)];
    if (!slot.resolved) {
        const std::string ext = external_name(from->externals()[static_cast<size_t>(file_id - 1)].path);
        SerializedFile* target = nullptr;
        bool owned_by_origin_bundle = false;
        // Generation-aware resolution: if `from`'s own bundle (retired or active) OWNS an entry
        // matching `ext`, resolve strictly inside THAT bundle generation (never falling through to
        // active `files_` even if opening fails). Only fall through to active `file()` when `ext`
        // is a genuine cross-bundle / external dependency outside `from`'s own bundle.
        if (auto rit = retired_file_owner_.find(from); rit != retired_file_owner_.end() && rit->second) {
            RetiredBundle& rb = *rit->second;
            if (bundle_owns_entry(rb.bundle.get(), ext)) {
                owned_by_origin_bundle = true;
                target = file_in_retired_bundle(rb, ext);
            }
        } else if (auto ait = file_bundle_.find(from); ait != file_bundle_.end() && ait->second) {
            if (bundle_owns_entry(ait->second, ext)) {
                owned_by_origin_bundle = true;
                target = file_in_bundle(ait->second, ext);
            }
        }
        if (!owned_by_origin_bundle) target = file(ext);
        slot.target = target;
        slot.resolved = true;
    }
    return slot.target;
}

SerializedFile* AssetDatabase::external_if_open(SerializedFile* from, int32_t file_id) const {
    if (!from) return nullptr;
    if (file_id == 0) return from;
    const size_t n = from->externals().size();
    if (file_id < 0 || static_cast<size_t>(file_id) > n) return nullptr;
    if (auto cit = external_cache_.find(from); cit != external_cache_.end() && static_cast<size_t>(file_id - 1) < cit->second.size()) {
        const ExternalSlot& slot = cit->second[static_cast<size_t>(file_id - 1)];
        if (slot.resolved) return slot.target;
    }
    const std::string ext = external_name(from->externals()[static_cast<size_t>(file_id - 1)].path);
    const std::string key = to_lower(ext);
    if (auto rit = retired_file_owner_.find(from); rit != retired_file_owner_.end() && rit->second) {
        const RetiredBundle& rb = *rit->second;
        if (bundle_owns_entry(rb.bundle.get(), ext)) {
            if (auto it = rb.files_by_key.find(key); it != rb.files_by_key.end()) return it->second;
            const std::string base = to_lower(base_name(key));
            if (!base.empty()) {
                if (auto it = rb.files_by_key.find(base); it != rb.files_by_key.end()) return it->second;
            }
            return nullptr;  // owned by this retired bundle but not opened yet; never leak active files_
        }
    } else if (auto ait = file_bundle_.find(from); ait != file_bundle_.end() && ait->second) {
        if (bundle_owns_entry(ait->second, ext)) {
            auto it = files_.find(key);
            if (it != files_.end()) {
                auto bit = file_bundle_.find(it->second.get());
                if (bit != file_bundle_.end() && bit->second == ait->second) return it->second.get();
            }
            return nullptr;  // owned by this active bundle but not opened yet
        }
    }
    auto it = files_.find(key);
    return it != files_.end() ? it->second.get() : nullptr;
}

ObjectHandle AssetDatabase::find(SerializedFile* f, int64_t path_id) {
    if (!f) return {};
    const ObjectInfo* o = f->find(path_id);
    return o ? ObjectHandle{f, o} : ObjectHandle{};
}

ObjectHandle AssetDatabase::resolve(SerializedFile* from, const unity::PPtr& p) {
    if (p.null()) return {};
    return find(external(from, p.file_id), p.path_id);
}

const Program* AssetDatabase::program(SerializedFile* f, const ObjectInfo& o, const FieldTable& table, bool quiet) {
    const TypeLayout& l = f->layout(o);
    if (!l.tree) return nullptr;
    auto key = std::make_pair(static_cast<const void*>(l.tree), static_cast<const void*>(&table));
    auto it = programs_.find(key);
    if (it != programs_.end()) return it->second.get();
    std::string context = std::string(table.name) + " @ " + f->effective_unity_version();
    std::unique_ptr<Program> p = Program::compile(*l.tree, table, quiet ? nullptr : context.c_str());
    const Program* raw = p.get();
    programs_[key] = std::move(p);
    return raw;
}

bool AssetDatabase::load_into(ObjectHandle h, const FieldTable& table, void* out, std::vector<uint8_t>* remainder) {
    if (!h) return false;
    const Program* p = program(h.file, *h.info, table);
    if (!p) return false;
    constexpr uint32_t kStreamThreshold = 64 * 1024;
    const uint32_t obj_size = h.size();
    if (obj_size > kStreamThreshold) {
        // Stream large objects (e.g. inline Texture2D, Font, Mesh, AnimationClip, Shader) through a
        // small stack window so BlobRef/skipped payloads are never copied into a contiguous scratch vector.
        struct StreamCtx {
            SerializedFile* file;
            uint64_t base;
        } ctx{h.file, h.offset()};
        uint8_t window[4096];
        ByteReader::Stream st;
        st.read = [](void* cp, uint64_t off, void* dst, size_t len) {
            auto* c = static_cast<StreamCtx*>(cp);
            return c->file->read_range(c->base + off, dst, len);
        };
        st.ctx = &ctx;
        st.buf = window;
        st.buf_cap = sizeof window;
        ByteReader r(&st, obj_size, h.file->big_endian());
        // Stop before trailing unbound top-level fields (e.g. embedded per-script MonoBehaviour
        // fields in AssetBundles) so `remainder` captures them instead of skipping to EOF.
        const bool ok = remainder ? p->run_bound_fields(r, out, h.offset()) : p->run_fields(r, out, h.offset());
        if (!ok) {
            RWARN("serialize", "%s: path id %lld (%s) failed to load", h.file->name().c_str(),
                  static_cast<long long>(h.info->path_id), table.name);
            return false;
        }
        if (remainder) {
            const size_t rem = r.remaining();
            remainder->resize(rem);
            if (rem > 0 && !r.bytes(remainder->data(), rem)) {
                remainder->clear();
                return false;
            }
        }
        return true;
    }
    if (!h.file->read_object(*h.info, scratch_)) return false;
    ByteReader r(scratch_.data(), scratch_.size(), h.file->big_endian());
    const bool ok = remainder ? p->run_bound_fields(r, out, h.offset()) : p->run_fields(r, out, h.offset());
    if (!ok) {
        RWARN("serialize", "%s: path id %lld (%s) failed to load", h.file->name().c_str(),
              static_cast<long long>(h.info->path_id), table.name);
        return false;
    }
    if (remainder) remainder->assign(r.cursor(), r.cursor() + r.remaining());
    return true;
}

WalkResult AssetDatabase::walk(ObjectHandle h, Value& out) {
    WalkResult res;
    if (!h) { res.error = "no such object"; return res; }
    const TypeLayout& l = h.file->layout(*h.info);
    if (!l.tree) { res.error = "no type tree for class " + std::to_string(h.class_id()); return res; }
    std::vector<uint8_t> data;
    if (!h.file->read_object(*h.info, data)) { res.error = "read failed"; return res; }
    ByteReader r(data.data(), data.size(), h.file->big_endian());
    WalkOptions opt;
    opt.ref_types = &h.file->ref_types();
    return serialize::walk(*l.tree, r, out, opt);
}

std::string AssetDatabase::object_name(ObjectHandle h) {
    if (!h) return std::string();
    const TypeLayout& l = h.file->layout(*h.info);
    if (!l.tree || l.tree->find_child(0, "m_Name") == kNoNode) return std::string();
    const Program* p = program(h.file, *h.info, kNameOnly, true);
    if (!p) return std::string();
    constexpr uint32_t kNameStreamThreshold = 4 * 1024;
    const uint32_t obj_size = h.size();
    if (obj_size > kNameStreamThreshold) {
        struct StreamCtx {
            SerializedFile* file;
            uint64_t base;
        } ctx{h.file, h.offset()};
        uint8_t window[512];
        ByteReader::Stream st;
        st.read = [](void* cp, uint64_t off, void* dst, size_t len) {
            auto* c = static_cast<StreamCtx*>(cp);
            return c->file->read_range(c->base + off, dst, len);
        };
        st.ctx = &ctx;
        st.buf = window;
        st.buf_cap = sizeof window;
        ByteReader r(&st, obj_size, h.file->big_endian());
        std::string name;
        if (!p->run_fields(r, &name, h.offset())) return std::string();
        return name;
    }
    if (!h.file->read_object(*h.info, scratch_)) return std::string();
    ByteReader r(scratch_.data(), scratch_.size(), h.file->big_endian());
    std::string name;
    if (!p->run_fields(r, &name, h.offset())) return std::string();
    return name;
}

std::unique_ptr<IFile> AssetDatabase::open_stream(const std::string& path) {
    return open_member(external_name(path), false, true);
}

std::unique_ptr<IFile> AssetDatabase::open_bundle_stream(const SerializedFile* origin, const std::string& path) {
    if (!origin) return nullptr;
    const std::string name = external_name(path);
    if (auto rit = retired_file_owner_.find(origin); rit != retired_file_owner_.end()) {
        Bundle* b = rit->second ? rit->second->bundle.get() : nullptr;
        if (b) {
            if (const Bundle::Entry* e = b->find_entry(name)) return b->open_entry(*e);
        }
        return nullptr;
    }
    if (auto ait = file_bundle_.find(origin); ait != file_bundle_.end()) {
        const Bundle* target = ait->second;
        for (const std::shared_ptr<Bundle>& b : mounted_bundles_) {
            if (b.get() == target) {
                if (const Bundle::Entry* e = b->find_entry(name)) return b->open_entry(*e);
                break;
            }
        }
    }
    return nullptr;
}

std::unique_ptr<IFile> AssetDatabase::open_stream(const SerializedFile* origin, const std::string& path) {
    if (auto bf = open_bundle_stream(origin, path)) return bf;
    return open_stream(path);
}

IFile* AssetDatabase::stream_file(const std::string& path) {
    std::string name = external_name(path);
    std::string key = to_lower(name);
    auto it = streams_.find(key);
    if (it != streams_.end()) return it->second.get();
    const Bundle* owner_bundle = nullptr;
    std::unique_ptr<IFile> f = open_member(name, false, true, nullptr, &owner_bundle);
    if (!f) RWARN("serialize", "stream file %s not found", path.c_str());
    IFile* raw = f.get();
    streams_[key] = std::move(f);
    if (owner_bundle) stream_bundle_[key] = owner_bundle;
    return raw;
}

IFile* AssetDatabase::stream_file(const SerializedFile* origin, const std::string& path) {
    if (origin) {
        const std::string name = external_name(path);
        const std::string key = to_lower(name);
        if (auto rit = retired_file_owner_.find(origin); rit != retired_file_owner_.end() && rit->second) {
            RetiredBundle& rb = *rit->second;
            if (auto sit = rb.streams.find(key); sit != rb.streams.end()) return sit->second.get();
            if (rb.bundle) {
                if (const Bundle::Entry* e = rb.bundle->find_entry(name)) {
                    std::unique_ptr<IFile> f = rb.bundle->open_entry(*e);
                    IFile* raw = f.get();
                    rb.streams[key] = std::move(f);
                    return raw;
                }
            }
        } else if (auto ait = file_bundle_.find(origin); ait != file_bundle_.end()) {
            const Bundle* target = ait->second;
            for (const std::shared_ptr<Bundle>& b : mounted_bundles_) {
                if (b.get() == target) {
                    if (const Bundle::Entry* e = b->find_entry(name)) {
                        auto it = streams_.find(key);
                        if (it != streams_.end() && it->second) return it->second.get();
                        std::unique_ptr<IFile> f = b->open_entry(*e);
                        IFile* raw = f.get();
                        streams_[key] = std::move(f);
                        stream_bundle_[key] = target;
                        return raw;
                    }
                    break;
                }
            }
        }
    }
    return stream_file(path);
}

bool AssetDatabase::read_stream(const unity::StreamRef& s, std::vector<uint8_t>& out) { return read_stream(nullptr, s, 0, out); }

bool AssetDatabase::read_stream(const SerializedFile* origin, const unity::StreamRef& s, std::vector<uint8_t>& out) {
    return read_stream(origin, s, 0, out);
}

bool AssetDatabase::read_stream(const unity::StreamRef& s, uint64_t skip, std::vector<uint8_t>& out) {
    return read_stream(nullptr, s, skip, out);
}

bool AssetDatabase::read_stream(const SerializedFile* origin, const unity::StreamRef& s, uint64_t skip,
                                std::vector<uint8_t>& out) {
    out.clear();
    if (s.empty() || skip >= s.size) return false;
    IFile* f = stream_file(origin, s.path);
    if (!f || s.size - skip > SIZE_MAX) return false;
    out.resize(static_cast<size_t>(s.size - skip));
    return f->read(s.offset + skip, out.data(), out.size());
}

bool AssetDatabase::read_blob(SerializedFile* f, const BlobRef& b, std::vector<uint8_t>& out) { return read_blob(f, b, 0, out); }

bool AssetDatabase::read_blob(SerializedFile* f, const BlobRef& b, uint64_t skip, std::vector<uint8_t>& out) {
    out.clear();
    if (skip > b.size) return false;
    out.resize(size_t(b.size - skip));
    return f && f->read_range(b.file_offset + skip, out.data(), out.size());
}

bool AssetDatabase::read_stream_range(const unity::StreamRef& s, uint64_t skip, void* dst, size_t len) {
    return read_stream_range(nullptr, s, skip, dst, len);
}

bool AssetDatabase::read_stream_range(const SerializedFile* origin, const unity::StreamRef& s, uint64_t skip, void* dst,
                                      size_t len) {
    if (s.empty() || skip > s.size || len > s.size - skip) return false;
    if (len == 0) return true;
    IFile* f = stream_file(origin, s.path);
    return f && f->read(s.offset + skip, dst, len);
}

bool AssetDatabase::read_blob_range(SerializedFile* f, const BlobRef& b, uint64_t skip, void* dst, size_t len) {
    if (!f || skip > b.size || len > b.size - skip) return false;
    if (len == 0) return true;
    return f->read_range(b.file_offset + skip, dst, len);
}

const unity::ResourceManager* AssetDatabase::resource_manager() {
    SerializedFile* ggm = file("globalgamemanagers");
    if (!ggm) return nullptr;
    for (const ObjectInfo& o : ggm->objects())
        if (ggm->object_class_id(o) == unity::ResourceManager::kClassId) return get<unity::ResourceManager>(ObjectHandle{ggm, &o});
    return nullptr;
}

std::vector<ObjectHandle> AssetDatabase::find_resources(const std::string& path) {
    if (!resource_index_built_) {
        resource_index_built_ = true;
        if (const unity::ResourceManager* rm = resource_manager()) {
            SerializedFile* ggm = file("globalgamemanagers");
            for (const unity::ResourceManager::Entry& e : rm->container)
                resource_index_[to_lower(e.path)].push_back({ggm, e.object});
        }
    }
    std::vector<ObjectHandle> out;
    auto it = resource_index_.find(to_lower(path));
    if (it == resource_index_.end()) return out;
    for (const auto& fp : it->second) {
        ObjectHandle h = resolve(fp.first, fp.second);
        if (h) out.push_back(h);
    }
    return out;
}

std::vector<ObjectHandle> AssetDatabase::find_resources_prefix(const std::string& path) {
    if (!resource_index_built_) {
        resource_index_built_ = true;
        if (const unity::ResourceManager* rm = resource_manager()) {
            SerializedFile* ggm = file("globalgamemanagers");
            for (const unity::ResourceManager::Entry& e : rm->container)
                resource_index_[to_lower(e.path)].push_back({ggm, e.object});
        }
    }
    std::string prefix = to_lower(path);
    while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
    std::vector<ObjectHandle> out;
    for (const auto& [k, entries] : resource_index_) {
        bool match = prefix.empty() || k == prefix ||
                     (k.size() > prefix.size() && k.compare(0, prefix.size(), prefix) == 0 && k[prefix.size()] == '/');
        if (!match) continue;
        for (const auto& fp : entries) {
            ObjectHandle h = resolve(fp.first, fp.second);
            if (h) out.push_back(h);
        }
    }
    return out;
}

AssetDatabase::MemoryStats AssetDatabase::memory_stats() const {
    MemoryStats m;
    m.total_files = order_.size();
    std::unordered_set<const TypeTree*> seen_trees;
    for (const SerializedFile* f : order_) {
        auto fm = f->memory_stats(&seen_trees);
        m.file_index.add(fm.index);
        m.file_types.add(fm.types);
        m.total_indexed_objects += fm.object_count;
    }
    SerializedFile::shared_read_cache_memory(m.file_read_caches, m.read_cache_files);
    if (data_bundle_) m.data_bundle = data_bundle_->memory_bytes();
    for (const std::shared_ptr<Bundle>& b : mounted_bundles_)
        if (b) m.data_bundle.add(b->memory_bytes());
    for (const auto& rb : retired_bundles_)
        if (rb && rb->bundle) m.data_bundle.add(rb->bundle->memory_bytes());
    m.schemas = schemas_.memory_bytes();

    // std::map node: color + 3 pointers + key/value pair.
    for (const auto& kv : programs_) {
        m.programs.add(sizeof(int) + 3 * sizeof(void*) + sizeof(kv));
        if (kv.second) m.programs.add(kv.second->memory_bytes());
    }

    m.cached_objects = cache_.size();
    m.cached_structs.add(cache_.bucket_count() * sizeof(void*));
    m.cached_structs.add_repeated(cache_.size(), sizeof(void*) + sizeof(std::pair<const ObjectInfo* const, Cached>));
    for (const auto& kv : cache_) {
        if (kv.second.ptr && kv.second.mem) {
            const size_t before_raw = m.cached_raw_blobs.blocks;
            kv.second.mem(kv.second.ptr, m.cached_structs, m.cached_raw_blobs);
            if (m.cached_raw_blobs.blocks > before_raw) m.cached_raw_count++;
        }
    }

    m.resource_index.add(resource_index_.bucket_count() * sizeof(void*));
    for (const auto& kv : resource_index_) {
        m.resource_index.add(sizeof(void*) + sizeof(size_t) +
                             sizeof(std::pair<const std::string, std::vector<std::pair<SerializedFile*, unity::PPtr>>>));
        m.resource_index.add(string_heap_bytes(kv.first));
        m.resource_index.add(kv.second.capacity() * sizeof(std::pair<SerializedFile*, unity::PPtr>));
    }
    m.scratch.add(scratch_.capacity());
    return m;
}

}  // namespace radical::serialize

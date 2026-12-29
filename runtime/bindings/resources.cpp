// Resources, AsyncOperation, object lookup (FindObjectsByType, instance ids) and the
// non-render asset classes (TextAsset, AudioClip).
//
// Type filtering: a System.Type argument becomes its Il2CppClass; an object matches when its
// managed class is that class or derives from it. For objects not loaded yet (Resources) the
// class comes from the data: the engine class of its class id, or the MonoScript's class.
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/platform.h"
#include "core/profile.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/texture_pack.h"
#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "scripting/gc.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/block_cache.h"
#include "serialize/bundle.h"
#include "core/mutex.h"

using namespace radical;
using bindings::class_of;
using managed::ManagedSpanWrapper;

namespace {

Il2CppClass* class_of_object(Object* o) {
    Il2CppClass* k = o->managed_class.load(std::memory_order_acquire);
    if (!k) {
        k = assets::engine_class(assets::class_id_of(o));
        if (k) {
            Il2CppClass* expected = nullptr;
            if (!o->managed_class.compare_exchange_strong(expected, k, std::memory_order_acq_rel,
                                                          std::memory_order_acquire))
                k = expected;
        }
    }
    return k;
}

// Incrementally maintained index of MonoBehaviour / Placeholder objects grouped by Il2CppClass*, so
// FindObjectsByType checks managed::is_subclass once per distinct class (~100) instead of scanning tens of
// thousands of objects whenever scripts spawn or die each frame.
// Lifecycle deltas from object.cpp are replayed in exact chronological order without ever dereferencing
// pointers from removal events; an ObjectSnapshot guard keeps remaining objects alive while untyped entries
// are promoted and matches are collected.
struct ClassGroupCache {
    ClassID class_id;
    platform::Mutex mutex;
    uint64_t last_gen = ~uint64_t(0);
    uint64_t last_bind_epoch = ~uint64_t(0);
    bool initialized = false;
    bool untyped_dirty = true;
    struct Location {
        Il2CppClass* cls = nullptr;  // nullptr => lives in `untyped`
        size_t index = 0;
    };
    struct QueryEntry {
        std::vector<Il2CppClass*> matched_classes;
        bool check_untyped = false;
    };
    std::unordered_map<Il2CppClass*, std::vector<Object*>> by_class;
    std::vector<Object*> untyped;
    std::vector<Il2CppClass*> untyped_engine_classes;
    std::unordered_map<Object*, Location> loc;
    // Cached matching Il2CppClass* keys per queried base/interface class, invalidated whenever a new
    // distinct class enters/leaves `by_class`, `untyped_engine_classes` changes, or the subclass hook changes.
    std::unordered_map<Il2CppClass*, QueryEntry> query_matches;
    decltype(il2cpp::il2cpp_class_is_subclass_of) cached_is_sub_fn = nullptr;
    Il2CppClass* cached_mb_cls = nullptr;

    explicit ClassGroupCache(ClassID id) : class_id(id) {}

    void invalidate_queries() { query_matches.clear(); }

    void insert_untyped(Object* o) {
        auto [it, inserted] = loc.emplace(o, Location{nullptr, untyped.size()});
        if (!inserted) return;
        untyped.push_back(o);
        untyped_dirty = true;
    }

    void remove_opaque(Object* o) {
        auto it = loc.find(o);
        if (it == loc.end()) return;
        const Location l = it->second;
        loc.erase(it);
        std::vector<Object*>& vec = l.cls ? by_class[l.cls] : untyped;
        if (l.index < vec.size() && vec[l.index] == o) {
            Object* last = vec.back();
            vec[l.index] = last;
            vec.pop_back();
            if (l.index < vec.size()) {
                auto lit = loc.find(last);
                if (lit != loc.end()) lit->second.index = l.index;
            }
        }
        if (!l.cls) {
            untyped_dirty = true;
        } else if (vec.empty()) {
            by_class.erase(l.cls);
            invalidate_queries();
        }
    }

    void promote_untyped() {
        size_t i = 0;
        bool moved_any = false;
        while (i < untyped.size()) {
            Object* o = untyped[i];
            Il2CppClass* c = o->managed_class.load(std::memory_order_acquire);
            if (!c) {
                ++i;
                continue;
            }
            moved_any = true;
            // Swap-remove from untyped.
            Object* last = untyped.back();
            untyped[i] = last;
            untyped.pop_back();
            if (i < untyped.size()) {
                auto lit = loc.find(last);
                if (lit != loc.end()) lit->second.index = i;
            }
            auto [bit, added_key] = by_class.try_emplace(c);
            if (added_key) invalidate_queries();
            auto& bucket = bit->second;
            loc[o] = Location{c, bucket.size()};
            bucket.push_back(o);
        }
        if (moved_any) untyped_dirty = true;
    }

    // Must be called while an ObjectSnapshot guard is held so `untyped` entries cannot be torn down.
    void refresh_untyped_engine_classes_guarded() {
        if (!untyped_dirty) return;
        untyped_dirty = false;
        std::vector<Il2CppClass*> next;
        if (!untyped.empty()) {
            if (class_id == ClassID::MonoBehaviour) {
                if (Il2CppClass* ec = assets::engine_class(int32_t(ClassID::MonoBehaviour))) next.push_back(ec);
            } else {
                for (Object* o : untyped) {
                    if (o->is_destroyed()) continue;
                    Il2CppClass* ec = assets::engine_class(assets::class_id_of(o));
                    if (ec && std::find(next.begin(), next.end(), ec) == next.end()) next.push_back(ec);
                }
                std::sort(next.begin(), next.end());
            }
        }
        if (next != untyped_engine_classes) {
            untyped_engine_classes = std::move(next);
            invalidate_queries();
        }
    }

    const QueryEntry& ensure_query(Il2CppClass* k) {
        if (cached_is_sub_fn != il2cpp::il2cpp_class_is_subclass_of || cached_mb_cls != managed::classes.mono_behaviour) {
            cached_is_sub_fn = il2cpp::il2cpp_class_is_subclass_of;
            cached_mb_cls = managed::classes.mono_behaviour;
            invalidate_queries();
        }
        auto qit = query_matches.find(k);
        if (qit != query_matches.end()) return qit->second;
        QueryEntry entry;
        for (const auto& [cls, objs] : by_class) {
            if (!objs.empty() && managed::is_subclass(cls, k)) entry.matched_classes.push_back(cls);
        }
        for (Il2CppClass* ec : untyped_engine_classes) {
            if (managed::is_subclass(ec, k)) {
                entry.check_untyped = true;
                break;
            }
        }
        return query_matches.emplace(k, std::move(entry)).first->second;
    }

    void emit_matches(Il2CppClass* k, const QueryEntry& entry, std::vector<Object*>& out) {
        const bool check_untyped = entry.check_untyped;
        std::vector<std::pair<Object*, Il2CppClass*>> drifted;
        for (Il2CppClass* cls : entry.matched_classes) {
            auto bit = by_class.find(cls);
            if (bit == by_class.end()) continue;
            for (Object* o : bit->second) {
                if (o->is_destroyed()) continue;
                Il2CppClass* actual = o->managed_class.load(std::memory_order_acquire);
                if (actual != cls) {
                    drifted.emplace_back(o, actual);
                    Il2CppClass* eff = actual ? actual : assets::engine_class(assets::class_id_of(o));
                    if (!managed::is_subclass(eff, k)) continue;
                }
                out.push_back(o);
            }
        }
        bool need_untyped_scan = check_untyped;
        if (!drifted.empty()) {
            for (const auto& [o, actual] : drifted) {
                remove_opaque(o);
                if (actual) {
                    auto [bit, added_key] = by_class.try_emplace(actual);
                    if (added_key) invalidate_queries();
                    auto& bucket = bit->second;
                    loc[o] = Location{actual, bucket.size()};
                    bucket.push_back(o);
                } else {
                    insert_untyped(o);
                }
            }
            if (untyped_dirty) {
                refresh_untyped_engine_classes_guarded();
                need_untyped_scan = ensure_query(k).check_untyped;
            }
        }
        if (need_untyped_scan) {
            for (Object* o : untyped) {
                if (o->is_destroyed()) continue;
                // Read without stamping o->managed_class so unbound MonoBehaviours stay in `untyped`
                // until their concrete script class is bound.
                Il2CppClass* c = o->managed_class.load(std::memory_order_acquire);
                if (!c) c = assets::engine_class(assets::class_id_of(o));
                if (managed::is_subclass(c, k)) out.push_back(o);
            }
        }
    }

    void collect(Il2CppClass* k, std::vector<Object*>& out) {
        std::lock_guard<platform::Mutex> lock(mutex);
        if (cached_mb_cls != managed::classes.mono_behaviour) {
            cached_mb_cls = managed::classes.mono_behaviour;
            untyped_dirty = true;
            invalidate_queries();
        }
        const uint64_t gen = class_generation(class_id);
        if (!initialized || gen != last_gen) {
            const ClassDeltaBatch batch = drain_class_delta(class_id, this);
            const uint64_t bind_ep = managed_class_epoch();
            if (batch.full_reset) {
                by_class.clear();
                untyped.clear();
                untyped_engine_classes.clear();
                untyped_dirty = true;
                loc.clear();
                invalidate_queries();
                loc.reserve(batch.events.size());
                untyped.reserve(batch.events.size());
                for (const auto& [o, added] : batch.events) {
                    if (added) insert_untyped(o);
                }
            } else {
                for (const auto& [o, added] : batch.events) {
                    if (added) insert_untyped(o);
                    else remove_opaque(o);
                }
            }
            promote_untyped();
            if (class_id == ClassID::Placeholder && !untyped.empty() && bind_ep != last_bind_epoch)
                untyped_dirty = true;
            refresh_untyped_engine_classes_guarded();
            initialized = true;
            last_gen = batch.generation;
            last_bind_epoch = bind_ep;
            const QueryEntry& entry = ensure_query(k);
            if (!entry.matched_classes.empty() || entry.check_untyped) emit_matches(k, entry, out);
            return;
        }
        // Generation unchanged: only scan `untyped` when some Object::managed_class actually changed since last check.
        const uint64_t bind_ep = managed_class_epoch();
        if (bind_ep != last_bind_epoch || untyped_dirty) {
            const ObjectSnapshot guard = snapshot_guard();
            (void)guard;
            if (!untyped.empty()) {
                promote_untyped();
                if (class_id == ClassID::Placeholder && bind_ep != last_bind_epoch) untyped_dirty = true;
            }
            refresh_untyped_engine_classes_guarded();
            last_bind_epoch = bind_ep;
            const QueryEntry& entry = ensure_query(k);
            if (!entry.matched_classes.empty() || entry.check_untyped) emit_matches(k, entry, out);
            return;
        }
        const QueryEntry& entry = ensure_query(k);
        if (entry.matched_classes.empty() && !entry.check_untyped) return;
        const ObjectSnapshot guard = snapshot_guard();
        (void)guard;
        emit_matches(k, entry, out);
    }
};

ClassGroupCache& mono_behaviour_cache() {
    static ClassGroupCache cache(ClassID::MonoBehaviour);
    return cache;
}

ClassGroupCache& placeholder_cache() {
    static ClassGroupCache cache(ClassID::Placeholder);
    return cache;
}

bool is_interface_class(Il2CppClass* k) {
    // ECMA-335 TypeAttributes.Interface (0x00000020).
    return k && il2cpp::il2cpp_class_get_flags && (il2cpp::il2cpp_class_get_flags(k) & 0x20) != 0;
}

struct FindPlan {
    bool need_mb = false;
    bool need_ph = false;
    std::vector<ClassID> other_ids;
};

struct FindPlanCache {
    platform::Mutex mutex;
    uint64_t classes_gen = ~uint64_t(0);
    decltype(il2cpp::il2cpp_class_is_subclass_of) is_sub_fn = nullptr;
    decltype(il2cpp::il2cpp_class_get_flags) get_flags_fn = nullptr;
    Il2CppClass* mb_cls = nullptr;
    Il2CppClass* so_cls = nullptr;
    Il2CppClass* obj_cls = nullptr;
    std::unordered_map<Il2CppClass*, FindPlan> plans;

    FindPlan get(Il2CppClass* k) {
        std::lock_guard<platform::Mutex> lock(mutex);
        const uint64_t cgen = live_classes_generation();
        if (classes_gen != cgen || is_sub_fn != il2cpp::il2cpp_class_is_subclass_of ||
            get_flags_fn != il2cpp::il2cpp_class_get_flags || mb_cls != managed::classes.mono_behaviour ||
            so_cls != managed::classes.scriptable_object || obj_cls != managed::classes.object) {
            classes_gen = cgen;
            is_sub_fn = il2cpp::il2cpp_class_is_subclass_of;
            get_flags_fn = il2cpp::il2cpp_class_get_flags;
            mb_cls = managed::classes.mono_behaviour;
            so_cls = managed::classes.scriptable_object;
            obj_cls = managed::classes.object;
            plans.clear();
        }
        auto it = plans.find(k);
        if (it != plans.end()) return it->second;

        FindPlan plan;
        const bool k_is_iface = is_interface_class(k);
        // Radical stores both MonoBehaviours and ScriptableObjects under ClassID::MonoBehaviour
        // (player::create_scriptable_object, scriptable_object_create, scene.cpp:load_mono_behaviour).
        const bool k_matches_mb = k_is_iface || !mb_cls || !so_cls || managed::is_subclass(mb_cls, k) ||
                                  managed::is_subclass(k, mb_cls) || managed::is_subclass(so_cls, k) ||
                                  managed::is_subclass(k, so_cls);
        for (ClassID id : live_class_ids()) {
            if (id == ClassID::MonoBehaviour) {
                if (k_matches_mb) plan.need_mb = true;
                continue;
            }
            if (id == ClassID::Placeholder) {
                plan.need_ph = true;
                continue;
            }
            Il2CppClass* e = assets::engine_class(int32_t(id));
            if (!managed::is_subclass(e, k) && !managed::is_subclass(k, e)) continue;
            plan.other_ids.push_back(id);
        }
        return plans.emplace(k, std::move(plan)).first->second;
    }
};

FindPlanCache& find_plan_cache() {
    static FindPlanCache cache;
    return cache;
}

// All live objects whose managed class is k or derives from it; sorted by slot when `sort_by_slot` is true.
std::vector<Object*> find_objects_of_type(Il2CppClass* k, bool sort_by_slot = true) {
    std::vector<Object*> out;
    if (!k) return out;
    const FindPlan plan = find_plan_cache().get(k);
    if (plan.need_mb) mono_behaviour_cache().collect(k, out);
    if (plan.need_ph) placeholder_cache().collect(k, out);
    if (!plan.other_ids.empty()) {
        const ObjectSnapshot snap = objects_of_classes(plan.other_ids);
        Il2CppClass* last = nullptr;
        bool last_matches = false;
        for (Object* o : snap) {
            Il2CppClass* c = class_of_object(o);
            if (c != last) {
                last = c;
                last_matches = managed::is_subclass(c, k);
            }
            if (last_matches) out.push_back(o);
        }
    }
    if (sort_by_slot && out.size() > 1)
        std::sort(out.begin(), out.end(), [](const Object* a, const Object* b) { return a->slot < b->slot; });
    return out;
}

}  // namespace

namespace radical::bindings {
std::vector<Object*> find_objects_of_type_for_test(Il2CppClass* k) { return find_objects_of_type(k); }
}  // namespace radical::bindings

namespace {

std::string normalize_resource_path(std::string p) {
    for (char& c : p)
        if (c == '\\') c = '/';
    while (!p.empty() && p.back() == '/') p.pop_back();
    return p;
}

void boost_io_cache_for_handle(const serialize::ObjectHandle& h) {
    if (h.file && h.file->is_self_cached()) serialize::Bundle::boost_for_frame();
    else serialize::BlockCache::boost_shared_for_frame();
}

// Resources.Load: the first object at `path` whose class matches. A Component type asked of a
// prefab finds the component on its root GameObject, as in Unity.
Object* load_resource(const std::string& raw_path, Il2CppClass* type) {
    if (!assets::is_open()) return nullptr;
    std::string path = normalize_resource_path(raw_path);
    std::vector<serialize::ObjectHandle> found = assets::db().find_resources(path);
    for (serialize::ObjectHandle h : found) {
        Il2CppClass* k = assets::managed_class_of(h);
        if (!type || managed::is_subclass(k, type)) {
            if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
            return assets::load(h);
        }
    }
    if (type && managed::is_subclass(type, managed::classes.component)) {
        for (serialize::ObjectHandle h : found) {
            if (h.class_id() != int32_t(ClassID::GameObject)) continue;
            if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
            if (Component* c = player::get_component(fast_object_cast<GameObject>(assets::load(h)), type)) return c;
        }
    }
    static LogOnceLimit misses;
    if (log_once_take(misses, 20) < 20)
        RWARN("resources", "Resources.Load(\"%s\", %s): %s", raw_path.c_str(),
              type ? managed::class_full_name(type).c_str() : "null",
              found.empty() ? "no such path" : "no object of that type at the path");
    return nullptr;
}

// A managed UnityEngine.Object[] (element type `type` when it is an Object class).
Il2CppArray* object_array(const std::vector<Object*>& objs, Il2CppClass* type) {
    Il2CppClass* elem = type && managed::is_subclass(type, managed::classes.object) ? type : managed::classes.object;
    std::vector<Il2CppObject*> wrappers;
    for (Object* o : objs)
        if (Il2CppObject* w = assets::managed(o)) wrappers.push_back(w);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, wrappers.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < wrappers.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], wrappers[i]);
    return arr;
}

bool active_for_find(Object* o) {
    if (o->class_id == ClassID::GameObject) return static_cast<GameObject*>(o)->active_in_hierarchy();
    if (auto* c = fast_object_cast<Component>(o)) return c->game_object && c->game_object->active_in_hierarchy();
    return true;
}

// Scene objects: what FindObjectsByType sees. Assets (objects from non-scene files) are not.
bool is_scene_object(Object* o) {
    if (o->persistent_asset) return false;
    if (o->class_id == ClassID::GameObject) return true;
    if (auto* c = fast_object_cast<Component>(o)) {
        if (!o->is_component()) return true;
        return c->game_object && !c->game_object->persistent_asset;
    }
    return true;
}

}  // namespace

// --- Resources -----------------------------------------------------------------------------------

// Older bindings return a managed operation, sometimes a subclass. m_Ptr belongs to
// AsyncOperation in both cases. Allocate before starting work so a missing class or
// field can't leave an operation without a wrapper to release it.
static FieldInfo* operation_field() {
    auto* cls = managed::find_class("UnityEngine", "AsyncOperation");
    return cls ? il2cpp::il2cpp_class_get_field_from_name(cls, "m_Ptr") : nullptr;
}

template <class Start>
static Il2CppObject* make_operation(const char* class_name, Start start) {
    auto* field = operation_field();
    auto* cls = managed::find_class("UnityEngine", class_name);
    if (!field || !cls) return nullptr;
    Il2CppObject* wrapper = il2cpp::il2cpp_object_new(cls);
    if (!wrapper) return nullptr;
    intptr_t id = start();
    if (!id) return nullptr;
    std::memcpy(reinterpret_cast<uint8_t*>(wrapper) + il2cpp::il2cpp_field_get_offset(field), &id, sizeof id);
    player::async_op_set_managed(id, wrapper);
    return wrapper;
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::Load(System.String,System.Type)", Il2CppObject*, resources_load_direct,
              (Il2CppString* path, Il2CppReflectionType* type)) {
    return managed::wrapper_of(load_resource(managed::to_utf8(path), class_of(type)));
}

RADICAL_ICALL("UnityEngine.Resources::Load(System.String,System.Type)", Il2CppObject*, resources_load_legacy,
              (Il2CppString* path, Il2CppReflectionType* type)) {
    return resources_load_direct(path, type);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::Load_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, resources_load, (ManagedSpanWrapper* path, Il2CppReflectionType* type)) {
    if (!profile::enabled()) return managed::return_object(load_resource(managed::to_utf8(path), class_of(type)));
    // RADICAL_PROFILE: which loads are slow (a cold Resources.Load is a frame's hitch).
    const std::string p = managed::to_utf8(path);
    const double t0 = platform::now();
    Object* o = load_resource(p, class_of(type));
    const double ms = (platform::now() - t0) * 1000.0;
    if (ms >= 10.0) RLOG("resources", "Resources.Load(\"%s\") took %.1f ms", p.c_str(), ms);
    return managed::return_object(o);
}

static intptr_t load_resource_async(const std::string& path, Il2CppReflectionType* type) {
    // Decode now so ResourceRequest.asset can find the object through Resources.Load, and retain
    // its instance_id on the AsyncOperation so UnloadUnusedAssets keeps it alive until finalized.
    // Even a cache hit or a miss completes through the async queue, after subscription.
    Object* loaded = load_resource(path, class_of(type));
    return player::queue_resource_request(loaded ? loaded->instance_id : 0);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::LoadAsyncInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              intptr_t, resources_load_async, (ManagedSpanWrapper* path, Il2CppReflectionType* type)) {
    return load_resource_async(managed::to_utf8(path), type);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::LoadAsyncInternal(System.String,System.Type)", Il2CppObject*,
              resources_load_async_direct, (Il2CppString* path, Il2CppReflectionType* type)) {
    return make_operation("ResourceRequest", [&] { return load_resource_async(managed::to_utf8(path), type); });
}

RADICAL_ICALL("UnityEngine.Resources::LoadAsyncInternal(System.String,System.Type)", Il2CppObject*,
              resources_load_async_legacy, (Il2CppString* path, Il2CppReflectionType* type)) {
    return resources_load_async_direct(path, type);
}

static Il2CppArray* load_all_resources(const std::string& path, Il2CppReflectionType* type) {
    std::vector<Object*> out;
    Il2CppClass* want = class_of(type);
    if (assets::is_open()) {
        std::string p = normalize_resource_path(path);
        std::vector<serialize::ObjectHandle> found = assets::db().find_resources_prefix(p);
        std::unordered_set<Object*> seen;
        for (serialize::ObjectHandle h : found) {
            Il2CppClass* k = assets::managed_class_of(h);
            if (!want || managed::is_subclass(k, want)) {
                if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
                if (Object* o = assets::load(h); o && seen.insert(o).second) out.push_back(o);
            } else if (managed::is_subclass(want, managed::classes.component) &&
                       h.class_id() == int32_t(ClassID::GameObject)) {
                if (!assets::is_loaded(h)) boost_io_cache_for_handle(h);
                if (Component* c = player::get_component(fast_object_cast<GameObject>(assets::load(h)), want);
                    c && seen.insert(c).second)
                    out.push_back(c);
            }
        }
    }
    return object_array(out, managed::classes.object);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::LoadAll_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Type)",
              Il2CppArray*, resources_load_all, (ManagedSpanWrapper* path, Il2CppReflectionType* type)) {
    return load_all_resources(managed::to_utf8(path), type);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::LoadAll(System.String,System.Type)", Il2CppArray*,
              resources_load_all_direct, (Il2CppString* path, Il2CppReflectionType* type)) {
    return load_all_resources(managed::to_utf8(path), type);
}

RADICAL_ICALL("UnityEngine.Resources::LoadAll(System.String,System.Type)", Il2CppArray*,
              resources_load_all_legacy, (Il2CppString* path, Il2CppReflectionType* type)) {
    return resources_load_all_direct(path, type);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::FindObjectsOfTypeAll(System.Type)", Il2CppArray*,
              resources_find_objects_of_type_all, (Il2CppReflectionType* type)) {
    Il2CppClass* k = class_of(type);
    return object_array(find_objects_of_type(k), k);
}

RADICAL_ICALL("UnityEngine.Resources::FindObjectsOfTypeAll(System.Type)", Il2CppArray*,
              resources_find_objects_of_type_all_legacy, (Il2CppReflectionType* type)) {
    return resources_find_objects_of_type_all(type);
}

RADICAL_ICALL("UnityEngine.ResourcesAPIInternal::UnloadAsset_Injected(System.IntPtr)", void, resources_unload_asset,
              (intptr_t asset)) {
    // Unity frees the asset's data and reloads it on next use. A texture does the same here (its device copy and pixels
    // go; the next use reads it again); other assets stay loaded.
    Object* o = object_from_ptr(asset);
    if (o && o->class_id == ClassID::Texture2D) {
        auto* t = static_cast<render::Texture2D*>(o);
        if (t->unload_asset_data()) {
            RLOG_ONCE_KEY("resources", uint64_t(uintptr_t(t)), "Resources.UnloadAsset(%s): texture unloaded (logged once each)",
                          t->name.c_str());
            return;
        }
    }
    RLOG_ONCE("resources", "Resources.UnloadAsset(%s): assets stay loaded (logged once)",
              o ? o->effective_name().c_str() : "null");
}

RADICAL_DIRECT_VOID0("UnityEngine.ResourcesAPIInternal::UnloadAsset(UnityEngine.Object)",
                     resources_unload_asset_direct, resources_unload_asset)
RADICAL_DIRECT_VOID0("UnityEngine.Resources::UnloadAsset(UnityEngine.Object)",
                     resources_unload_asset_legacy, resources_unload_asset)

RADICAL_ICALL("UnityEngine.Resources::UnloadUnusedAssets_Injected()", intptr_t, resources_unload_unused, ()) {
    player::unload_unused_assets("Resources.UnloadUnusedAssets");
    return player::create_completed_async_op();
}

RADICAL_ICALL("UnityEngine.Resources::UnloadUnusedAssets()", Il2CppObject*, resources_unload_unused_direct, ()) {
    return make_operation("AsyncOperation", resources_unload_unused);
}

namespace {

bool iequals_ascii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

Object* load_builtin_resource(const std::string& raw_path, Il2CppClass* want) {
    if (!assets::is_open() || raw_path.empty()) return nullptr;
    const std::string path = normalize_resource_path(raw_path);
    const size_t slash = path.find_last_of('/');
    const std::string_view base =
        (slash == std::string::npos) ? std::string_view(path) : std::string_view(path).substr(slash + 1);
    const size_t dot = base.find_last_of('.');
    const std::string_view stem = (dot == std::string_view::npos) ? base : base.substr(0, dot);

    auto matches_name = [&](std::string_view name) {
        return !name.empty() &&
               (iequals_ascii(name, path) || iequals_ascii(name, base) || iequals_ascii(name, stem));
    };

    auto& db = assets::db();
    for (const char* file_name : {"Resources/unity default resources", "Resources/unity_builtin_extra"}) {
        serialize::SerializedFile* f = db.file(file_name);
        if (!f) continue;
        for (const serialize::ObjectInfo& info : f->objects()) {
            serialize::ObjectHandle h{f, &info};
            if (want && !managed::is_subclass(assets::managed_class_of(h), want)) continue;
            if (matches_name(db.object_name(h))) return assets::load(h);
        }
    }
    RWARN_ONCE_KEY("resources", raw_path.c_str(), "Resources.GetBuiltinResource(%s, \"%s\"): not found",
                   want ? managed::class_full_name(want).c_str() : "null", raw_path.c_str());
    return nullptr;
}

const std::vector<std::string>* g_test_build_scenes = nullptr;

}  // namespace

namespace radical::bindings {
void set_build_scenes_for_test(const std::vector<std::string>* scenes) { g_test_build_scenes = scenes; }
}  // namespace radical::bindings

RADICAL_ICALL("UnityEngine.Resources::GetBuiltinResource(System.Type,System.String)", Il2CppObject*,
              resources_get_builtin_resource, (Il2CppReflectionType* type, Il2CppString* path)) {
    return managed::wrapper_of(load_builtin_resource(managed::to_utf8(path), class_of(type)));
}

RADICAL_ICALL("UnityEngine.Resources::GetBuiltinResource_Injected(System.Type,UnityEngine.Bindings.ManagedSpanWrapper&)",
              intptr_t, resources_get_builtin_resource_injected,
              (Il2CppReflectionType* type, ManagedSpanWrapper* path)) {
    return managed::return_object(load_builtin_resource(managed::to_utf8(path), class_of(type)));
}

// --- AsyncOperation ------------------------------------------------------------------------------

// Earlier bindings pass the managed AsyncOperation. Unlike UnityEngine.Object this wrapper
// owns a native operation ID in m_Ptr and releases it through InternalDestroy.
static intptr_t operation_id(Il2CppObject* self) {
    intptr_t id = 0;
    if (auto* field = operation_field(); self && field) il2cpp::il2cpp_field_get_value(self, field, &id);
    return id;
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_isDone()", bool, async_done_direct, (Il2CppObject* self)) {
    return player::async_op_is_done(operation_id(self));
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_progress()", float, async_progress_direct, (Il2CppObject* self)) {
    return player::async_op_progress(operation_id(self));
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_allowSceneActivation()", bool, async_activation_direct,
              (Il2CppObject* self)) {
    return player::async_op_get_allow_activation(operation_id(self));
}

RADICAL_ICALL("UnityEngine.AsyncOperation::set_allowSceneActivation(System.Boolean)", void, async_set_activation_direct,
              (Il2CppObject* self, bool value)) {
    player::async_op_set_allow_activation(operation_id(self), value);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::InternalSetManagedObject(System.IntPtr,UnityEngine.AsyncOperation)", void,
              async_set_managed, (intptr_t ptr, Il2CppObject* self)) {
    player::async_op_set_managed(ptr, self);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::InternalDestroy(System.IntPtr)", void, async_destroy, (intptr_t ptr)) {
    player::async_op_destroy(ptr);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_isDone_Injected(System.IntPtr)", bool, async_is_done, (intptr_t ptr)) {
    return player::async_op_is_done(ptr);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_progress_Injected(System.IntPtr)", float, async_progress, (intptr_t ptr)) {
    return player::async_op_progress(ptr);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_priority_Injected(System.IntPtr)", int32_t, async_get_priority,
              (intptr_t ptr)) {
    return player::async_op_get_priority(ptr);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::set_priority_Injected(System.IntPtr,System.Int32)", void, async_set_priority,
              (intptr_t ptr, int32_t value)) {
    player::async_op_set_priority(ptr, value);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::get_allowSceneActivation_Injected(System.IntPtr)", bool,
              async_get_allow_activation, (intptr_t ptr)) {
    return player::async_op_get_allow_activation(ptr);
}

RADICAL_ICALL("UnityEngine.AsyncOperation::set_allowSceneActivation_Injected(System.IntPtr,System.Boolean)", void,
              async_set_allow_activation, (intptr_t ptr, bool value)) {
    player::async_op_set_allow_activation(ptr, value);
}

// --- Object lookup -----------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Object::FindObjectsByType(System.Type,UnityEngine.FindObjectsInactive,UnityEngine.FindObjectsSortMode)",
              Il2CppArray*, object_find_objects_by_type,
              (Il2CppReflectionType* type, int32_t find_inactive, int32_t sort_mode)) {
    // FindObjectsInactive: 0 Exclude, 1 Include. FindObjectsSortMode: 0 None, 1 InstanceID.
    Il2CppClass* k = class_of(type);
    std::vector<Object*> out = find_objects_of_type(k, /*sort_by_slot=*/false);
    out.erase(std::remove_if(out.begin(), out.end(),
                             [&](Object* o) { return !is_scene_object(o) || (find_inactive == 0 && !active_for_find(o)); }),
              out.end());
    if (out.size() > 1) {
        if (sort_mode == 1)
            std::sort(out.begin(), out.end(), [](const Object* a, const Object* b) { return a->instance_id < b->instance_id; });
        else
            std::sort(out.begin(), out.end(), [](const Object* a, const Object* b) { return a->slot < b->slot; });
    }
    return object_array(out, k);
}

// GameObject.FindWithTag / FindGameObjectsWithTag (player::find_game_object_with_tag / game_objects_with_tag).
RADICAL_ICALL("UnityEngine.GameObject::FindGameObjectWithTag(System.String)", Il2CppObject*,
              game_object_find_with_tag_direct, (Il2CppString* tag)) {
    return managed::wrapper_of(player::find_game_object_with_tag(managed::to_utf8(tag)));
}

RADICAL_ICALL("UnityEngine.GameObject::FindGameObjectWithTag_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              game_object_find_with_tag, (ManagedSpanWrapper* tag)) {
    return managed::return_object(player::find_game_object_with_tag(managed::to_utf8(tag)));
}

RADICAL_ICALL("UnityEngine.GameObject::FindGameObjectsWithTag(System.String)", Il2CppArray*,
              game_object_find_all_with_tag_direct, (Il2CppString* tag)) {
    std::vector<GameObject*> found = player::game_objects_with_tag(managed::to_utf8(tag));
    return object_array(std::vector<Object*>(found.begin(), found.end()), managed::classes.game_object);
}

RADICAL_ICALL("UnityEngine.GameObject::FindGameObjectsWithTag_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              Il2CppArray*, game_object_find_all_with_tag, (ManagedSpanWrapper* tag)) {
    std::vector<GameObject*> found = player::game_objects_with_tag(managed::to_utf8(tag));
    return object_array(std::vector<Object*>(found.begin(), found.end()), managed::classes.game_object);
}

RADICAL_ICALL("UnityEngine.GameObject::Find(System.String)", Il2CppObject*, game_object_find_direct,
              (Il2CppString* name)) {
    return managed::wrapper_of(player::find_game_object(managed::to_utf8(name)));
}

// GameObject.Find (player::find_game_object).
RADICAL_ICALL("UnityEngine.GameObject::Find_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", intptr_t,
              game_object_find, (ManagedSpanWrapper* name_span)) {
    return managed::return_object(player::find_game_object(managed::SpanUtf8(name_span).view()));
}

RADICAL_ICALL("UnityEngine.Object::FindObjectsOfType(System.Type,System.Boolean)", Il2CppArray*,
              object_find_objects_of_type, (Il2CppReflectionType* type, bool include_inactive)) {
    return object_find_objects_by_type(type, include_inactive ? 1 : 0, 1);
}

RADICAL_ICALL("UnityEngine.Object::FindObjectsOfType(System.Type)", Il2CppArray*,
              object_find_objects_of_type_legacy, (Il2CppReflectionType* type)) {
    return object_find_objects_of_type(type, false);
}

RADICAL_ICALL("UnityEngine.Object::ForceLoadFromInstanceID_Injected(System.Int32)", intptr_t, object_force_load,
              (int32_t instance_id)) {
    return instance_id ? managed::return_object(find_object(instance_id)) : 0;
}

// Unity 6000.3 passes EntityId by reference (TileData.get_sprite, etc.).
RADICAL_ICALL("UnityEngine.Object::ForceLoadFromInstanceID_Injected(UnityEngine.EntityId&)", intptr_t,
              object_force_load_entity_id, (const int32_t* instance_id)) {
    return (instance_id && *instance_id) ? managed::return_object(find_object(*instance_id)) : 0;
}

RADICAL_ICALL("UnityEngine.Object::ForceLoadFromInstanceID(System.Int32)", Il2CppObject*, object_force_load_direct,
              (int32_t instance_id)) {
    return instance_id ? managed::wrapper_of(find_object(instance_id)) : nullptr;
}

RADICAL_ICALL("UnityEngine.Object::ToString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              object_to_string, (intptr_t self, ManagedSpanWrapper* ret)) {
    Object* o = object_from_ptr(self);
    std::string s;
    if (o) s = o->effective_name() + " (" + managed::class_full_name(class_of_object(o)) + ")";
    managed::set_out_string(ret, s);
}

RADICAL_ICALL("UnityEngine.Object::ToString(UnityEngine.Object)", Il2CppString*, object_to_string_direct,
              (Il2CppObject* self)) {
    Object* o = object_from_ptr(managed::cached_ptr(self));
    std::string s;
    if (o) s = o->effective_name() + " (" + managed::class_full_name(class_of_object(o)) + ")";
    return il2cpp::il2cpp_string_new(s.c_str());
}

// --- TextAsset -------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.TextAsset::get_bytes_Injected(System.IntPtr)", Il2CppArray*, text_asset_get_bytes,
              (intptr_t self)) {
    static Il2CppClass* byte_class = managed::find_class("System", "Byte");
    auto* t = object_cast<TextAsset>(self);
    size_t n = t ? t->byte_size() : 0;
    Il2CppArray* arr = il2cpp::il2cpp_array_new(byte_class, n);
    if (n && arr) {
        void* dst = managed::array_data(arr);
        if (!t->read_bytes(dst, n)) std::memset(dst, 0, n);
        // LoadImage on these bytes then finds their TextAsset without comparing them (render/texture_pack.h).
        render::texture_pack::note_text_asset_bytes(dst, n, t);
    }
    return arr;
}

RADICAL_DIRECT_GET("UnityEngine.TextAsset::get_bytes()", Il2CppArray*, text_asset_bytes_direct, text_asset_get_bytes)

RADICAL_ICALL("UnityEngine.TextAsset::Internal_CreateInstance_Injected(UnityEngine.TextAsset,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, text_asset_create, (Il2CppObject* self, ManagedSpanWrapper* text)) {
    auto* t = new TextAsset();
    t->bytes = managed::to_utf8(text);
    managed::bind_wrapper(t, self);
}

RADICAL_ICALL("UnityEngine.TextAsset::Internal_CreateInstance(UnityEngine.TextAsset,System.String)", void,
              text_asset_create_direct, (Il2CppObject* self, Il2CppString* text)) {
    auto* t = new TextAsset();
    t->bytes = managed::to_utf8(text);
    managed::bind_wrapper(t, self);
}

// --- AudioClip (data only) -------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.AudioClip::get_length_Injected(System.IntPtr)", float, audio_clip_get_length, (intptr_t self)) {
    auto* c = object_cast<AudioClip>(self);
    return c ? c->length : 0.0f;
}

RADICAL_DIRECT_GET("UnityEngine.AudioClip::get_length()", float, audio_clip_get_length_direct, audio_clip_get_length)

// --- SceneManager & Scene --------------------------------------------------------------------------

namespace {

struct LoadSceneParameters {
    int32_t load_scene_mode;
    int32_t local_physics_mode;
};

}  // namespace

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::GetNumScenesInBuildSettings()", int32_t,
              scene_api_num_build_scenes, ()) {
    if (g_test_build_scenes) return int32_t(g_test_build_scenes->size());
    return assets::is_open() ? int32_t(assets::settings().scenes.size()) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex(System.Int32)", Il2CppString*,
              scene_utility_get_scene_path_by_build_index, (int32_t build_index)) {
    const std::vector<std::string>* scenes =
        g_test_build_scenes ? g_test_build_scenes : (assets::is_open() ? &assets::settings().scenes : nullptr);
    if (scenes && build_index >= 0 && size_t(build_index) < scenes->size()) {
        const std::string& p = (*scenes)[size_t(build_index)];
        return il2cpp::il2cpp_string_new_len(p.data(), uint32_t(p.size()));
    }
    return il2cpp::il2cpp_string_new_len("", 0);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_utility_get_scene_path_by_build_index_injected,
              (int32_t build_index, ManagedSpanWrapper* ret)) {
    const std::vector<std::string>* scenes =
        g_test_build_scenes ? g_test_build_scenes : (assets::is_open() ? &assets::settings().scenes : nullptr);
    if (scenes && build_index >= 0 && size_t(build_index) < scenes->size())
        managed::set_out_string(ret, (*scenes)[size_t(build_index)]);
    else
        managed::set_out_string(ret, "");
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneUtility::GetBuildIndexByScenePath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, scene_utility_get_build_index_by_scene_path_injected, (ManagedSpanWrapper* scene_path)) {
    return player::build_index_by_scene_path(managed::to_utf8(scene_path));
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneUtility::GetBuildIndexByScenePath(System.String)", int32_t,
              scene_utility_get_build_index_by_scene_path, (Il2CppString* scene_path)) {
    return player::build_index_by_scene_path(managed::to_utf8(scene_path));
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::GetSceneByBuildIndex_Injected(System.Int32,UnityEngine.SceneManagement.Scene&)",
              void, scene_api_get_by_build_index, (int32_t build_index, int32_t* ret)) {
    *ret = player::scene_by_build_index(build_index);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::LoadSceneAsyncNameIndexInternal_Injected(System.String,System.Int32,UnityEngine.SceneManagement.LoadSceneParameters&,System.Boolean)",
              Il2CppObject*, scene_load_direct,
              (Il2CppString* name, int32_t index, LoadSceneParameters* params, bool complete_next_frame)) {
    return make_operation("AsyncOperation", [&] {
        return player::queue_load_scene_async(managed::to_utf8(name), index, params ? params->load_scene_mode : 0,
                                              complete_next_frame);
    });
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::LoadSceneAsyncNameIndexInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,UnityEngine.SceneManagement.LoadSceneParameters&,System.Boolean)",
              intptr_t, scene_api_load_scene_async,
              (ManagedSpanWrapper* scene_name, int32_t scene_build_index, LoadSceneParameters* params,
               bool must_complete_next_frame)) {
    int32_t mode = params ? params->load_scene_mode : 0;
    return player::queue_load_scene_async(managed::to_utf8(scene_name), scene_build_index, mode,
                                          must_complete_next_frame);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManagerAPIInternal::UnloadSceneNameIndexInternal_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32,System.Boolean,UnityEngine.SceneManagement.UnloadSceneOptions,System.Boolean&)",
              intptr_t, scene_api_unload_scene_name_index,
              (ManagedSpanWrapper* scene_name, int32_t scene_build_index, bool immediately, int32_t options,
               bool* out_success)) {
    // SceneManager.UnloadScene passes immediately = true; UnloadSceneAsync queues behind earlier operations.
    const int32_t handle = player::scene_handle_by_name_or_index(managed::to_utf8(scene_name), scene_build_index);
    if (immediately) {
        bool ok = handle && player::unload_scene_runtime(handle);
        if (out_success) *out_success = ok;
        return ok ? player::create_completed_async_op() : 0;
    }
    intptr_t op = handle ? player::queue_unload_scene_async(handle) : 0;
    if (out_success) *out_success = op != 0;
    return op;
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::get_sceneCount()", int32_t, scene_manager_count, ()) {
    return player::scene_count();
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::get_loadedSceneCount()", int32_t, scene_manager_loaded_count,
              ()) {
    return player::loaded_scene_count();
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetActiveScene_Injected(UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_active, (int32_t* ret)) {
    *ret = player::active_scene_handle();
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::SetActiveScene_Injected(UnityEngine.SceneManagement.Scene&)",
              bool, scene_manager_set_active, (int32_t* scene)) {
    return scene && player::set_active_scene(*scene);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::CanSetAsActiveScene_Injected(UnityEngine.SceneManagement.Scene&)",
              bool, scene_manager_can_set_active, (int32_t* scene)) {
    return scene && player::scene_is_loaded(*scene);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetSceneByPath_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_by_path, (ManagedSpanWrapper* path, int32_t* ret)) {
    *ret = player::scene_by_path(managed::to_utf8(path));
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetSceneByName_Injected(UnityEngine.Bindings.ManagedSpanWrapper&,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_by_name, (ManagedSpanWrapper* name, int32_t* ret)) {
    *ret = player::scene_by_name(managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::GetSceneAt_Injected(System.Int32,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_get_at, (int32_t index, int32_t* ret)) {
    *ret = player::scene_at(index);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::UnloadSceneInternal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.SceneManagement.UnloadSceneOptions)",
              bool, scene_manager_unload_internal, (int32_t* scene, int32_t options)) {
    return scene && player::unload_scene_runtime(*scene);
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::UnloadSceneAsyncInternal_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.SceneManagement.UnloadSceneOptions)",
              intptr_t, scene_manager_unload_async_internal, (int32_t* scene, int32_t options)) {
    return scene ? player::queue_unload_scene_async(*scene) : 0;
}

// Unity: MergeScenes(sourceScene, destinationScene) throws ArgumentException for an invalid or unloaded scene; merging
// a scene into itself does nothing (conformance `merge`).
RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::MergeScenes_Injected(UnityEngine.SceneManagement.Scene&,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_merge_scenes, (int32_t* source, int32_t* destination)) {
    if (!source || !destination || !player::merge_scenes(*source, *destination))
        managed::raise("System", "ArgumentException",
                       "MergeScenes: the source and destination scenes must be valid and loaded");
}

RADICAL_ICALL("UnityEngine.SceneManagement.SceneManager::MoveGameObjectToScene_Injected(System.IntPtr,UnityEngine.SceneManagement.Scene&)",
              void, scene_manager_move_go, (intptr_t go, int32_t* scene)) {
    if (scene) player::move_game_object_to_scene(object_cast<GameObject>(go), *scene);
}

namespace {

bool scene_is_valid_impl(int32_t handle) { return player::find_scene(handle) != nullptr; }

void scene_get_path_impl(int32_t handle, ManagedSpanWrapper* ret) {
    const player::SceneRecord* s = player::find_scene(handle);
    managed::set_out_string(ret, s ? s->path : std::string());
}

void scene_get_name_impl(int32_t handle, ManagedSpanWrapper* ret) {
    const player::SceneRecord* s = player::find_scene(handle);
    managed::set_out_string(ret, s ? s->name : std::string());
}

bool scene_get_is_loaded_impl(int32_t handle) {
    const player::SceneRecord* s = player::find_scene(handle);
    return s && s->loaded;
}

int32_t scene_get_loading_state_impl(int32_t handle) {
    const player::SceneRecord* s = player::find_scene(handle);
    if (!s) return 0;             // LoadingState.NotLoaded = 0
    if (s->loaded) return 2;      // LoadingState.Loaded = 2
    return s->loading ? 1 : 0;    // LoadingState.Loading = 1
}

int32_t scene_get_build_index_impl(int32_t handle) {
    const player::SceneRecord* s = player::find_scene(handle);
    return s ? s->build_index : -1;
}

int32_t scene_get_root_count_impl(int32_t handle) { return int32_t(player::scene_root_game_objects(handle).size()); }

void scene_get_root_game_objects_impl(int32_t handle, Il2CppObject* result_list) {
    if (!result_list) return;
    const auto* layout = bindings::list_layout(il2cpp::il2cpp_object_get_class(result_list));
    if (!layout || layout->elem != managed::classes.game_object) return;

    // Scene.GetRootGameObjects reserves rootCount, clears the list and skips this call for an empty scene.
    const auto roots = player::scene_root_game_objects(handle);
    std::vector<Il2CppObject*> wrappers;
    wrappers.reserve(roots.size());
    for (GameObject* go : roots)
        if (Il2CppObject* w = managed::wrapper_of(go)) wrappers.push_back(w);
    bindings::fill_ref_list(result_list, wrappers.data(), wrappers.size(), managed::classes.game_object);
}

}  // namespace

// Unity 6000.3 Scene icalls (SceneHandle& by ref).
RADICAL_ICALL("UnityEngine.SceneManagement.Scene::IsValidInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              bool, scene_is_valid, (int32_t* handle)) {
    return handle && scene_is_valid_impl(*handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetPathInternal_Injected(UnityEngine.SceneManagement.SceneHandle&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_get_path, (int32_t* handle, ManagedSpanWrapper* ret)) {
    scene_get_path_impl(handle ? *handle : 0, ret);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetNameInternal_Injected(UnityEngine.SceneManagement.SceneHandle&,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_get_name, (int32_t* handle, ManagedSpanWrapper* ret)) {
    scene_get_name_impl(handle ? *handle : 0, ret);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetIsLoadedInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              bool, scene_get_is_loaded, (int32_t* handle)) {
    return handle && scene_get_is_loaded_impl(*handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetLoadingStateInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              int32_t, scene_get_loading_state, (int32_t* handle)) {
    return handle ? scene_get_loading_state_impl(*handle) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetBuildIndexInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              int32_t, scene_get_build_index, (int32_t* handle)) {
    return handle ? scene_get_build_index_impl(*handle) : -1;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetRootCountInternal_Injected(UnityEngine.SceneManagement.SceneHandle&)",
              int32_t, scene_get_root_count, (int32_t* handle)) {
    return handle ? scene_get_root_count_impl(*handle) : 0;
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetRootGameObjectsInternal_Injected(UnityEngine.SceneManagement.SceneHandle&,System.Object)",
              void, scene_get_root_game_objects, (int32_t* handle, Il2CppObject* result_list)) {
    if (handle) scene_get_root_game_objects_impl(*handle, result_list);
}

// Unity 2020 returns a managed string directly, without a span out parameter.
RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetNameInternal(System.Int32)", Il2CppString*, scene_get_name_direct,
              (int32_t handle)) {
    const player::SceneRecord* s = player::find_scene(handle);
    return il2cpp::il2cpp_string_new(s ? s->name.c_str() : "");
}

// Unity 6000.0 Scene icalls (Int32 handle by value).
RADICAL_ICALL("UnityEngine.SceneManagement.Scene::IsValidInternal(System.Int32)", bool, scene_is_valid_6000_0,
              (int32_t handle)) {
    return scene_is_valid_impl(handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetPathInternal_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_get_path_6000_0, (int32_t handle, ManagedSpanWrapper* ret)) {
    scene_get_path_impl(handle, ret);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetNameInternal_Injected(System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, scene_get_name_6000_0, (int32_t handle, ManagedSpanWrapper* ret)) {
    scene_get_name_impl(handle, ret);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetIsLoadedInternal(System.Int32)", bool, scene_get_is_loaded_6000_0,
              (int32_t handle)) {
    return scene_get_is_loaded_impl(handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetLoadingStateInternal(System.Int32)", int32_t,
              scene_get_loading_state_6000_0, (int32_t handle)) {
    return scene_get_loading_state_impl(handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetBuildIndexInternal(System.Int32)", int32_t,
              scene_get_build_index_6000_0, (int32_t handle)) {
    return scene_get_build_index_impl(handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetRootCountInternal(System.Int32)", int32_t,
              scene_get_root_count_6000_0, (int32_t handle)) {
    return scene_get_root_count_impl(handle);
}

RADICAL_ICALL("UnityEngine.SceneManagement.Scene::GetRootGameObjectsInternal(System.Int32,System.Object)", void,
              scene_get_root_game_objects_6000_0, (int32_t handle, Il2CppObject* result_list)) {
    scene_get_root_game_objects_impl(handle, result_list);
}

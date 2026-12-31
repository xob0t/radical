#include "assets/assets.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "assets/asset_objects.h"
#include "assets/managed_fields.h"
#include "assets/scene.h"
#include "core/frame_counts.h"
#include "core/log.h"
#include "core/profile.h"
#include "player/first_use.h"
#include "render/shader.h"
#include "scripting/managed.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"
#include "core/mutex.h"

namespace radical::assets {

namespace {

namespace ser = serialize;

struct Registry {
    std::unordered_map<int32_t, Factory> factories;
};
Registry& registry() {
    static Registry r;  // filled by static initializers in any order
    return r;
}

std::unique_ptr<ser::AssetDatabase> g_db;
bool g_open = false;

Object* kLoadingSentinel() { return reinterpret_cast<Object*>(uintptr_t(1)); }

// Open-addressed table (linear probing, backward-shift deletion) mapping (file, path_id) -> Object*
// (or kLoadingSentinel() while a factory is in progress). 24 B/slot, one contiguous allocation.
struct AssetCache {
    struct Slot {
        const ser::SerializedFile* file = nullptr;
        int64_t path_id = 0;
        Object* object = nullptr;
    };
    std::vector<Slot> slots;
    size_t used = 0;

    static size_t hash(const ser::SerializedFile* f, int64_t path_id) {
        uint64_t a = uint64_t(reinterpret_cast<uintptr_t>(f)) >> 3;
        uint64_t b = uint64_t(path_id);
        uint64_t x = (a * 0x9E3779B97F4A7C15ull) ^ (b * 0xBF58476D1CE4E5B9ull);
        return size_t(x ^ (x >> 31));
    }
    size_t mask() const { return slots.size() - 1; }
    void rehash(size_t next_cap) {
        std::vector<Slot> grown(next_cap);
        std::vector<Slot> old;
        old.swap(slots);
        slots.swap(grown);
        for (const Slot& s : old) {
            if (!s.file) continue;
            size_t i = hash(s.file, s.path_id) & mask();
            while (slots[i].file) i = (i + 1) & mask();
            slots[i] = s;
        }
    }
    Object** find(const ser::SerializedFile* f, int64_t path_id) {
        if (slots.empty() || !f) return nullptr;
        for (size_t i = hash(f, path_id) & mask(); slots[i].file; i = (i + 1) & mask()) {
            if (slots[i].file == f && slots[i].path_id == path_id) return &slots[i].object;
        }
        return nullptr;
    }
    Object*& upsert(const ser::SerializedFile* f, int64_t path_id) {
        if (slots.empty() || (used + 1) * 10 > slots.size() * 7)
            rehash(slots.empty() ? 1024 : slots.size() * 2);
        size_t i = hash(f, path_id) & mask();
        while (slots[i].file) {
            if (slots[i].file == f && slots[i].path_id == path_id) return slots[i].object;
            i = (i + 1) & mask();
        }
        slots[i] = Slot{f, path_id, nullptr};
        used++;
        return slots[i].object;
    }
    void erase_if_matches(const ser::SerializedFile* f, int64_t path_id, const Object* expected) {
        if (slots.empty() || !f) return;
        size_t i = hash(f, path_id) & mask();
        while (slots[i].file && !(slots[i].file == f && slots[i].path_id == path_id)) i = (i + 1) & mask();
        if (!slots[i].file || slots[i].object != expected) return;
        for (size_t j = (i + 1) & mask(); slots[j].file; j = (j + 1) & mask()) {
            const size_t home = hash(slots[j].file, slots[j].path_id) & mask();
            if (((j - home) & mask()) >= ((j - i) & mask())) {
                slots[i] = slots[j];
                i = j;
            }
        }
        slots[i] = Slot{};
        used--;
    }
    void erase_by_files(const std::unordered_set<const ser::SerializedFile*>& dead_files) {
        if (slots.empty() || dead_files.empty()) return;
        std::vector<Slot> kept;
        kept.reserve(used);
        bool removed = false;
        for (const Slot& s : slots) {
            if (!s.file) continue;
            if (dead_files.count(s.file)) {
                removed = true;
                continue;
            }
            kept.push_back(s);
        }
        if (!removed) return;
        std::fill(slots.begin(), slots.end(), Slot{});
        used = 0;
        for (const Slot& s : kept) {
            size_t i = hash(s.file, s.path_id) & mask();
            while (slots[i].file) i = (i + 1) & mask();
            slots[i] = s;
            used++;
        }
    }
    HeapBytes memory_bytes() const {
        HeapBytes h;
        h.add(slots.capacity() * sizeof(Slot));
        return h;
    }
};

// Open-addressed reverse map Object* -> ObjectHandle for persistent assets in g_cache.
// Scene objects live in SceneLoadState::origins while their SceneLoadScope is active and take 0 bytes after load.
struct OriginTable {
    struct Slot {
        const Object* obj = nullptr;
        ser::ObjectHandle handle;
    };
    std::vector<Slot> slots;
    size_t used = 0;

    static size_t hash(const Object* p) {
        uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(p)) >> 3;
        x *= 0x9E3779B97F4A7C15ull;
        return size_t(x ^ (x >> 29));
    }
    size_t mask() const { return slots.size() - 1; }
    void rehash(size_t next_cap) {
        std::vector<Slot> grown(next_cap);
        std::vector<Slot> old;
        old.swap(slots);
        slots.swap(grown);
        for (const Slot& s : old) {
            if (!s.obj) continue;
            size_t i = hash(s.obj) & mask();
            while (slots[i].obj) i = (i + 1) & mask();
            slots[i] = s;
        }
    }
    ser::ObjectHandle find(const Object* p) const {
        if (slots.empty() || !p) return {};
        for (size_t i = hash(p) & mask(); slots[i].obj; i = (i + 1) & mask()) {
            if (slots[i].obj == p) return slots[i].handle;
        }
        return {};
    }
    void insert_or_assign(const Object* p, ser::ObjectHandle h) {
        if (slots.empty() || (used + 1) * 10 > slots.size() * 7)
            rehash(slots.empty() ? 1024 : slots.size() * 2);
        size_t i = hash(p) & mask();
        while (slots[i].obj) {
            if (slots[i].obj == p) {
                slots[i].handle = h;
                return;
            }
            i = (i + 1) & mask();
        }
        slots[i] = Slot{p, h};
        used++;
    }
    bool erase(const Object* p, ser::ObjectHandle& out) {
        if (slots.empty() || !p) return false;
        size_t i = hash(p) & mask();
        while (slots[i].obj && slots[i].obj != p) i = (i + 1) & mask();
        if (!slots[i].obj) return false;
        out = slots[i].handle;
        for (size_t j = (i + 1) & mask(); slots[j].obj; j = (j + 1) & mask()) {
            const size_t home = hash(slots[j].obj) & mask();
            if (((j - home) & mask()) >= ((j - i) & mask())) {
                slots[i] = slots[j];
                i = j;
            }
        }
        slots[i] = Slot{};
        used--;
        return true;
    }
    void erase_by_files(const std::unordered_set<const ser::SerializedFile*>& dead_files,
                        std::vector<const Object*>& removed_objs) {
        if (slots.empty() || dead_files.empty()) return;
        std::vector<Slot> kept;
        kept.reserve(used);
        bool removed = false;
        for (const Slot& s : slots) {
            if (!s.obj) continue;
            if (dead_files.count(s.handle.file)) {
                removed = true;
                removed_objs.push_back(s.obj);
                continue;
            }
            kept.push_back(s);
        }
        if (!removed) return;
        std::fill(slots.begin(), slots.end(), Slot{});
        used = 0;
        for (const Slot& s : kept) {
            size_t i = hash(s.obj) & mask();
            while (slots[i].obj) i = (i + 1) & mask();
            slots[i] = s;
            used++;
        }
    }
    HeapBytes memory_bytes() const {
        HeapBytes h;
        h.add(slots.capacity() * sizeof(Slot));
        return h;
    }
};

struct Entry {
    Object* object = nullptr;
    bool loading = false;
};
AssetCache g_cache;
struct SceneLoadState {
    const ser::SerializedFile* file = nullptr;
    std::unordered_map<int64_t, Entry> entries;
    std::unordered_map<const Object*, ser::ObjectHandle> origins;
    SceneLoadState* prev = nullptr;
};
SceneLoadState* g_scene_load = nullptr;
platform::Mutex g_origin_mutex;
OriginTable g_origin;
std::vector<Object*> g_loaded;
std::vector<uint32_t> g_loaded_pos;  // indexed by Object::slot, ~0u when absent

void loaded_add(Object* o) {
    if (!o) return;
    const uint32_t idx = static_cast<uint32_t>(g_loaded.size());
    g_loaded.push_back(o);
    if (o->slot >= g_loaded_pos.size()) g_loaded_pos.resize(size_t(o->slot) + 1, ~uint32_t(0));
    if (g_loaded_pos[o->slot] == ~uint32_t(0)) g_loaded_pos[o->slot] = idx;
}

void loaded_remove(const Object* o) {
    if (!o || g_loaded.empty()) return;
    uint32_t idx = ~uint32_t(0);
    if (o->slot < g_loaded_pos.size()) {
        const uint32_t pos = g_loaded_pos[o->slot];
        if (pos < g_loaded.size() && g_loaded[pos] == o) {
            idx = pos;
            g_loaded_pos[o->slot] = ~uint32_t(0);
        }
    }
    if (idx == ~uint32_t(0)) {
        auto lit = std::find(g_loaded.begin(), g_loaded.end(), o);
        if (lit == g_loaded.end()) return;
        idx = static_cast<uint32_t>(lit - g_loaded.begin());
    }
    Object* back = g_loaded.back();
    g_loaded.pop_back();
    if (idx < g_loaded.size()) {
        g_loaded[idx] = back;
        if (back && back->slot < g_loaded_pos.size() && g_loaded_pos[back->slot] == static_cast<uint32_t>(g_loaded.size()))
            g_loaded_pos[back->slot] = idx;
    }
}

void loaded_replace(const Object* old_obj, Object* new_obj) {
    if (!old_obj || !new_obj || g_loaded.empty()) return;
    uint32_t idx = ~uint32_t(0);
    if (old_obj->slot < g_loaded_pos.size()) {
        const uint32_t pos = g_loaded_pos[old_obj->slot];
        if (pos < g_loaded.size() && g_loaded[pos] == old_obj) {
            idx = pos;
            g_loaded_pos[old_obj->slot] = ~uint32_t(0);
        }
    }
    if (idx == ~uint32_t(0)) {
        auto lit = std::find(g_loaded.begin(), g_loaded.end(), old_obj);
        if (lit == g_loaded.end()) return;
        idx = static_cast<uint32_t>(lit - g_loaded.begin());
    }
    g_loaded[idx] = new_obj;
    if (new_obj->slot >= g_loaded_pos.size()) g_loaded_pos.resize(size_t(new_obj->slot) + 1, ~uint32_t(0));
    if (g_loaded_pos[new_obj->slot] == ~uint32_t(0)) g_loaded_pos[new_obj->slot] = idx;
}
int32_t g_next_persistent_id = 0;

struct PersistentIdKey {
    const ser::SerializedFile* file = nullptr;
    int64_t path_id = 0;
    bool operator==(const PersistentIdKey& o) const { return file == o.file && path_id == o.path_id; }
};
struct PersistentIdKeyHash {
    size_t operator()(const PersistentIdKey& k) const noexcept {
        uint64_t x = uint64_t(reinterpret_cast<uintptr_t>(k.file)) * 0x9e3779b97f4a7c15ull;
        x ^= uint64_t(k.path_id) * 0xbf58476d1ce4e5b9ull;
        x ^= x >> 30;
        return size_t(x);
    }
};
// PersistentManager-style stable ID map: remembers the positive instance_id of unloaded persistent assets keyed by
// (file, path_id) so reloading an asset from disk gives it its exact previous instance_id back.
std::unordered_map<PersistentIdKey, int32_t, PersistentIdKeyHash> g_retired_persistent_ids;

SceneLoadState* active_scene_scope(const ser::SerializedFile* f) {
    for (SceneLoadState* s = g_scene_load; s; s = s->prev)
        if (s->file == f) return s;
    return nullptr;
}

// The profile's counter for loads of a class (core/profile.h): "load <class>", self time less the
// loads its factory makes of other objects.
profile::Counter* load_counter(int32_t class_id) {
    static std::unordered_map<int32_t, profile::Counter*> counters;
    profile::Counter*& c = counters[class_id];
    if (!c) {
        const char* n = ser::unity::bound_class_name(class_id);
        c = profile::counter(("load " + (n ? std::string(n) : "class " + std::to_string(class_id))).c_str());
    }
    return c;
}

bool is_scene_file(const ser::SerializedFile* f) {
    const std::string& n = f->name();
    return n.size() > 5 && n.compare(0, 5, "level") == 0 && n.find('/') == std::string::npos &&
           n.find('.') == std::string::npos;
}

// Unity's managed class names for the native classes the data or the game can hold.
struct EngineClassSpec {
    const char* ns;
    const char* name;
};

EngineClassSpec engine_class_spec(int32_t id) {
    switch (id) {
        case 1: return {"UnityEngine", "GameObject"};
        case 2: return {"UnityEngine", "Component"};
        case 4: return {"UnityEngine", "Transform"};
        case 8: return {"UnityEngine", "Behaviour"};
        case 20: return {"UnityEngine", "Camera"};
        case 21: return {"UnityEngine", "Material"};
        case 23: return {"UnityEngine", "MeshRenderer"};
        case 1971053207: return {"UnityEngine.U2D", "SpriteShapeRenderer"};
        case 25: return {"UnityEngine", "Renderer"};
        case 27: return {"UnityEngine", "Texture"};
        case 28: return {"UnityEngine", "Texture2D"};
        case 33: return {"UnityEngine", "MeshFilter"};
        case 43: return {"UnityEngine", "Mesh"};
        case 47: return {"UnityEngine", "QualitySettings"};
        case 48: return {"UnityEngine", "Shader"};
        case 49: return {"UnityEngine", "TextAsset"};
        case 50: return {"UnityEngine", "Rigidbody2D"};
        case 53: return {"UnityEngine", "Collider2D"};
#ifdef RADICAL_PHYSICS3D
        case 54: return {"UnityEngine", "Rigidbody"};
#endif
        case 58: return {"UnityEngine", "CircleCollider2D"};
        case 60: return {"UnityEngine", "PolygonCollider2D"};
        case 61: return {"UnityEngine", "BoxCollider2D"};
        case 62: return {"UnityEngine", "PhysicsMaterial2D"};
        case 65: return {"UnityEngine", "BoxCollider"};
        case 66: return {"UnityEngine", "CompositeCollider2D"};
        case 68: return {"UnityEngine", "EdgeCollider2D"};
        case 70: return {"UnityEngine", "CapsuleCollider2D"};
        case 72: return {"UnityEngine", "ComputeShader"};
        case 74: return {"UnityEngine", "AnimationClip"};
#ifdef RADICAL_PHYSICS3D
        case 75: return {"UnityEngine", "ConstantForce"};
#endif
        case 81: return {"UnityEngine", "AudioListener"};
        case 82: return {"UnityEngine", "AudioSource"};
        case 83: return {"UnityEngine", "AudioClip"};
        case 84: return {"UnityEngine", "RenderTexture"};
        case 89: return {"UnityEngine", "Cubemap"};
        case 90: return {"UnityEngine", "Avatar"};
        case 319: return {"UnityEngine", "AvatarMask"};
        case 91: return {"UnityEngine", "RuntimeAnimatorController"};
        case 95: return {"UnityEngine", "Animator"};
        case 111: return {"UnityEngine", "Animation"};
        case 96: return {"UnityEngine", "TrailRenderer"};
        case 104: return {"UnityEngine", "RenderSettings"};
        case 108: return {"UnityEngine", "Light"};
        case 114: return {"UnityEngine", "MonoBehaviour"};
        case 115: return {"UnityEngine", "MonoScript"};
        case 117: return {"UnityEngine", "Texture3D"};
        case 120: return {"UnityEngine", "LineRenderer"};
        case 128: return {"UnityEngine", "Font"};
        case 137: return {"UnityEngine", "SkinnedMeshRenderer"};
        case 142: return {"UnityEngine", "AssetBundle"};
#ifdef RADICAL_PHYSICS3D
        case 64: return {"UnityEngine", "MeshCollider"};
        case 134: return {"UnityEngine", "PhysicsMaterial"};
        case 135: return {"UnityEngine", "SphereCollider"};
        case 136: return {"UnityEngine", "CapsuleCollider"};
        case 143: return {"UnityEngine", "CharacterController"};
        case 144: return {"UnityEngine", "CharacterJoint"};
#endif
        case 157: return {"UnityEngine", "LightmapSettings"};
        case 165: return {"UnityEngine", "AudioHighPassFilter"};
        case 169: return {"UnityEngine", "AudioLowPassFilter"};
        case 167: return {"UnityEngine", "AudioReverbZone"};
        case 170: return {"UnityEngine", "AudioDistortionFilter"};
        case 195: return {"UnityEngine.AI", "NavMeshAgent"};
        case 208: return {"UnityEngine.AI", "NavMeshObstacle"};
        case 198: return {"UnityEngine", "ParticleSystem"};
        case 199: return {"UnityEngine", "ParticleSystemRenderer"};
        case 210: return {"UnityEngine.Rendering", "SortingGroup"};
        case 212: return {"UnityEngine", "SpriteRenderer"};
        case 213: return {"UnityEngine", "Sprite"};
        case 221: return {"UnityEngine", "AnimatorOverrideController"};
        case 222: return {"UnityEngine", "CanvasRenderer"};
        case 223: return {"UnityEngine", "Canvas"};
        case 224: return {"UnityEngine", "RectTransform"};
        case 225: return {"UnityEngine", "CanvasGroup"};
        case 241: return {"UnityEngine.Audio", "AudioMixer"};
        case 243: return {"UnityEngine.Audio", "AudioMixerGroup"};
        case 245: return {"UnityEngine.Audio", "AudioMixerSnapshot"};
        case 231: return {"UnityEngine", "SpringJoint2D"};
        case 233: return {"UnityEngine", "HingeJoint2D"};
        case 251: return {"UnityEngine", "PlatformEffector2D"};
        case 254: return {"UnityEngine", "RelativeJoint2D"};
        case 257: return {"UnityEngine", "TargetJoint2D"};
        case 320: return {"UnityEngine.Playables", "PlayableDirector"};
        case 328: return {"UnityEngine.Video", "VideoPlayer"};
        case 329: return {"UnityEngine.Video", "VideoClip"};
        case 331: return {"UnityEngine", "SpriteMask"};
        case 156049354: return {"UnityEngine", "Grid"};
        case 483693784: return {"UnityEngine.Tilemaps", "TilemapRenderer"};
        case 1839735485: return {"UnityEngine.Tilemaps", "Tilemap"};
        default: return {nullptr, nullptr};
    }
}

// The managed class of a native class engine_class_spec doesn't list, by the name its type tree gives it (the root
// node's type), in the namespaces Unity puts engine classes in. Without it the placeholder's class is
// UnityEngine.Object, and GetComponent<T>() never finds the component the data holds.
Il2CppClass* engine_class_named(int32_t class_id, const char* name) {
    static platform::Mutex cache_mutex;
    static std::unordered_map<int32_t, Il2CppClass*> cache;
    {
        std::lock_guard<platform::Mutex> lock(cache_mutex);
        auto it = cache.find(class_id);
        if (it != cache.end()) return it->second;
    }
    static const char* const kNamespaces[] = {"UnityEngine",          "UnityEngine.Audio",      "UnityEngine.Video",
                                              "UnityEngine.Rendering", "UnityEngine.Playables",  "UnityEngine.Tilemaps",
                                              "UnityEngine.U2D",       "UnityEngine.Animations", "UnityEngine.AI"};
    Il2CppClass* k = nullptr;
    if (name && name[0])
        for (const char* ns : kNamespaces)
            if ((k = managed::find_class(ns, name))) break;
    std::lock_guard<platform::Mutex> lock(cache_mutex);
    return cache.emplace(class_id, k).first->second;
}

// The Behaviour header (m_GameObject, m_Enabled) of a placeholder's data.
struct PlaceholderBehaviourData {
    serialize::unity::PPtr game_object;
    bool enabled = true;
};
const ser::Field kPlaceholderBehaviourFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(PlaceholderBehaviourData, game_object)),
     &serialize::unity::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(PlaceholderBehaviourData, enabled))},
};
const ser::FieldTable kPlaceholderBehaviourTable = {"Behaviour", kPlaceholderBehaviourFields, 2};

Object* make_placeholder(ser::ObjectHandle h) {
    auto* p = new Placeholder();
    const int32_t cid = h.class_id();
    p->serialized_class_id = cid;
    const ser::TypeLayout& l = h.file->layout(*h.info);
    p->component = l.tree && l.tree->find_child(0, "m_GameObject") != ser::kNoNode;
    p->managed_class = engine_class(cid);
    if (p->managed_class == managed::classes.object && l.tree && !l.tree->nodes.empty())
        if (Il2CppClass* k = engine_class_named(cid, l.tree->type(0))) p->managed_class = k;
    if (p->component && l.tree->find_child(0, "m_Enabled") != ser::kNoNode) {
        PlaceholderBehaviourData d;
        p->enabled = db().load_into(h, kPlaceholderBehaviourTable, &d) ? int8_t(d.enabled) : int8_t(1);
    }
    return p;
}

void finish(ser::ObjectHandle h, Object* o, SceneLoadState* sc) {
    if (o->asset_finished) return;
    o->asset_finished = true;
    const bool scene = (sc != nullptr) || is_scene_file(h.file);
    o->from_scene_file = scene;
    o->persistent_asset = !scene;
    if (o->persistent_asset) notify_persistent_asset_changed(o);
    if (sc) {
        sc->origins[o] = h;
    } else {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        g_origin.insert_or_assign(o, h);
        o->has_asset_origin = true;
    }
    if (!sc || o->class_id == ClassID::TextAsset) loaded_add(o);
    int32_t persistent_id = 0;
    if (!scene && !g_retired_persistent_ids.empty()) {
        auto it = g_retired_persistent_ids.find({h.file, h.info->path_id});
        if (it != g_retired_persistent_ids.end()) {
            const int32_t saved = it->second;
            g_retired_persistent_ids.erase(it);
            if (saved > 0 && find_object(saved) == nullptr) persistent_id = saved;
        }
    }
    if (persistent_id == 0) {
        g_next_persistent_id += 2;
        persistent_id = g_next_persistent_id;
    }
    set_instance_id(o, persistent_id);
    // GameObject, MonoBehaviour and MonoScript factories already populated o->name before adopt(), and Unity
    // Components do not serialize m_Name (effective_name() delegates to their GameObject). Skip redundant
    // object_name() re-reads on every component / unnamed MonoBehaviour during scene loads.
    if (o->name.empty() && o->class_id != ClassID::MonoBehaviour && o->class_id != ClassID::GameObject &&
        o->class_id != ClassID::MonoScript && !o->is_component())
        o->name = db().object_name(h);
    if (!o->managed_class.load(std::memory_order_acquire)) {
        Il2CppClass* expected = nullptr;
        o->managed_class.compare_exchange_strong(expected, engine_class(class_id_of(o)), std::memory_order_acq_rel);
    }
}

// Script execution orders (script_execution_order). Unity's player writes a MonoScript's order from the Script
// Execution Order settings only (0 for a class that has none), and reads [DefaultExecutionOrder] from the class at
// run time: the settings' order wins when there is one (tests/conformance exec-order).
platform::Mutex g_exec_order_mutex;
std::unordered_map<Il2CppClass*, int32_t> g_exec_orders;  // per script class, once worked out
// The data's MonoScripts with an order of their own, by "<namespace>.<class>,<assembly without .dll>".
std::unordered_map<std::string, int32_t> g_data_exec_orders;
bool g_data_exec_orders_read = false;

std::string script_key(std::string_view name_space, std::string_view class_name, std::string_view assembly) {
    if (assembly.size() >= 4 && assembly.substr(assembly.size() - 4) == ".dll") assembly.remove_suffix(4);
    std::string key;
    key.reserve(name_space.size() + class_name.size() + assembly.size() + 2);
    key.append(name_space).append(".").append(class_name).append(",").append(assembly);
    return key;
}

int32_t merged_execution_order(int32_t data_order, Il2CppClass* klass) {
    if (!klass) return data_order;
    const int32_t order = data_order != 0 ? data_order : managed::default_execution_order(klass);
    std::lock_guard<platform::Mutex> lock(g_exec_order_mutex);
    g_exec_orders.emplace(klass, order);
    return order;
}

// The orders the data's MonoScripts give, read once: a player build keeps every MonoScript in
// globalgamemanagers.assets (MonoManager's list). Only the ones with an order are kept.
void read_data_exec_orders() {
    if (g_data_exec_orders_read) return;
    g_data_exec_orders_read = true;
    ser::SerializedFile* f = g_db ? g_db->file("globalgamemanagers.assets") : nullptr;
    if (!f) return;
    for (const ser::ObjectInfo& info : f->objects()) {
        ser::ObjectHandle h{f, &info};
        if (h.class_id() != ser::unity::MonoScript::kClassId) continue;
        ser::unity::MonoScript ms;
        if (!g_db->load(h, ms) || ms.execution_order == 0) continue;
        g_data_exec_orders[script_key(ms.name_space, ms.class_name, ms.assembly_name)] = ms.execution_order;
    }
}

// MonoScript: the managed class it names.
Object* load_mono_script(ser::ObjectHandle h) {
    ser::unity::MonoScript ms;
    if (!db().load(h, ms)) return nullptr;
    auto* s = new MonoScript();
    s->name = std::move(ms.name);
    s->class_name = std::move(ms.class_name);
    s->name_space = std::move(ms.name_space);
    s->assembly_name = std::move(ms.assembly_name);
    std::string image = s->assembly_name;
    if (image.size() < 4 || image.compare(image.size() - 4, 4, ".dll") != 0) image += ".dll";
    s->script_class = managed::find_class(image.c_str(), s->name_space.c_str(), s->class_name.c_str());
    // Engine scripts name "UnityEngine"; in a player they live in a module (UnityEngine.IMGUIModule).
    if (!s->script_class) s->script_class = managed::find_class(s->name_space.c_str(), s->class_name.c_str());
    if (!s->script_class)
        RWARN("assets", "MonoScript %s: class %s.%s (%s) is not in this build", s->name.c_str(), s->name_space.c_str(),
              s->class_name.c_str(), s->assembly_name.c_str());
    s->execution_order = merged_execution_order(ms.execution_order, s->script_class);
    return s;
}

const bool g_registered = (register_factory(ClassID::MonoScript, load_mono_script), true);

}  // namespace

Factory register_factory(ClassID id, Factory f) {
    auto& fs = registry().factories;
    auto it = fs.find(int32_t(id));
    Factory prev = it != fs.end() ? it->second : nullptr;
    if (f && prev && prev != f)
        RWARN("assets", "factory for class %d registered twice; the later one wins", int32_t(id));
    if (f) fs[int32_t(id)] = f;
    else if (it != fs.end()) fs.erase(it);
    return prev;
}

bool open(const std::string& data_dir, const std::string& schema_dir) {
    if (g_open) return true;
    g_db = std::make_unique<ser::AssetDatabase>(ser::default_file_system(), data_dir, schema_dir);
    // RADICAL_DATA_OVERLAY: files that stand in for the data's own (AssetDatabase::set_overlay_dir), so a PC run can
    // load a port's processed copies of a few files (level files without dead subtrees) beside the installed game.
    if (const char* overlay = std::getenv("RADICAL_DATA_OVERLAY"); overlay && *overlay) {
        g_db->set_overlay_dir(overlay);
        RLOG("assets", "data overlay %s", overlay);
    }
    ser::SerializedFile* ggm = g_db->file("globalgamemanagers");
    g_open = ggm != nullptr;
    if (!g_open) {
        RERROR("assets", "cannot read globalgamemanagers in %s (schemas %s)", data_dir.c_str(), schema_dir.c_str());
        return false;
    }
    // Scene (level*) and sharedassets* files open lazily on first load_scene / external PPtr dereference
    // so unopened scenes do not pin their object tables and type arrays in the C heap at start-up.
    RLOG("assets", "data %s: opened globalgamemanagers (%zu objects; lazy file open; schemas %s)", data_dir.c_str(),
         ggm->objects().size(), schema_dir.c_str());
    return true;
}

bool is_open() { return g_open; }

ser::AssetDatabase& db() {
    if (!g_db) {
        RERROR("assets", "asset database used before open()");
        g_db = std::make_unique<ser::AssetDatabase>(ser::default_file_system(), std::string(), std::string());
    }
    return *g_db;
}

struct SceneLoadScope::Impl {
    SceneLoadState state;
    StringPoolScope string_pool;
};

SceneLoadScope::SceneLoadScope(const ser::SerializedFile* scene_file) : impl_(new Impl()) {
    impl_->state.file = scene_file;
    impl_->state.prev = g_scene_load;
    g_scene_load = &impl_->state;
}

SceneLoadScope::~SceneLoadScope() {
    if (impl_) {
        g_scene_load = impl_->state.prev;
        delete impl_;
    }
}

void adopt(ser::ObjectHandle h, Object* o) {
    if (!h || !o) return;
    if (SceneLoadState* sc = g_scene_load ? active_scene_scope(h.file) : nullptr) {
        sc->entries[h.info->path_id].object = o;
        finish(h, o, sc);
        return;
    }
    g_cache.upsert(h.file, h.info->path_id) = o;
    finish(h, o, nullptr);
}

bool is_loaded(ser::ObjectHandle h) {
    if (!h) return false;
    if (SceneLoadState* sc = g_scene_load ? active_scene_scope(h.file) : nullptr) {
        auto it = sc->entries.find(h.info->path_id);
        return it != sc->entries.end() && it->second.object != nullptr;
    }
    Object** existing = g_cache.find(h.file, h.info->path_id);
    return existing && *existing != nullptr && *existing != kLoadingSentinel();
}

Object* find_loaded(ser::SerializedFile* from, int32_t file_id, int64_t path_id) {
    if (!from || path_id == 0 || !g_open || !g_db) return nullptr;
    ser::SerializedFile* target = g_db->external_if_open(from, file_id);
    if (!target) return nullptr;
    if (SceneLoadState* sc = g_scene_load ? active_scene_scope(target) : nullptr) {
        auto it = sc->entries.find(path_id);
        return it != sc->entries.end() ? it->second.object : nullptr;
    }
    Object** existing = g_cache.find(target, path_id);
    return (existing && *existing != kLoadingSentinel()) ? *existing : nullptr;
}

void touch_loaded(Object* o) {
    if (o && o->preload_pinned) first_use::note_used(o);
}

Object* load(ser::ObjectHandle h) {
    if (!h) return nullptr;
    if (!managed::classes.object && il2cpp::il2cpp_domain_get) {
        // Script and engine classes come from the managed runtime. (Without one at all, as in
        // the Vita's engine-only probes, objects load without managed classes.)
        RERROR("assets", "load() before the managed runtime is up (%s path id %lld)", h.file->name().c_str(),
               (long long)h.info->path_id);
        return nullptr;
    }
    SceneLoadState* sc = g_scene_load ? active_scene_scope(h.file) : nullptr;
    const int32_t cid = h.class_id();
    if (sc) {
        auto it = sc->entries.find(h.info->path_id);
        if (it != sc->entries.end()) {
            if (it->second.object) return it->second.object;
            if (it->second.loading) {
                RWARN("assets", "%s path id %lld (class %d) reached again while loading; factory should adopt() early",
                      h.file->name().c_str(), (long long)h.info->path_id, cid);
                return nullptr;
            }
        }
        sc->entries[h.info->path_id].loading = true;
    } else {
        if (Object** existing = g_cache.find(h.file, h.info->path_id)) {
            if (*existing == kLoadingSentinel()) {
                RWARN("assets", "%s path id %lld (class %d) reached again while loading; factory should adopt() early",
                      h.file->name().c_str(), (long long)h.info->path_id, cid);
                return nullptr;
            }
            if (*existing) {
                if ((*existing)->preload_pinned) first_use::note_used(*existing);
                return *existing;
            }
        }
        g_cache.upsert(h.file, h.info->path_id) = kLoadingSentinel();
    }
    Object* o = nullptr;
    first_use::LoadScope traced(h);
    frame_counts::add(frame_counts::ObjectsLoaded);
    auto f = registry().factories.find(cid);
    if (f != registry().factories.end()) {
        profile::Scope timed(profile::enabled() ? load_counter(cid) : nullptr);
        o = f->second(h);
        if (!o)
            RWARN("assets", "%s path id %lld: factory for class %d failed; using a placeholder", h.file->name().c_str(),
                  (long long)h.info->path_id, cid);
    }
    if (!o) o = make_placeholder(h);
    if (sc) {
        Entry& e = sc->entries[h.info->path_id];
        e.loading = false;
        if (e.object && e.object != o) {
            RWARN("assets", "%s path id %lld: factory adopted one object and returned another", h.file->name().c_str(),
                  (long long)h.info->path_id);
            return e.object;
        }
        e.object = o;
    } else {
        Object*& slot = g_cache.upsert(h.file, h.info->path_id);
        if (slot && slot != kLoadingSentinel() && slot != o) {
            RWARN("assets", "%s path id %lld: factory adopted one object and returned another", h.file->name().c_str(),
                  (long long)h.info->path_id);
            return slot;
        }
        slot = o;
    }
    finish(h, o, sc);
    traced.done(o);
    return o;
}

Object* load(ser::SerializedFile* from, const ser::unity::PPtr& p) {
    if (p.null()) return nullptr;
    ser::ObjectHandle h = db().resolve(from, p);
    if (!h) {
        RWARN("assets", "%s: PPtr (file %d, path id %lld) does not resolve", from ? from->name().c_str() : "?", p.file_id,
              (long long)p.path_id);
        return nullptr;
    }
    return load(h);
}

Il2CppObject* managed(Object* o) {
    if (!o) return nullptr;
    if (Il2CppObject* bound = managed::bound_wrapper(o)) return bound;
    if (!o->managed_class.load(std::memory_order_acquire)) {
        Il2CppClass* expected = nullptr;
        o->managed_class.compare_exchange_strong(expected, engine_class(class_id_of(o)), std::memory_order_acq_rel);
    }
    return managed::wrapper_of(o);
}

ser::ObjectHandle handle_of(const Object* o) {
    if (!o) return {};
    if (o->has_asset_origin) {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        if (ser::ObjectHandle h = g_origin.find(o)) return h;
    }
    for (SceneLoadState* s = g_scene_load; s; s = s->prev) {
        auto it = s->origins.find(o);
        if (it != s->origins.end()) return it->second;
    }
    return {};
}

bool has_handle(const Object* o) {
    if (!o) return false;
    if (o->has_asset_origin) return true;
    for (SceneLoadState* s = g_scene_load; s; s = s->prev) {
        if (s->origins.find(o) != s->origins.end()) return true;
    }
    return false;
}

void forget_object(const Object* o) {
    if (!o) return;
    ser::ObjectHandle h;
    bool in_global = false;
    if (o->has_asset_origin) {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        in_global = g_origin.erase(o, h);
        const_cast<Object*>(o)->has_asset_origin = false;
    }
    if (in_global && h) {
        if (o->persistent_asset && o->instance_id > 0)
            g_retired_persistent_ids[{h.file, h.info->path_id}] = o->instance_id;
        g_cache.erase_if_matches(h.file, h.info->path_id, o);
    }
    for (SceneLoadState* s = g_scene_load; s; s = s->prev) {
        auto oit = s->origins.find(o);
        if (oit != s->origins.end()) {
            const ser::ObjectHandle sh = oit->second;
            s->origins.erase(oit);
            if (sh) {
                auto sit = s->entries.find(sh.info->path_id);
                if (sit != s->entries.end() && sit->second.object == o) s->entries.erase(sit);
            }
        }
    }
    if (in_global || o->class_id == ClassID::TextAsset) loaded_remove(o);
    forget_scene_metadata(o);
}

void forget_objects_batch(const std::vector<Object*>& objs) {
    if (objs.empty()) return;
    struct GlobalErased {
        const Object* obj;
        ser::ObjectHandle handle;
    };
    std::vector<GlobalErased> erased_global;
    erased_global.reserve(objs.size());
    std::vector<const Object*> drop_list;
    drop_list.reserve(objs.size());

    {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        for (Object* o : objs) {
            if (!o) continue;
            bool in_global = false;
            if (o->has_asset_origin) {
                ser::ObjectHandle h;
                in_global = g_origin.erase(o, h);
                o->has_asset_origin = false;
                if (in_global && h) erased_global.push_back({o, h});
            }
            if (in_global || o->class_id == ClassID::TextAsset) {
                drop_list.push_back(o);
            }
        }
    }

    for (const GlobalErased& e : erased_global) {
        if (e.obj->persistent_asset && e.obj->instance_id > 0)
            g_retired_persistent_ids[{e.handle.file, e.handle.info->path_id}] = e.obj->instance_id;
        g_cache.erase_if_matches(e.handle.file, e.handle.info->path_id, e.obj);
    }
    if (g_scene_load) {
        for (const Object* o : objs) {
            if (!o) continue;
            for (SceneLoadState* s = g_scene_load; s; s = s->prev) {
                auto oit = s->origins.find(o);
                if (oit != s->origins.end()) {
                    const ser::ObjectHandle sh = oit->second;
                    s->origins.erase(oit);
                    if (sh) {
                        auto sit = s->entries.find(sh.info->path_id);
                        if (sit != s->entries.end() && sit->second.object == o) s->entries.erase(sit);
                    }
                }
            }
        }
    }
    for (const Object* o : objs) {
        if (o) forget_scene_metadata(o);
    }
    if (!drop_list.empty()) {
        for (const Object* o : drop_list) loaded_remove(o);
    }
}

void purge_closed_files(const std::vector<ser::SerializedFile*>& files) {
    if (files.empty()) return;
    std::unordered_set<const ser::SerializedFile*> dead(files.begin(), files.end());
    render::purge_shader_warmup_files(dead);
    std::vector<const Object*> orphaned;
    {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        g_origin.erase_by_files(dead, orphaned);
        for (const Object* o : orphaned) const_cast<Object*>(o)->has_asset_origin = false;
    }
    g_cache.erase_by_files(dead);
    for (const Object* o : orphaned) {
        loaded_remove(o);
        forget_scene_metadata(o);
    }
    for (auto it = g_retired_persistent_ids.begin(); it != g_retired_persistent_ids.end();) {
        if (dead.count(it->first.file)) it = g_retired_persistent_ids.erase(it);
        else ++it;
    }
}

void replace_object(const Object* old_obj, Object* new_obj) {
    if (!old_obj || !new_obj || old_obj == new_obj) return;
    new_obj->persistent_asset = old_obj->persistent_asset;
    if (new_obj->persistent_asset) notify_persistent_asset_changed(new_obj);
    new_obj->from_scene_file = old_obj->from_scene_file;
    new_obj->asset_finished = old_obj->asset_finished;
    ser::ObjectHandle h;
    bool in_global = false;
    if (old_obj->has_asset_origin) {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        if (g_origin.erase(old_obj, h)) {
            const_cast<Object*>(old_obj)->has_asset_origin = false;
            g_origin.insert_or_assign(new_obj, h);
            new_obj->has_asset_origin = true;
            in_global = true;
        }
    }
    if (in_global && h) {
        if (Object** slot = g_cache.find(h.file, h.info->path_id); slot && *slot == old_obj) *slot = new_obj;
    }
    for (SceneLoadState* s = g_scene_load; s; s = s->prev) {
        auto oit = s->origins.find(old_obj);
        if (oit != s->origins.end()) {
            const ser::ObjectHandle sh = oit->second;
            s->origins.erase(oit);
            s->origins[new_obj] = sh;
            if (sh) {
                auto sit = s->entries.find(sh.info->path_id);
                if (sit != s->entries.end() && sit->second.object == old_obj) sit->second.object = new_obj;
            }
        }
    }
    if (in_global || old_obj->class_id == ClassID::TextAsset) loaded_replace(old_obj, new_obj);
}

const std::vector<Object*>& loaded() { return g_loaded; }

namespace {
platform::Mutex& engine_class_cache_mutex() {
    static platform::Mutex m;
    return m;
}
std::unordered_map<int32_t, Il2CppClass*>& engine_class_cache() {
    static std::unordered_map<int32_t, Il2CppClass*> cache;
    return cache;
}
}  // namespace

void reset_engine_class_cache_for_test() {
    std::lock_guard<platform::Mutex> lock(engine_class_cache_mutex());
    engine_class_cache().clear();
}

Il2CppClass* engine_class(int32_t class_id) {
    {
        std::lock_guard<platform::Mutex> lock(engine_class_cache_mutex());
        auto& cache = engine_class_cache();
        auto it = cache.find(class_id);
        if (it != cache.end()) return it->second;
    }
    Il2CppClass* k = nullptr;
    if (EngineClassSpec spec = engine_class_spec(class_id); spec.name) k = managed::find_class(spec.ns, spec.name);
    // Unity 2020 named class ID 134 PhysicMaterial; Unity 6 renamed it PhysicsMaterial.
    if (!k && class_id == 134) k = managed::find_class("UnityEngine", "PhysicMaterial");
    if (!k) k = managed::classes.object;
    {
        std::lock_guard<platform::Mutex> lock(engine_class_cache_mutex());
        auto [it, inserted] = engine_class_cache().emplace(class_id, k);
        return it->second;
    }
}

int32_t class_id_of(const Object* o) {
    if (o->class_id == ClassID::Placeholder) return static_cast<const Placeholder*>(o)->serialized_class_id;
    return int32_t(o->class_id);
}

Il2CppClass* managed_class_of(ser::ObjectHandle h) {
    if (!h) return nullptr;
    const int32_t cid = h.class_id();
    if (cid == ser::unity::MonoBehaviour::kClassId) {
        if (Object** cached = g_cache.find(h.file, h.info->path_id);
            cached && *cached && *cached != kLoadingSentinel()) {
            if (Il2CppClass* k = (*cached)->managed_class.load(std::memory_order_acquire)) return k;
        }
        ser::unity::MonoBehaviour mb;
        if (!db().load(h, mb, false)) return nullptr;
        auto* script = fast_object_cast<MonoScript>(load(h.file, mb.script));
        return script ? script->script_class : nullptr;
    }
    return engine_class(cid);
}

int32_t script_execution_order(Il2CppClass* klass) {
    if (!klass) return 0;
    int32_t data_order = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_exec_order_mutex);
        auto it = g_exec_orders.find(klass);
        if (it != g_exec_orders.end()) return it->second;
        read_data_exec_orders();
        const char* image = il2cpp::il2cpp_image_get_name ? il2cpp::il2cpp_image_get_name(il2cpp::il2cpp_class_get_image(klass))
                                                         : nullptr;
        auto d = g_data_exec_orders.find(script_key(il2cpp::il2cpp_class_get_namespace(klass),
                                                    il2cpp::il2cpp_class_get_name(klass), image ? image : ""));
        if (d != g_data_exec_orders.end()) data_order = d->second;
    }
    return merged_execution_order(data_order, klass);
}

TableMemoryStats table_memory_stats() {
    TableMemoryStats m;
    m.cache = g_cache.memory_bytes();
    {
        std::lock_guard<platform::Mutex> lock(g_origin_mutex);
        m.origin = g_origin.memory_bytes();
    }
    m.loaded.add(g_loaded.capacity() * sizeof(Object*));
    scene_metadata_memory(m.field_results, m.exec_order, m.field_result_count);
    return m;
}

}  // namespace radical::assets

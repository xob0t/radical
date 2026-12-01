#include "assets/assets.h"

#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "assets/asset_objects.h"
#include "core/log.h"
#include "core/profile.h"
#include "scripting/managed.h"
#include "serialize/classes.h"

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

using Key = std::pair<const void*, int64_t>;
struct Entry {
    Object* object = nullptr;
    bool loading = false;
};
std::map<Key, Entry> g_cache;
std::mutex g_origin_mutex;
std::unordered_map<const Object*, ser::ObjectHandle> g_origin;
std::vector<Object*> g_loaded;
int32_t g_next_persistent_id = 0;

Key key_of(ser::ObjectHandle h) { return {h.file, h.info->path_id}; }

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
const char* engine_class_name(int32_t id) {
    switch (id) {
        case 1: return "GameObject";
        case 2: return "Component";
        case 4: return "Transform";
        case 8: return "Behaviour";
        case 20: return "Camera";
        case 21: return "Material";
        case 23: return "MeshRenderer";
        case 25: return "Renderer";
        case 27: return "Texture";
        case 28: return "Texture2D";
        case 33: return "MeshFilter";
        case 43: return "Mesh";
        case 47: return "QualitySettings";
        case 48: return "Shader";
        case 49: return "TextAsset";
        case 72: return "ComputeShader";
        case 74: return "AnimationClip";
        case 81: return "AudioListener";
        case 82: return "AudioSource";
        case 83: return "AudioClip";
        case 84: return "RenderTexture";
        case 89: return "Cubemap";
        case 104: return "RenderSettings";
        case 114: return "MonoBehaviour";
        case 115: return "MonoScript";
        case 117: return "Texture3D";
        case 128: return "Font";
        case 157: return "LightmapSettings";
        case 212: return "SpriteRenderer";
        case 213: return "Sprite";
        default: return nullptr;
    }
}

Object* make_placeholder(ser::ObjectHandle h) {
    auto* p = new Placeholder();
    p->serialized_class_id = h.info->class_id;
    const ser::TypeLayout& l = h.file->layout(*h.info);
    p->component = l.tree && l.tree->find_child(0, "m_GameObject") != ser::kNoNode;
    p->managed_class = engine_class(h.info->class_id);
    return p;
}

void finish(ser::ObjectHandle h, Object* o) {
    {
        std::lock_guard<std::mutex> lock(g_origin_mutex);
        if (g_origin.count(o)) return;
        g_origin[o] = h;
    }
    g_loaded.push_back(o);
    g_next_persistent_id += 2;
    set_instance_id(o, g_next_persistent_id);
    if (o->name.empty()) o->name = db().object_name(h);
    if (!o->managed_class.load(std::memory_order_acquire)) {
        Il2CppClass* expected = nullptr;
        o->managed_class.compare_exchange_strong(expected, engine_class(class_id_of(o)), std::memory_order_acq_rel);
    }
}

// MonoScript: the managed class it names.
Object* load_mono_script(ser::ObjectHandle h) {
    const ser::unity::MonoScript* ms = db().get<ser::unity::MonoScript>(h);
    if (!ms) return nullptr;
    auto* s = new MonoScript();
    s->name = ms->name;
    s->class_name = ms->class_name;
    s->name_space = ms->name_space;
    s->assembly_name = ms->assembly_name;
    s->execution_order = ms->execution_order;
    std::string image = ms->assembly_name;
    if (image.size() < 4 || image.compare(image.size() - 4, 4, ".dll") != 0) image += ".dll";
    s->script_class = managed::find_class(image.c_str(), ms->name_space.c_str(), ms->class_name.c_str());
    // Engine scripts name "UnityEngine"; in a player they live in a module (UnityEngine.IMGUIModule).
    if (!s->script_class) s->script_class = managed::find_class(ms->name_space.c_str(), ms->class_name.c_str());
    if (!s->script_class)
        RWARN("assets", "MonoScript %s: class %s.%s (%s) is not in this build", ms->name.c_str(), ms->name_space.c_str(),
              ms->class_name.c_str(), ms->assembly_name.c_str());
    return s;
}

const bool g_registered = (register_factory(ClassID::MonoScript, load_mono_script), true);

}  // namespace

void register_factory(ClassID id, Factory f) {
    auto& fs = registry().factories;
    if (fs.count(int32_t(id)) && fs[int32_t(id)] != f)
        RWARN("assets", "factory for class %d registered twice; the later one wins", int32_t(id));
    fs[int32_t(id)] = f;
}

bool open(const std::string& data_dir, const std::string& schema_dir) {
    if (g_open) return true;
    g_db = std::make_unique<ser::AssetDatabase>(ser::default_file_system(), data_dir, schema_dir);
    size_t n = g_db->discover();
    size_t objects = 0;
    for (ser::SerializedFile* f : g_db->files()) objects += f->objects().size();
    g_open = g_db->file("globalgamemanagers") != nullptr;
    if (!g_open) {
        RERROR("assets", "cannot read globalgamemanagers in %s (schemas %s)", data_dir.c_str(), schema_dir.c_str());
        return false;
    }
    RLOG("assets", "data %s: %zu files, %zu objects (schemas %s)", data_dir.c_str(), n, objects, schema_dir.c_str());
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

void adopt(ser::ObjectHandle h, Object* o) {
    if (!h || !o) return;
    Entry& e = g_cache[key_of(h)];
    e.object = o;
    finish(h, o);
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
    Key k = key_of(h);
    auto it = g_cache.find(k);
    if (it != g_cache.end()) {
        if (it->second.object) return it->second.object;
        if (it->second.loading) {
            RWARN("assets", "%s path id %lld (class %d) reached again while loading; factory should adopt() early",
                  h.file->name().c_str(), (long long)h.info->path_id, h.info->class_id);
            return nullptr;
        }
    }
    g_cache[k].loading = true;
    Object* o = nullptr;
    auto f = registry().factories.find(h.info->class_id);
    if (f != registry().factories.end()) {
        profile::Scope timed(profile::enabled() ? load_counter(h.info->class_id) : nullptr);
        o = f->second(h);
        if (!o)
            RWARN("assets", "%s path id %lld: factory for class %d failed; using a placeholder", h.file->name().c_str(),
                  (long long)h.info->path_id, h.info->class_id);
    }
    if (!o) o = make_placeholder(h);
    Entry& e = g_cache[k];
    e.loading = false;
    if (e.object && e.object != o) {
        RWARN("assets", "%s path id %lld: factory adopted one object and returned another", h.file->name().c_str(),
              (long long)h.info->path_id);
        return e.object;
    }
    e.object = o;
    finish(h, o);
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
    std::lock_guard<std::mutex> lock(g_origin_mutex);
    auto it = g_origin.find(o);
    return it == g_origin.end() ? ser::ObjectHandle{} : it->second;
}

bool from_scene(const Object* o) {
    ser::ObjectHandle h = handle_of(o);
    return h && is_scene_file(h.file);
}

const std::vector<Object*>& loaded() { return g_loaded; }

Il2CppClass* engine_class(int32_t class_id) {
    static std::mutex cache_mutex;
    static std::unordered_map<int32_t, Il2CppClass*> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto it = cache.find(class_id);
        if (it != cache.end()) return it->second;
    }
    Il2CppClass* k = nullptr;
    if (const char* name = engine_class_name(class_id)) k = managed::find_class("UnityEngine", name);
    if (!k) k = managed::classes.object;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        auto [it, inserted] = cache.emplace(class_id, k);
        return it->second;
    }
}

int32_t class_id_of(const Object* o) {
    if (o->class_id == ClassID::Placeholder) return static_cast<const Placeholder*>(o)->serialized_class_id;
    return int32_t(o->class_id);
}

Il2CppClass* managed_class_of(ser::ObjectHandle h) {
    if (!h) return nullptr;
    if (h.info->class_id == ser::unity::MonoBehaviour::kClassId) {
        const ser::unity::MonoBehaviour* mb = db().get<ser::unity::MonoBehaviour>(h);
        if (!mb) return nullptr;
        auto* script = dynamic_cast<MonoScript*>(load(h.file, mb->script));
        return script ? script->script_class : nullptr;
    }
    return engine_class(h.info->class_id);
}

}  // namespace radical::assets

#include "assets/scene.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>

#include "assets/asset_objects.h"
#include "assets/assets.h"
#include "assets/managed_fields.h"
#include "assets/settings.h"
#include "core/log.h"
#include "player/report.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::assets {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;

std::unordered_map<const MonoBehaviour*, int32_t> g_execution_order;
std::unordered_map<const Object*, FieldReadResult> g_field_results;

// The Behaviour header every enabled-able component starts with.
struct BehaviourData {
    u::PPtr game_object;
    bool enabled = true;
};
const ser::Field kBehaviourFields[] = {
    {"m_GameObject", ser::FieldKind::Struct, static_cast<uint32_t>(offsetof(BehaviourData, game_object)),
     &u::PPtr::kFields},
    {"m_Enabled", ser::FieldKind::Bool, static_cast<uint32_t>(offsetof(BehaviourData, enabled))},
};
const ser::FieldTable kBehaviourTable = {"Behaviour", kBehaviourFields, 2};

// A component's GameObject attaches it (in m_Component order); loading it is enough.
void attach(ser::ObjectHandle h, const u::PPtr& game_object) {
    if (!game_object.null()) load(h.file, game_object);
}

Object* load_game_object(ser::ObjectHandle h) {
    const u::GameObject* d = db().get<u::GameObject>(h);
    if (!d) return nullptr;
    auto* go = new GameObject();
    go->name = d->name;
    go->layer = int32_t(d->layer);
    go->active = d->active;
    go->tag = tag_name(d->tag);
    go->managed_class = managed::classes.game_object;
    adopt(h, go);
    for (const u::PPtr& p : d->components) {
        Object* o = load(h.file, p);
        auto* c = dynamic_cast<Component*>(o);
        if (!c || !o->is_component()) {
            RWARN("scene", "GameObject '%s': component (%d, %lld) is not a component", go->name.c_str(), p.file_id,
                  (long long)p.path_id);
            continue;
        }
        go->add_component(c);
    }
    if (go->components.empty() || go->components[0]->class_id != ClassID::Transform)
        RWARN("scene", "GameObject '%s': first component is not a Transform", go->name.c_str());
    return go;
}

Object* load_transform(ser::ObjectHandle h) {
    const u::Transform* d = db().get<u::Transform>(h);
    if (!d) return nullptr;
    auto* t = new Transform();
    t->managed_class = managed::classes.transform;
    t->local_position = {d->local_position.x, d->local_position.y, d->local_position.z};
    t->local_rotation = {d->local_rotation.x, d->local_rotation.y, d->local_rotation.z, d->local_rotation.w};
    t->local_scale = {d->local_scale.x, d->local_scale.y, d->local_scale.z};
    adopt(h, t);
    t->parent = dynamic_cast<Transform*>(load(h.file, d->father));
    for (const u::PPtr& p : d->children)
        if (auto* c = dynamic_cast<Transform*>(load(h.file, p))) t->children.push_back(c);
    attach(h, d->game_object);
    return t;
}

Object* load_camera(ser::ObjectHandle h) {
    const u::Camera* d = db().get<u::Camera>(h);
    if (!d) return nullptr;
    auto* c = new Camera();
    c->managed_class = managed::classes.camera;
    c->enabled = d->enabled;
    c->clear_flags = int32_t(d->clear_flags);
    c->background = {d->background_color.r, d->background_color.g, d->background_color.b, d->background_color.a};
    c->rect = {d->viewport_rect.x, d->viewport_rect.y, d->viewport_rect.width, d->viewport_rect.height};
    c->near_clip = d->near_clip;
    c->far_clip = d->far_clip;
    c->orthographic = d->orthographic;
    c->orthographic_size = d->orthographic_size;
    c->depth = d->depth;
    c->culling_mask = d->culling_mask;
    adopt(h, c);
    c->target_texture = load(h.file, d->target_texture);
    attach(h, d->game_object);
    return c;
}

Object* load_audio_listener(ser::ObjectHandle h) {
    BehaviourData d;
    if (!db().load_into(h, kBehaviourTable, &d)) return nullptr;
    auto* b = new Behaviour(ClassID::AudioListener);
    b->managed_class = managed::classes.audio_listener ? managed::classes.audio_listener : engine_class(81);
    b->enabled = d.enabled;
    adopt(h, b);
    attach(h, d.game_object);
    return b;
}

Object* load_mono_behaviour(ser::ObjectHandle h) {
    const u::MonoBehaviour* d = db().get<u::MonoBehaviour>(h);
    if (!d) return nullptr;
    auto* script = dynamic_cast<MonoScript*>(load(h.file, d->script));
    if (!script || !script->script_class) {
        // Unity keeps a behaviour whose script is missing, without an instance.
        RWARN("scene", "%s path id %lld: MonoBehaviour with a missing script (%s)", h.file->name().c_str(),
              (long long)h.info->path_id, script ? script->name.c_str() : "no MonoScript");
        auto* p = new Placeholder();
        p->serialized_class_id = h.info->class_id;
        p->component = !d->game_object.null();
        p->managed_class = managed::classes.mono_behaviour;
        p->name = d->name;
        adopt(h, p);
        attach(h, d->game_object);
        return p;
    }
    Il2CppClass* klass = script->script_class;
    std::string cname = managed::class_full_name(klass);
    if (!managed::is_subclass(klass, managed::classes.mono_behaviour))
        RLOG("scene", "%s path id %lld: %s is not a MonoBehaviour (a ScriptableObject asset); no messages are sent to it",
             h.file->name().c_str(), (long long)h.info->path_id, cname.c_str());
    auto* mb = new MonoBehaviour();
    mb->enabled = d->enabled;
    mb->name = d->name;
    adopt(h, mb);
    g_execution_order[mb] = script->execution_order;

    // Unity constructs script instances (field initialisers run), then reads the fields over them.
    Il2CppObject* obj = il2cpp::il2cpp_object_new(klass);
    managed::bind_wrapper(mb, obj);
    if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(klass, ".ctor", 0)) {
        std::string what = cname + "..ctor";
        std::string phase_before = icalls::current_phase();
        icalls::set_phase(what);
        report::note_message_begin(what);
        bool ok = managed::invoke(ctor, obj, nullptr, what.c_str());
        report::note_message(what, ok);
        icalls::set_phase(phase_before);
    }
    std::string what = cname + " (" + h.file->name() + " path id " + std::to_string(h.info->path_id) + ")";
    FieldReadResult fr = read_managed_fields(obj, klass, d->raw.data(), d->raw.size(), h.file, what);
    RLOG("fields", "%s: %zu of %zu bytes, %zu fields%s%s", what.c_str(), fr.consumed, d->raw.size(), fr.fields,
         fr.summary.empty() ? "" : ": ", fr.summary.c_str());
    g_field_results[mb] = fr;
    attach(h, d->game_object);
    return mb;
}

const bool g_registered = (register_factory(ClassID::GameObject, load_game_object),
                           register_factory(ClassID::Transform, load_transform),
                           register_factory(ClassID::Camera, load_camera),
                           register_factory(ClassID::AudioListener, load_audio_listener),
                           register_factory(ClassID::MonoBehaviour, load_mono_behaviour), true);

}  // namespace

bool load_scene(int index, LoadedScene& out) {
    out = LoadedScene();
    out.file = "level" + std::to_string(index);
    const Settings& s = settings();
    if (index >= 0 && size_t(index) < s.scenes.size()) out.path = s.scenes[size_t(index)];
    ser::SerializedFile* f = db().file(out.file);
    if (!f) {
        RERROR("scene", "%s not found", out.file.c_str());
        return false;
    }
    // Every object of the file, in file order: Unity creates the whole scene before any message.
    for (const ser::ObjectInfo& o : f->objects()) {
        Object* obj = load(ser::ObjectHandle{f, &o});
        if (auto* go = dynamic_cast<GameObject*>(obj)) out.game_objects.push_back(go);
    }
    for (const ser::ObjectInfo& o : f->objects()) {
        if (o.class_id != u::MonoBehaviour::kClassId) continue;
        if (auto* mb = dynamic_cast<MonoBehaviour*>(load(ser::ObjectHandle{f, &o})))
            if (mb->game_object) out.scripts.push_back(mb);
    }
    std::stable_sort(out.scripts.begin(), out.scripts.end(),
                     [](const MonoBehaviour* a, const MonoBehaviour* b) { return execution_order(a) < execution_order(b); });
    RLOG("scene", "%s (%s): %zu objects, %zu GameObjects, %zu scripts", out.file.c_str(), out.path.c_str(),
         f->objects().size(), out.game_objects.size(), out.scripts.size());
    for (GameObject* go : out.game_objects) {
        std::string comps;
        for (Component* c : go->components)
            comps += std::string(comps.empty() ? "" : ", ") +
                     (c->managed_class ? managed::class_full_name(c->managed_class) : class_id_name(c->class_id));
        Transform* t = go->transform();
        RLOG("scene", "  '%s' id %d %s layer %d tag %s pos (%g, %g, %g)%s: %s", go->name.c_str(), go->instance_id,
             go->active ? "active" : "inactive", go->layer, go->tag.c_str(), t ? t->local_position.x : 0.0f,
             t ? t->local_position.y : 0.0f, t ? t->local_position.z : 0.0f,
             t && t->parent ? (" parent '" + t->parent->game_object->name + "'").c_str() : "", comps.c_str());
    }
    return true;
}

const FieldReadResult* field_result(const Object* mb) {
    auto it = g_field_results.find(mb);
    return it == g_field_results.end() ? nullptr : &it->second;
}

int32_t execution_order(const MonoBehaviour* mb) {
    auto it = g_execution_order.find(mb);
    return it == g_execution_order.end() ? 0 : it->second;
}

}  // namespace radical::assets

// The Animator's binding to the scene: the slots a controller's (or a Timeline's) clip bindings drive, the controller's
// shared binding plan, and reading and writing a slot's scene value (animation/animator_internal.h).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/humanoid.h"
#include "animation/data.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/object.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::anim {

namespace {

// ---- registered properties --------------------------------------------------------------------------------

std::unordered_map<uint64_t, Property>& properties() {
    static std::unordered_map<uint64_t, Property> p;
    return p;
}

std::atomic<uint64_t> g_registered_props_version{1};

uint64_t prop_key(int32_t class_id, uint32_t attr) { return (uint64_t(uint32_t(class_id)) << 32) | attr; }

const uint32_t kIsActive = crc32("m_IsActive", 10);
const uint32_t kEnabled = crc32("m_Enabled", 9);

// ---- helpers ----

int32_t class_id_of(const Object* o) {
    if (o->class_id == ClassID::Placeholder) return static_cast<const Placeholder*>(o)->serialized_class_id;
    return int32_t(o->class_id);
}

bool is_renderer(const Object* o) {
    switch (o->class_id) {
        case ClassID::SpriteRenderer:
        case ClassID::MeshRenderer:
        case ClassID::SkinnedMeshRenderer:
        case ClassID::SpriteMask:
        case ClassID::TilemapRenderer:
        case ClassID::SpriteShapeRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
        case ClassID::ParticleSystemRenderer:
            return true;
        default:
            return false;
    }
}

bool is_culling_renderer(const Object* o) {
    return is_renderer(o) || o->class_id == ClassID::CanvasRenderer;
}

bool slot_culled_offscreen(Kind kind, const Object* target, const Property* prop) {
    switch (kind) {
        case Kind::Human:
        case Kind::Position:
        case Kind::Rotation:
        case Kind::Scale:
        case Kind::Material:
        case Kind::Sprite:
            return true;
        case Kind::FloatField:
            return target && is_renderer(target);
        case Kind::Registered:
            return target && is_renderer(target) && prop && prop->pure;
        default:
            return false;
    }
}

void read_material_slot_vec(const Slot& s, const render::Renderer* r, float out[4]) {
    const render::PropertySheet* pb = r->property_block_if_any();
    const render::PropValue* pv = pb ? pb->find(s.prop_id) : nullptr;
    render::Material* m = r->active_material(s.material_index);
    if (!pv && m) pv = m->props.find(s.prop_id);
    if (pv) {
        pv->copy_vec4(out);
        return;
    }
    if (s.st_base_prop_id >= 0) {
        const render::PropValue* base = pb ? pb->find(s.st_base_prop_id) : nullptr;
        if (!base && m) base = m->props.find(s.st_base_prop_id);
        if (base) {
            base->copy_st(out);
        } else {
            out[0] = 1.0f;
            out[1] = 1.0f;
            out[2] = 0.0f;
            out[3] = 0.0f;
        }
        return;
    }
    out[0] = out[1] = out[2] = out[3] = 0.0f;
}

bool class_matches(int32_t have, int32_t want) {
    if (have == want) return true;
    if (want == 4) return have == 224;  // a RectTransform is a Transform
    if (want == 25) return class_is_renderer_base(static_cast<ClassID>(have));
    return false;
}

// ---- binding to the scene ----

void collect_renderers(Transform* t, std::vector<int32_t>& out, int depth) {
    if (!t || depth > 64 || !t->game_object) return;
    for (Component* c : t->game_object->components)
        if (c && is_culling_renderer(c)) out.push_back(c->instance_id);
    for (Transform* c : t->children) collect_renderers(c, out, depth + 1);
}

}  // namespace

namespace {
bool live_child(const Transform* c) {
    return c && !c->destroyed && !c->destroying && c->game_object &&
           !c->game_object->destroyed && !c->game_object->destroying;
}

template<class Visit>
void walk_paths(Transform* t, uint32_t prefix_crc, bool prefix_nonempty, int depth, const Visit& visit) {
    if (!t || depth > 64) return;
    for (Transform* c : t->children) {
        if (!live_child(c)) continue;
        const auto name = c->game_object->name.view();
        uint32_t crc = prefix_crc;
        if (prefix_nonempty) crc = crc32_update(crc, "/", 1);
        if (!name.empty()) crc = crc32_update(crc, name.data(), name.size());
        visit(crc ^ 0xffffffffu, c);
        walk_paths(c, crc, prefix_nonempty || !name.empty(), depth + 1, visit);
    }
}
}  // namespace

void collect_paths_full(Transform* t, uint32_t prefix_crc, bool prefix_nonempty,
                        std::unordered_map<uint32_t, int32_t>& out, int depth) {
    walk_paths(t, prefix_crc, prefix_nonempty, depth, [&](uint32_t hash, Transform* c) {
        out.emplace(hash, c->instance_id);  // The first of same-named siblings wins.
    });
}

Avatar* live_avatar(const Animator* a) {
    auto* av = fast_object_cast<Avatar>(a->avatar());
    return av && !av->destroyed && !av->destroying ? av : nullptr;
}

// Generic skeleton paths are relative to the imported model. Humanoid retargeting
// has its own bone mapping. Whether Unity aliases additional non-muscle curves
// under a nested Humanoid wrapper is unverified, so leave those paths root-relative.
template<class Visit>
static void visit_generic_model_paths(const Avatar* avatar, Transform* root,
                                      const std::vector<AnimatorRuntimePathEntry>* snapshot, const Visit& emit) {
    if (!avatar || avatar->data.is_human()) return;
    const auto& ids = avatar->data.skeleton.ids;
    // Keep a per-candidate visit stamp beside the sorted hashes in one allocation.
    // Duplicate siblings must not inflate a partial match into a complete one.
    std::vector<uint32_t> skeleton;
    skeleton.reserve(ids.size() * 2);
    for (auto id : ids)
        if (id) skeleton.push_back(id);
    std::sort(skeleton.begin(), skeleton.end());
    skeleton.erase(std::unique(skeleton.begin(), skeleton.end()), skeleton.end());
    const size_t count = skeleton.size();
    if (!count) return;
    skeleton.resize(count * 2);
    const auto end = skeleton.begin() + count;
    uint32_t stamp = 0;
    Transform* best_model = nullptr;
    int best_depth = 0;
    size_t best_score = 0;
    auto visit = [&](auto&& self, Transform* t, int depth) -> void {
        if (depth > 64 || best_score == count) return;
        for (auto* c : t->children) {
            if (!live_child(c)) continue;
            const auto name = c->game_object->name.view();
            if (!std::binary_search(skeleton.begin(), end, crc32(name.data(), name.size()))) continue;
            ++stamp;
            size_t score = 0;
            auto match = [&](uint32_t hash, Transform*) {
                auto it = std::lower_bound(skeleton.begin(), end, hash);
                if (it == end || *it != hash) return;
                auto& seen = skeleton[count + (it - skeleton.begin())];
                if (seen != stamp) ++score;
                seen = stamp;
            };
            if (t == root && snapshot) {
                for (const auto& path : *snapshot) match(path.hash, nullptr);
            } else {
                walk_paths(t, 0xffffffffu, false, depth, match);
            }
            if (score > best_score) {
                best_score = score;
                best_model = t;
                best_depth = depth;
            }
            break;
        }
        for (auto* c : t->children) {
            if (best_score == count) break;
            if (live_child(c)) self(self, c, depth + 1);
        }
    };
    visit(visit, root, 0);
    if (!best_model || best_model == root) return;
    std::unordered_map<uint32_t, int32_t> model;
    collect_paths_full(best_model, 0xffffffffu, false, model, best_depth);
    model.erase(0);  // Empty paths always address the Animator root.
    // A wrapper can have the same name as the first bone. Keep the selected
    // skeleton together, but let direct paths win for non-skeleton properties.
    for (auto [hash, id] : model)
        emit(hash, id, std::binary_search(skeleton.begin(), end, hash));
}

void collect_animator_paths(const Avatar* avatar, Transform* root, std::unordered_map<uint32_t, int32_t>& out) {
    collect_paths_full(root, 0xffffffffu, false, out, 0);
    visit_generic_model_paths(avatar, root, nullptr, [&](uint32_t hash, int32_t id, bool bone) {
        if (bone) out.insert_or_assign(hash, id);
        else out.emplace(hash, id);
    });
}

namespace {
// Single-pass bind-time DFS: captures renderers, full bind-time path snapshot (for any late override clips),
// child name references (for ABA-free bind-cache validation), and directly resolves the controller's wanted
// Transform paths without building an unordered_map or std::strings.
void collect_bind_hierarchy(Transform* t, uint32_t prefix_crc, bool prefix_nonempty,
                            const std::vector<uint32_t>& wanted, uint64_t bloom0, uint64_t bloom1,
                            Transform** resolved, std::vector<AnimatorRuntime::PathEntry>& path_snapshot,
                            std::vector<int32_t>& renderers,
                            std::vector<std::pair<GameObject*, CompactName>>& child_names,
                            bool& has_empty_child_name, int depth) {
    if (!t || depth > 64 || !t->game_object) return;
    for (Component* comp : t->game_object->components)
        if (comp && is_culling_renderer(comp)) renderers.push_back(comp->instance_id);
    for (Transform* c : t->children) {
        if (!c || !c->game_object) continue;
        if (!live_child(c)) {
            collect_renderers(c, renderers, depth + 1);
            continue;
        }
        const std::string_view name = c->game_object->name.view();
        if (name.empty()) has_empty_child_name = true;
        child_names.emplace_back(c->game_object, c->game_object->name);
        uint32_t crc = prefix_crc;
        if (prefix_nonempty) crc = crc32_update(crc, "/", 1);
        if (!name.empty()) crc = crc32_update(crc, name.data(), name.size());
        const uint32_t h = crc ^ 0xffffffffu;
        path_snapshot.push_back({h, c->instance_id});
        if (bloom0 && (((bloom0 >> (h & 63u)) & (bloom1 >> ((h >> 6u) & 63u)) & 1ull) != 0)) {
            auto it = std::lower_bound(wanted.begin(), wanted.end(), h);
            if (it != wanted.end() && *it == h) {
                const size_t idx = size_t(it - wanted.begin());
                if (!resolved[idx]) resolved[idx] = c;  // the first of same-named siblings wins, as in Unity
            }
        }
        collect_bind_hierarchy(c, crc, prefix_nonempty || !name.empty(), wanted, bloom0, bloom1,
                               resolved, path_snapshot, renderers, child_names, has_empty_child_name, depth + 1);
    }
}

void ensure_slot_keys_built(AnimatorRuntime& rt) {
    if (rt.slot_keys_built) return;
    rt.slot_keys.clear();
    for (size_t i = 0; i < rt.slots.size(); i++) {
        const Slot& s = rt.slots[i];
        rt.slot_keys.emplace(SlotKey{s.target, s.key_attr, uint8_t(s.kind), s.key_custom_type, 0}, int32_t(i));
    }
    rt.slot_keys_built = true;
}

}  // namespace

void materialize_path_snapshot(AnimatorRuntime& rt) {
    ensure_slot_keys_built(rt);
    if (rt.paths_full) return;
    const auto& snap = rt.bind_cache_ref ? rt.bind_cache_ref->path_snapshot : rt.path_snapshot;
    rt.paths.clear();
    rt.paths.reserve(snap.size());
    for (const AnimatorRuntime::PathEntry& pe : snap)
        rt.paths.emplace(pe.hash, pe.transform_id);  // first-seen bind-time sibling wins
    rt.paths_full = true;
}

namespace {

// A script's animatable fields: crc32 of the path ("m_Color.a") -> offset in the object and type.
struct FieldRef {
    uint32_t offset;
    VType type;
    bool object_ref;
    Il2CppClass* klass;  // an object reference's declared class
};

bool vtype_of(int t, VType* out) {
    switch (t) {
        case IL2CPP_TYPE_R4: *out = VType::F32; return true;
        case IL2CPP_TYPE_R8: *out = VType::F64; return true;
        case IL2CPP_TYPE_I4: *out = VType::I32; return true;
        case IL2CPP_TYPE_U4: *out = VType::U32; return true;
        case IL2CPP_TYPE_I2: *out = VType::I16; return true;
        case IL2CPP_TYPE_U2:
        case IL2CPP_TYPE_CHAR: *out = VType::U16; return true;
        case IL2CPP_TYPE_I1: *out = VType::I8; return true;
        case IL2CPP_TYPE_U1: *out = VType::U8; return true;
        case IL2CPP_TYPE_BOOLEAN: *out = VType::Bool; return true;
        default: return false;
    }
}

void add_fields(Il2CppClass* k, uint32_t base, const std::string& prefix, int depth,
                std::unordered_map<uint32_t, FieldRef>& out) {
    if (depth > 3) return;
    std::vector<Il2CppClass*> chain;
    for (Il2CppClass* c = k; c && c != managed::classes.mono_behaviour && c != managed::classes.behaviour;
         c = il2cpp::il2cpp_class_get_parent(c))
        chain.push_back(c);
    const uint32_t header = depth == 0 ? 0 : uint32_t(managed::object_header_size());
    for (Il2CppClass* c : chain) {
        void* iter = nullptr;
        while (FieldInfo* f = il2cpp::il2cpp_class_get_fields(c, &iter)) {
            if (il2cpp::il2cpp_field_get_flags(f) & (kFieldStatic | kFieldLiteral)) continue;
            const std::string name = prefix + il2cpp::il2cpp_field_get_name(f);
            const uint32_t off = base + uint32_t(il2cpp::il2cpp_field_get_offset(f)) - header;
            const Il2CppType* type = il2cpp::il2cpp_field_get_type(f);
            const int t = il2cpp::il2cpp_type_get_type(type);
            VType vt;
            if (vtype_of(t, &vt)) {
                out.emplace(crc32(name), FieldRef{off, vt, false, nullptr});
            } else if (t == IL2CPP_TYPE_VALUETYPE) {
                Il2CppClass* fk = il2cpp::il2cpp_class_from_type(type);
                if (!fk) continue;
                if (il2cpp::il2cpp_class_is_enum(fk)) {
                    const Il2CppType* bt = il2cpp::il2cpp_class_enum_basetype(fk);
                    if (bt && vtype_of(il2cpp::il2cpp_type_get_type(bt), &vt))
                        out.emplace(crc32(name), FieldRef{off, vt, false, nullptr});
                } else {
                    add_fields(fk, off, name + ".", depth + 1, out);
                }
            } else if (t == IL2CPP_TYPE_CLASS && depth == 0) {
                Il2CppClass* fk = il2cpp::il2cpp_class_from_type(type);
                if (fk && managed::classes.object && managed::is_subclass(fk, managed::classes.object))
                    out.emplace(crc32(name), FieldRef{off, VType::F32, true, fk});
            }
        }
    }
}

const std::unordered_map<uint32_t, FieldRef>& fields_of(Il2CppClass* k) {
    static std::unordered_map<Il2CppClass*, std::unordered_map<uint32_t, FieldRef>> cache;
    auto it = cache.find(k);
    if (it != cache.end()) return it->second;
    std::unordered_map<uint32_t, FieldRef> m;
    add_fields(k, 0, "", 0, m);
    return cache.emplace(k, std::move(m)).first->second;
}

const MethodInfo* find_method(Il2CppClass* klass, const char* name, int argc, bool ik = false) {
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (il2cpp::il2cpp_method_is_instance(m) && (argc < 0 || int(il2cpp::il2cpp_method_get_param_count(m)) == argc) &&
                std::strcmp(il2cpp::il2cpp_method_get_name(m), name) == 0) {
                if (ik) {
                    const auto* result = il2cpp::il2cpp_method_get_return_type(m);
                    if (!result || il2cpp::il2cpp_type_get_type(result) != IL2CPP_TYPE_VOID) continue;
                    if (argc) {
                        const auto* param = il2cpp::il2cpp_method_get_param(m, 0);
                        if (!param || il2cpp::il2cpp_type_get_type(param) != IL2CPP_TYPE_I4 || managed::takes_byref(m))
                            continue;
                    }
                }
                return m;
            }
        }
    }
    return nullptr;
}

struct ClassAnimMethods {
    const MethodInfo* on_animator_move = nullptr;
    const MethodInfo* on_did_apply = nullptr;
    const MethodInfo* ik = nullptr;
    bool has_ik = false;
    bool has_move = false;
    bool has_did_apply = false;
};

ClassAnimMethods& anim_methods_of(Il2CppClass* k) {
    static std::unordered_map<Il2CppClass*, ClassAnimMethods> cache;
    return cache[k];
}

}  // namespace

const MethodInfo* cached_on_animator_move(Il2CppClass* k) {
    if (!k) return nullptr;
    ClassAnimMethods& e = anim_methods_of(k);
    if (!e.has_move) {
        e.on_animator_move = find_method(k, "OnAnimatorMove", 0);
        e.has_move = true;
    }
    return e.on_animator_move;
}


const MethodInfo* cached_on_animator_ik(Il2CppClass* k) {
    if (!k) return nullptr;
    auto& entry = anim_methods_of(k);
    if (!entry.has_ik) {
        entry.ik = find_method(k, "OnAnimatorIK", 1, true);
        if (!entry.ik) entry.ik = find_method(k, "OnAnimatorIK", 0, true);
        entry.has_ik = true;
    }
    return entry.ik;
}

const MethodInfo* cached_on_did_apply(Il2CppClass* k) {
    if (!k) return nullptr;
    ClassAnimMethods& e = anim_methods_of(k);
    if (!e.has_did_apply) {
        e.on_did_apply = find_method(k, "OnDidApplyAnimationProperties", 0);
        e.has_did_apply = true;
    }
    return e.on_did_apply;
}


bool go_has_on_animator_move(GameObject* go) {
    if (!go) return false;
    for (Component* c : go->components)
        if (c && c->class_id == ClassID::MonoBehaviour && c->managed_class.load() &&
            cached_on_animator_move(c->managed_class.load()))
            return true;
    return false;
}

namespace {

void capture_default(const AnimatorRuntime& rt, Slot& s, Object* target) {
    // A parameter's default belongs to the controller. Rebinding must never
    // turn a previous sample or a script value into the new default.
    if (s.kind == Kind::Human) {
        for (int k = 0; k < s.width; ++k) s.def[k] = human_default(s.index + k);
    } else if (s.kind == Kind::AnimatorFloat) s.def[0] = rt.data->parameters[s.index].default_float;
    else read_slot(s, target, s.def, &s.def_obj);
}

int32_t float_parameter(const ControllerData* data, const Binding& b) {
    if (b.type_id != int32_t(ClassID::Animator) || b.path || b.custom_type || b.is_pptr || b.is_int || !data)
        return -1;
    const int32_t index = data->parameter_index(b.attribute);
    return index >= 0 && data->parameters[size_t(index)].type == kParamFloat ? index : -1;
}

void log_unbound(const Binding& b, const char* why) {
    const uint64_t key = (uint64_t(uint32_t(b.type_id)) << 40) ^ (uint64_t(b.custom_type) << 32) ^ b.attribute;
    RLOG_ONCE_KEY("anim", key, "binding of class %d attribute %08x (custom %u%s) not animated: %s", b.type_id,
                  b.attribute, b.custom_type, b.is_pptr ? ", object" : "", why);
}

}  // namespace

// Reads the current scene value of a slot.
void read_slot(const Slot& s, Object* o, float v[4], int32_t* obj) {
    v[0] = v[1] = v[2] = v[3] = 0;
    *obj = 0;
    switch (s.kind) {
        case Kind::Position:
        case Kind::Root: {
            auto* t = static_cast<Transform*>(o);
            const Vector3 p = (t->class_id == ClassID::Transform) ? t->local_position : t->effective_local_position();
            v[0] = p.x, v[1] = p.y, v[2] = p.z;
            break;
        }
        case Kind::Rotation: {
            const Quaternion q = static_cast<Transform*>(o)->local_rotation;
            v[0] = q.x, v[1] = q.y, v[2] = q.z, v[3] = q.w;
            break;
        }
        case Kind::Scale: {
            const Vector3 sc = static_cast<Transform*>(o)->local_scale;
            v[0] = sc.x, v[1] = sc.y, v[2] = sc.z;
            break;
        }
        case Kind::Active: v[0] = static_cast<GameObject*>(o)->active_self() ? 1.0f : 0.0f; break;
        case Kind::BehaviourEnabled: v[0] = static_cast<Behaviour*>(o)->enabled ? 1.0f : 0.0f; break;
        case Kind::RendererEnabled: v[0] = static_cast<render::Renderer*>(o)->enabled ? 1.0f : 0.0f; break;
        case Kind::Human: {
            const auto& rig = static_cast<Animator*>(o)->human;
            for (int k = 0; k < s.width; ++k)
                v[k] = rig ? rig->values[s.index+k] : human_default(s.index+k);
            break;
        }
        case Kind::AnimatorFloat: {
            const auto* rt = static_cast<Animator*>(o)->runtime.get();
            if (rt && s.index < rt->fval.size()) v[0] = rt->fval[s.index];
            break;
        }
        case Kind::FloatField:
            v[0] = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(o) + s.offset);
            break;
        case Kind::Registered: v[0] = s.prop->get(static_cast<Component*>(o)); break;
        case Kind::Material: {
            float vec[4];
            read_material_slot_vec(s, static_cast<render::Renderer*>(o), vec);
            v[0] = vec[s.comp < 0 ? 0 : s.comp];
            break;
        }
        case Kind::Sprite: {
            auto* sp = static_cast<render::SpriteRenderer*>(o)->sprite;
            *obj = sp && !sp->destroyed ? sp->instance_id : 0;
            break;
        }
        case Kind::MaterialRef: {
            render::Material* m = static_cast<render::Renderer*>(o)->shared_material(s.index);
            *obj = m && !m->destroyed ? m->instance_id : 0;
            break;
        }
        case Kind::ManagedValue: {
            Il2CppObject* w = managed::bound_wrapper(o);
            if (!w) break;
            const uint8_t* p = reinterpret_cast<const uint8_t*>(w) + s.offset;
            switch (s.vtype) {
                case VType::F32: { float x; std::memcpy(&x, p, 4); v[0] = x; break; }
                case VType::F64: { double x; std::memcpy(&x, p, 8); v[0] = float(x); break; }
                case VType::I32: { int32_t x; std::memcpy(&x, p, 4); v[0] = float(x); break; }
                case VType::U32: { uint32_t x; std::memcpy(&x, p, 4); v[0] = float(x); break; }
                case VType::I16: { int16_t x; std::memcpy(&x, p, 2); v[0] = float(x); break; }
                case VType::U16: { uint16_t x; std::memcpy(&x, p, 2); v[0] = float(x); break; }
                case VType::I8: v[0] = float(int8_t(*p)); break;
                case VType::U8: v[0] = float(*p); break;
                case VType::Bool: v[0] = *p ? 1.0f : 0.0f; break;
            }
            break;
        }
        case Kind::ManagedObject: {
            Il2CppObject* w = managed::bound_wrapper(o);
            if (!w) break;
            Il2CppObject* ref = *reinterpret_cast<Il2CppObject* const*>(reinterpret_cast<const uint8_t*>(w) + s.offset);
            if (Object* n = ref ? object_from_ptr(managed::cached_ptr(ref)) : nullptr) *obj = n->instance_id;
            break;
        }
    }
}

namespace {

static bool g_in_controller_write = false;

struct TargetOwner {
    uint32_t target_creation = 0;
    uint32_t owner_anim_creation = 0;  // 0 = shared across multiple Animators or a Timeline
};

std::vector<TargetOwner>& target_owners() {
    static auto* vec = new std::vector<TargetOwner>();
    return *vec;
}

uint8_t slot_write_domain(Kind kind, const Object* target, const Property* prop) {
    switch (kind) {
        case Kind::Active: return uint8_t(AnimWriteDomain::Active);
        case Kind::Position:
            // Exclude RectTransform Position: its effective_local_position depends on parent rect layout and aliases
            // m_AnchoredPosition / m_SizeDelta / anchor / pivot properties.
            return (target && target->class_id == ClassID::Transform) ? uint8_t(AnimWriteDomain::Transform)
                                                                      : kAnimWriteDomainNone;
        case Kind::Rotation:
        case Kind::Scale: return uint8_t(AnimWriteDomain::Transform);
        case Kind::BehaviourEnabled: return uint8_t(AnimWriteDomain::BehaviourEnabled);
        case Kind::RendererEnabled: return uint8_t(AnimWriteDomain::RendererEnabled);
        case Kind::FloatField: return uint8_t(AnimWriteDomain::FloatField);
        case Kind::Sprite: return uint8_t(AnimWriteDomain::Sprite);
        case Kind::Material: return uint8_t(AnimWriteDomain::Material);
        case Kind::Registered:
            return (prop && prop->pure && prop->write_domain < kAnimWriteDomainCount) ? prop->write_domain
                                                                                      : kAnimWriteDomainNone;
        default: return kAnimWriteDomainNone;
    }
}

bool slots_alias_field(const Slot& a, const Slot& b) {
    if (a.target != b.target || a.kind != b.kind) return false;
    if (a.kind == Kind::FloatField) return a.offset == b.offset;
    if (a.kind == Kind::Registered) return a.prop == b.prop;
    if (a.kind == Kind::Material) {
        if (a.prop_id != b.prop_id) return false;
        // Scalar writes (comp < 0) overwrite the whole property and broadcast across all 4 components,
        // so they alias every component of the same property ID; only distinct vector components do not alias.
        return a.comp < 0 || b.comp < 0 || a.comp == b.comp;
    }
    return true;  // Position, Rotation, Scale, Active, Enabled, Sprite (any distinct SlotKey aliasing the same field)
}

void add_non_skippable_slot(AnimatorRuntime& rt, int32_t index, const Slot& s) {
    auto it = std::lower_bound(rt.non_skippable_slots.begin(), rt.non_skippable_slots.end(), index);
    if (it == rt.non_skippable_slots.end() || *it != index) rt.non_skippable_slots.insert(it, index);
    if (slot_may_run_scripts(s.kind, s.prop) || s.kind == Kind::RendererEnabled)
        rt.has_script_non_skippable = true;
}

void recompute_skippable_domain_mask(AnimatorRuntime& rt) {
    uint16_t mask = 0;
    for (const Slot& s : rt.slots)
        if (s.write_domain < kAnimWriteDomainCount) mask |= uint16_t(1u << s.write_domain);
    rt.skippable_domain_mask = mask;
}

// Whether `ref` may be stored in a ManagedObject slot's field: its class derives from (or implements) the field's
// declared class. A curve naming another kind of object is skipped, and logged once per pair of classes.
bool assignable(const Slot& s, Il2CppObject* ref, const Object* target) {
    Il2CppClass* have = il2cpp::il2cpp_object_get_class(ref);
    if (!s.field_class || managed::is_subclass(have, s.field_class)) return true;
    const uint64_t key = (uint64_t(reinterpret_cast<uintptr_t>(have)) << 20) ^ reinterpret_cast<uintptr_t>(s.field_class);
    RWARN_ONCE_KEY("anim", key, "'%s': an object curve gives a %s to a field of type %s; not written",
                   target->name.c_str(), have ? il2cpp::il2cpp_class_get_name(have) : "?",
                   il2cpp::il2cpp_class_get_name(s.field_class));
    return false;
}

// Marks `t` as anim_shared when an ancestor Animator binds a Transform inside a nested Animator's subtree,
// so even on frame 0 (before the nested Animator binds) Transform precedence and write-skipping see the sharing.
void mark_shared_if_descendant_has_animator(Transform* t, Transform* root) {
    if (!t || !root || t == root || t->anim_shared) return;
    for (Transform* cur = t; cur && cur != root; cur = cur->parent) {
        if (!cur->game_object) continue;
        for (Component* c : cur->game_object->components) {
            if (c && c->class_id == ClassID::Animator && !c->destroyed && !c->destroying) {
                t->anim_shared = true;
                bump_anim_write_epoch(AnimWriteDomain::Transform);
                return;
            }
        }
    }
}

}  // namespace

bool in_controller_write() noexcept { return g_in_controller_write; }

void register_bound_target(uint32_t owner_anim_creation, Object* target, AnimWriteDomain domain) {
    if (!target || target->destroyed) return;
    auto& vec = target_owners();
    if (vec.size() <= target->slot) vec.resize(size_t(target->slot) + 1);
    TargetOwner& e = vec[target->slot];
    target->anim_bound = true;
    if (e.target_creation != target->creation) {
        e.target_creation = target->creation;
        e.owner_anim_creation = owner_anim_creation;
        if (owner_anim_creation == 0 && !target->anim_shared) {
            target->anim_shared = true;
            bump_anim_write_epoch(domain);
        }
    } else if (owner_anim_creation == 0 || e.owner_anim_creation != owner_anim_creation) {
        e.owner_anim_creation = 0;
        if (!target->anim_shared) {
            target->anim_shared = true;
            bump_anim_write_epoch(domain);
        }
    }
}

// Writes a slot's value to the scene when it differs. True when something changed.
bool write_slot(const Slot& s, Object* o, const float* v, int32_t obj, Il2CppObject* pre_wrapper, bool from_animator,
                Object* pre_obj, bool animated) {
    switch (s.kind) {
        case Kind::Position: {
            auto* t = static_cast<Transform*>(o);
            if (t->class_id == ClassID::Transform) {
                const Vector3& p = t->local_position;
                if (p.x == v[0] && p.y == v[1] && p.z == v[2]) return false;
                t->local_position = {v[0], v[1], v[2]};
                if (from_animator) t->mark_transform_changed_from_animator();
                else t->mark_transform_changed();
                return true;
            }
            const Vector3 p = t->effective_local_position();
            if (p.x == v[0] && p.y == v[1] && p.z == v[2]) return false;
            t->set_local_position({v[0], v[1], v[2]});
            return true;
        }
        case Kind::Rotation: {
            auto* t = static_cast<Transform*>(o);
            const Quaternion& q = t->local_rotation;
            if (q.x == v[0] && q.y == v[1] && q.z == v[2] && q.w == v[3]) return false;
            t->local_rotation = {v[0], v[1], v[2], v[3]};
            if (from_animator) t->mark_transform_changed_from_animator();
            else t->mark_transform_changed();
            return true;
        }
        case Kind::Scale: {
            auto* t = static_cast<Transform*>(o);
            const Vector3& sc = t->local_scale;
            if (sc.x == v[0] && sc.y == v[1] && sc.z == v[2]) return false;
            t->local_scale = {v[0], v[1], v[2]};
            if (from_animator) t->mark_transform_changed_from_animator();
            else t->mark_transform_changed();
            return true;
        }
        case Kind::Active: {
            auto* go = static_cast<GameObject*>(o);
            const bool on = float_to_bool(v[0]);
            if (go->active_self() == on) return false;
            player::set_active(go, on, from_animator);
            return true;
        }
        case Kind::BehaviourEnabled: {
            auto* b = static_cast<Behaviour*>(o);
            const bool on = float_to_bool(v[0]);
            if (b->enabled == on) return false;
            player::set_behaviour_enabled(b, on, from_animator);
            return true;
        }
        case Kind::RendererEnabled: {
            auto* r = static_cast<render::Renderer*>(o);
            const bool on = float_to_bool(v[0]);
            if (r->enabled == on) return false;
            render::set_renderer_enabled(r, on, from_animator);  // turning off: OnBecameInvisible at once (render/visibility.h)
            return true;
        }
        case Kind::AnimatorFloat: {
            auto* rt = static_cast<Animator*>(o)->runtime.get();
            if (!rt || s.index >= rt->fval.size() || rt->fval[s.index] == v[0]) return false;
            rt->fval[s.index] = v[0];
            ++rt->param_version;
            return true;
        }
        case Kind::FloatField: {
            float& f = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(o) + s.offset);
            if (f == v[0]) return false;
            f = v[0];
            note_anim_target_write(o, AnimWriteDomain::FloatField, from_animator);
            if (o->class_id == ClassID::Camera) bump_canvas_drive_generation();
            return true;
        }
        case Kind::Registered: {
            auto* c = static_cast<Component*>(o);
            if (s.prop->get(c) == v[0]) return false;
            const bool prev_cw = g_in_controller_write;
            g_in_controller_write = from_animator && s.prop->pure;
            s.prop->set(c, v[0]);
            g_in_controller_write = prev_cw;
            return true;
        }
        case Kind::Material: {
            auto* r = static_cast<render::Renderer*>(o);
            float vec[4];
            read_material_slot_vec(s, r, vec);
            const int comp = s.comp < 0 ? 0 : s.comp;
            if (vec[comp] == v[0]) return false;
            if (s.comp < 0) {
                r->edit_property_block(from_animator).set_float(s.prop_id, v[0]);
            } else {
                vec[s.comp] = v[0];
                r->edit_property_block(from_animator).set_vector(s.prop_id, vec);
            }
            return true;
        }
        case Kind::Sprite: {
            auto* sr = static_cast<render::SpriteRenderer*>(o);
            const int32_t cur_obj = sr->sprite && !sr->sprite->destroyed ? sr->sprite->instance_id : 0;
            if (cur_obj == obj) return false;
            Object* n = pre_obj ? pre_obj : (obj ? find_object(obj) : nullptr);
            sr->set_sprite((n && n->class_id == ClassID::Sprite) ? static_cast<render::Sprite*>(n) : nullptr);
            note_anim_target_write(sr, AnimWriteDomain::Sprite, from_animator);
            return true;
        }
        case Kind::MaterialRef: {
            auto* r = static_cast<render::Renderer*>(o);
            render::Material* m = r->shared_material(s.index);
            const int32_t cur_obj = m && !m->destroyed ? m->instance_id : 0;
            if (cur_obj == obj) return false;
            Object* n = pre_obj ? pre_obj : (obj ? find_object(obj) : nullptr);
            r->set_shared_material(s.index, (n && n->class_id == ClassID::Material) ? static_cast<render::Material*>(n)
                                                                                    : nullptr);
            return true;
        }
        case Kind::ManagedValue: {
            Il2CppObject* w = pre_wrapper ? pre_wrapper : managed::bound_wrapper(o);
            if (!w) return false;
            uint8_t* p = reinterpret_cast<uint8_t*>(w) + s.offset;
            switch (s.vtype) {
                case VType::F32: {
                    float cur;
                    std::memcpy(&cur, p, 4);
                    if (cur == v[0]) return false;
                    float x = v[0];
                    std::memcpy(p, &x, 4);
                    return true;
                }
                case VType::F64: {
                    double cur;
                    std::memcpy(&cur, p, 8);
                    if (float(cur) == v[0]) return false;
                    double x = v[0];
                    std::memcpy(p, &x, 8);
                    return true;
                }
                case VType::I32: {
                    int32_t cur;
                    std::memcpy(&cur, p, 4);
                    const int32_t x = int32_t(std::lround(v[0]));
                    if (cur == x) return false;
                    std::memcpy(p, &x, 4);
                    return true;
                }
                case VType::U32: {
                    uint32_t cur;
                    std::memcpy(&cur, p, 4);
                    const uint32_t x = uint32_t(std::lround(v[0]));
                    if (cur == x) return false;
                    std::memcpy(p, &x, 4);
                    return true;
                }
                case VType::I16: {
                    int16_t cur;
                    std::memcpy(&cur, p, 2);
                    const int16_t x = int16_t(std::lround(v[0]));
                    if (cur == x) return false;
                    std::memcpy(p, &x, 2);
                    return true;
                }
                case VType::U16: {
                    uint16_t cur;
                    std::memcpy(&cur, p, 2);
                    const uint16_t x = uint16_t(std::lround(v[0]));
                    if (cur == x) return false;
                    std::memcpy(p, &x, 2);
                    return true;
                }
                case VType::I8: {
                    const uint8_t x = uint8_t(int8_t(std::lround(v[0])));
                    if (*p == x) return false;
                    *p = x;
                    return true;
                }
                case VType::U8: {
                    const uint8_t x = uint8_t(std::lround(v[0]));
                    if (*p == x) return false;
                    *p = x;
                    return true;
                }
                case VType::Bool: {
                    const uint8_t x = float_to_bool(v[0]) ? 1 : 0;
                    if ((*p != 0) == (x != 0)) return false;
                    *p = x;
                    return true;
                }
            }
            return false;
        }
        case Kind::ManagedObject: {
            Il2CppObject* w = pre_wrapper ? pre_wrapper : managed::bound_wrapper(o);
            if (!w) return false;
            Il2CppObject* cur_ref =
                *reinterpret_cast<Il2CppObject* const*>(reinterpret_cast<const uint8_t*>(w) + s.offset);
            Object* cur_n = cur_ref ? object_from_ptr(managed::cached_ptr(cur_ref)) : nullptr;
            const int32_t cur_obj = cur_n ? cur_n->instance_id : 0;
            if (cur_obj == obj) return false;
            Object* n = pre_obj ? pre_obj : (obj ? find_object(obj) : nullptr);
            Il2CppObject* ref = n ? managed::wrapper_of(n) : nullptr;
            if (ref && !assignable(s, ref, o)) return false;
            managed::store_ref(w, reinterpret_cast<uint8_t*>(w) + s.offset, ref);
            return true;
        }
        case Kind::Human: {
            auto& rig = static_cast<Animator*>(o)->human;
            if (!rig) return false;
            return rig->write(s.index, s.width, v, animated);
        }
        case Kind::Root: return false;
    }
    return false;
}

namespace {

bool resolve_binding_slot(const AnimatorRuntime& rt, Transform* t, const Binding& b, Il2CppClass* script_class,
                          uint32_t owner_anim_creation, bool log_errors, Slot& s, Object*& target, SlotKey& key) {
    if (!t || !t->game_object) return false;
    GameObject* go = t->game_object;
    auto warn_unbound = [&](const char* why) {
        if (log_errors) log_unbound(b, why);
    };

    s = Slot{};
    target = nullptr;
    uint32_t attr = b.attribute;
    uint8_t key_custom = b.custom_type;

    if (b.type_id == 1) {
        if (b.attribute != kIsActive) {
            warn_unbound("a GameObject property other than m_IsActive");
            return false;
        }
        s.kind = Kind::Active;
        target = go;
    } else if (b.type_id == 4 && b.custom_type != kCustomRectTransform &&
               (b.attribute >= kTransformPosition && b.attribute <= kTransformEuler)) {
        target = t;
        // Transform TRS bindings (including quaternion custom_type=0 and Euler custom_type=4/14) drive the same
        // Transform field and must collapse into a single slot so Write Defaults from one representation cannot
        // overwrite the other.
        key_custom = 0;
        if (b.attribute == kTransformPosition) {
            s.kind = (b.path == 0 && rt.root_motion) ? Kind::Root : Kind::Position;
            s.width = 3;
        } else if (b.attribute == kTransformScale) {
            s.kind = Kind::Scale;
            s.width = 3;
        } else {
            s.kind = Kind::Rotation;
            s.width = 4;
            attr = kTransformRotation;
        }
    } else {
        // A component of the target GameObject.
        Component* comp = nullptr;
        if (b.type_id == 114) {
            Il2CppClass* sk = script_class;
            if (!sk) {
                warn_unbound("its script is not in this build");
                return false;
            }
            for (Component* c : go->components)
                if (c && c->class_id == ClassID::MonoBehaviour && c->managed_class.load() &&
                    managed::is_subclass(c->managed_class.load(), sk)) {
                    comp = c;
                    break;
                }
        } else {
            for (Component* c : go->components)
                if (c && class_matches(class_id_of(c), b.type_id)) {
                    comp = c;
                    break;
                }
        }
        if (!comp) return false;
        target = comp;
        const int32_t cid = class_id_of(comp);
        if (b.custom_type == kCustomRendererMaterial) {
            if (!is_renderer(comp)) {
                warn_unbound("material property on a component that is not a renderer we draw");
                return false;
            }
            auto* r = static_cast<render::Renderer*>(comp);
            const uint32_t crc28 = b.attribute & 0x0fffffffu;
            const uint32_t top = b.attribute >> 28;
            const size_t mat_count = std::max<size_t>(1, std::max(r->shared_material_count(), r->material_count()));
            int32_t id = -1;
            int32_t st_base_id = -1;
            uint16_t matched_mi = 0;
            auto crc28_st = [](std::string_view name) -> uint32_t {
                uint32_t c = crc32_update(0xffffffffu, name.data(), name.size());
                c = crc32_update(c, "_ST", 3);
                return (c ^ 0xffffffffu) & 0x0fffffffu;
            };
            for (size_t mi = 0; mi < mat_count && id < 0; mi++) {
                render::Material* m = r->active_material(mi);
                if (!m) continue;
                if (m->shader && m->shader->data) {
                    for (const render::ShaderProperty& p : m->shader->data->properties) {
                        if ((crc32(p.name) & 0x0fffffffu) == crc28) {
                            id = (p.prop >= 0) ? p.prop : render::property_id(p.name);
                            if (p.name.size() > 3 && p.name.compare(p.name.size() - 3, 3, "_ST") == 0)
                                st_base_id = render::property_id(std::string_view(p.name).substr(0, p.name.size() - 3));
                            break;
                        }
                        if (p.type == 4 && crc28_st(p.name) == crc28) {
                            id = render::property_id(p.name + "_ST");
                            st_base_id = (p.prop >= 0) ? p.prop : render::property_id(p.name);
                            break;
                        }
                    }
                }
                if (id < 0) {
                    for (const auto& kv : m->props.all()) {
                        const std::string& name = render::property_name(kv.first);
                        if ((crc32(name) & 0x0fffffffu) == crc28) {
                            id = kv.first;
                            if (name.size() > 3 && name.compare(name.size() - 3, 3, "_ST") == 0)
                                st_base_id = render::property_id(std::string_view(name).substr(0, name.size() - 3));
                            break;
                        }
                        if (kv.second.type() == render::PropValue::Type::Texture && crc28_st(name) == crc28) {
                            id = render::property_id(name + "_ST");
                            st_base_id = kv.first;
                            break;
                        }
                    }
                }
                if (id >= 0) {
                    s.index = uint32_t(m->instance_id);
                    matched_mi = uint16_t(mi);
                }
            }
            if (id < 0) {
                warn_unbound("no material property of the renderer has that name");
                return false;
            }
            s.kind = Kind::Material;
            s.prop_id = id;
            s.st_base_prop_id = st_base_id;
            s.material_index = matched_mi;
            s.comp = top < 8 ? int8_t(top & 3) : -1;
        } else if (b.is_pptr) {
            if (b.custom_type == kCustomSpriteRenderer && comp->class_id == ClassID::SpriteRenderer) {
                s.kind = Kind::Sprite;
                attr = 0;  // SpriteRenderer has a single m_Sprite field
            } else if (b.custom_type == kCustomRenderer && is_renderer(comp)) {
                s.kind = Kind::MaterialRef;
                s.index = b.attribute;
            } else if (comp->class_id == ClassID::MonoBehaviour) {
                const auto& fields = fields_of(comp->managed_class.load());
                auto it = fields.find(b.attribute);
                if (it == fields.end() || !it->second.object_ref) {
                    warn_unbound("no object field of the script has that name");
                    return false;
                }
                s.kind = Kind::ManagedObject;
                s.offset = it->second.offset;
                s.field_class = it->second.klass;
            } else {
                warn_unbound("an object curve on this component");
                return false;
            }
            s.discrete = true;
        } else if (b.attribute == kEnabled && comp->class_id != ClassID::Placeholder &&
                   (fast_object_cast<Behaviour>(comp) || is_renderer(comp))) {
            s.kind = is_renderer(comp) ? Kind::RendererEnabled : Kind::BehaviourEnabled;
        } else if (cid == int32_t(ClassID::Animator) && b.custom_type == kCustomAnimatorMuscle &&
                   b.attribute < HumanRig::channels && !b.is_int && !b.path && comp->creation == owner_anim_creation) {
            s.kind = Kind::Human;
            if (human_quaternion(attr)) {
                attr = attr / 7 * 7 + 3;
                s.width = 4;
            }
            s.index = attr;
        } else if (int32_t i = float_parameter(rt.data.get(), b); i >= 0 && comp->creation == owner_anim_creation) {
            s.kind = Kind::AnimatorFloat;
            s.index = uint32_t(i);
        } else if (auto it = properties().find(prop_key(cid, b.attribute)); it != properties().end()) {
            // Registered properties are keyed solely by (class_id, attribute), never by custom_type
            // (e.g. Light uses both customType=0 and kCustomLight=25, RectTransform uses 0 and 28,
            // ParticleSystem uses 0 and 27). Collapse key_custom so clips with different custom_types
            // share one Slot instead of creating competing WriteDefaults slots for the same field.
            key_custom = 0;
            if (it->second.is_field) {
                s.kind = Kind::FloatField;
                s.offset = it->second.field_offset;
            } else {
                s.kind = Kind::Registered;
                s.prop = &it->second;
            }
        } else if (is_renderer(comp)) {
            auto& props = properties();
            if (auto it2 = props.find(prop_key(25, b.attribute)); it2 != props.end()) {
                key_custom = 0;
                if (it2->second.is_field) {
                    s.kind = Kind::FloatField;
                    s.offset = it2->second.field_offset;
                } else {
                    s.kind = Kind::Registered;
                    s.prop = &it2->second;
                }
            } else {
                warn_unbound("a property this engine doesn't animate");
                return false;
            }
        } else if (comp->class_id == ClassID::MonoBehaviour) {
            const auto& fields = fields_of(comp->managed_class.load());
            auto it = fields.find(b.attribute);
            if (it == fields.end() || it->second.object_ref) {
                warn_unbound("no animatable field of the script has that name");
                return false;
            }
            s.kind = Kind::ManagedValue;
            s.offset = it->second.offset;
            s.vtype = it->second.type;
        } else {
            warn_unbound("a property this engine doesn't animate");
            return false;
        }
    }
    if (b.is_int) s.discrete = true;

    target->mark_cull_bound();
    s.target = target->instance_id;
    s.target_ptr = target;
    s.target_flush_epoch = cull_retire_epoch();
    s.key_attr = attr;
    s.key_custom_type = key_custom;
    s.write_domain = slot_write_domain(s.kind, target, s.prop);
    s.culled_offscreen = slot_culled_offscreen(s.kind, target, s.prop);
    key = SlotKey{s.target, attr, uint8_t(s.kind), key_custom, 0};
    return true;
}

}  // namespace

// Finds (or makes) the slot a binding drives on a resolved Transform, -1 when it binds to nothing.
int32_t bind_one_resolved(AnimatorRuntime& rt, Transform* t, const Binding& b, Il2CppClass* script_class,
                          uint32_t owner_anim_creation, Transform* root) {
    Slot s;
    Object* target = nullptr;
    SlotKey key;
    if (!resolve_binding_slot(rt, t, b, script_class, owner_anim_creation, true, s, target, key)) return -1;
    const int32_t existing = rt.slot_keys.find(key);
    if (existing >= 0) return existing;
    capture_default(rt, s, target);
    rt.slots.push_back(s);
    rt.slot_blends.emplace_back();
    const int32_t index = int32_t(rt.slots.size() - 1);
    rt.slot_keys.emplace(key, index);
    if (s.kind != Kind::Root && !s.culled_offscreen) rt.has_unculled_slots = true;
    if (s.kind == Kind::Root || (s.kind == Kind::Human && s.index < 14)) rt.has_root_slots = true;
    if (s.kind == Kind::Root || (s.kind == Kind::Human && s.index < 3)) rt.has_root_translation = true;
    if (slot_may_run_scripts(s.kind, s.prop) || s.kind == Kind::RendererEnabled)
        rt.has_callback_capable_slot = true;
    if (s.write_domain < kAnimWriteDomainCount) {
        // Check for intra-Animator aliasing between distinct SlotKeys writing the same native field. Both
        // aliasing slots must stay non-skippable so they always execute in Unity slot order.
        bool aliased = false;
        const uint8_t dom = s.write_domain;
        for (int32_t i = 0; i < index; i++) {
            Slot& prev = rt.slots[size_t(i)];
            if (!slots_alias_field(prev, rt.slots[size_t(index)])) continue;
            aliased = true;
            if (prev.write_domain < kAnimWriteDomainCount) {
                prev.write_domain = kAnimWriteDomainNone;
                add_non_skippable_slot(rt, i, prev);
            }
        }
        register_bound_target(owner_anim_creation, target, AnimWriteDomain(dom));
        if (s.kind == Kind::Material) {
            auto* r = static_cast<render::Renderer*>(target);
            r->anim_material_bound = true;
            if (render::Material* m = r->active_material(s.material_index)) m->anim_bound = true;
            if (render::Material* sm = r->shared_material(s.material_index)) sm->anim_bound = true;
        }
        if (aliased) {
            rt.slots[size_t(index)].write_domain = kAnimWriteDomainNone;
            add_non_skippable_slot(rt, index, rt.slots[size_t(index)]);
            if (!target->anim_shared) {
                target->anim_shared = true;
                bump_anim_write_epoch(AnimWriteDomain(dom));
            }
            recompute_skippable_domain_mask(rt);
        } else {
            rt.skippable_domain_mask |= uint16_t(1u << dom);
        }
    } else if (s.kind != Kind::Root) {
        add_non_skippable_slot(rt, index, rt.slots[size_t(index)]);
        // RectTransform Position is non-skippable (aliases anchoredPosition), but still participates in shared
        // Transform precedence tracking.
        if (s.kind == Kind::Position) register_bound_target(owner_anim_creation, target, AnimWriteDomain::Transform);
    } else {
        // Root-motion Position (`Kind::Root`) also participates in shared Transform precedence tracking.
        register_bound_target(owner_anim_creation, target, AnimWriteDomain::Transform);
    }
    if (s.kind <= Kind::Scale || s.kind == Kind::Root) mark_shared_if_descendant_has_animator(t, root);
    rt.written_valid = false;
    rt.slots_out_synced = true;
    return index;
}

// Finds (or makes) the slot a binding drives, -1 when it binds to nothing.
int32_t bind_one(Component* a, AnimatorRuntime& rt, const ClipData& clip, size_t binding_index, const Binding& b,
                 uint32_t owner_anim_creation) {
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    if (!root) return -1;
    Transform* t = nullptr;
    if (b.path == 0) {
        t = root;
    } else {
        auto it = rt.paths.find(b.path);
        if (it == rt.paths.end()) return -1;  // nothing at that path (Unity skips it too)
        t = fast_object_cast<Transform>(find_object(it->second));
    }
    Il2CppClass* sk = b.type_id == 114 ? clip.resolve_binding_script(binding_index) : nullptr;
    return bind_one_resolved(rt, t, b, sk, owner_anim_creation, root);
}

int32_t find_bound_slot(Component* a, const AnimatorRuntime& rt, const ClipData& clip, size_t binding_index,
                        const Binding& b, uint32_t owner_anim_creation) {
    if (!rt.slot_keys_built) return -1;
    Transform* root = a && a->game_object ? a->game_object->transform() : nullptr;
    if (!root) return -1;
    Transform* t = nullptr;
    if (b.path == 0) {
        t = root;
    } else {
        auto it = rt.paths.find(b.path);
        if (it == rt.paths.end()) return -1;
        t = fast_object_cast<Transform>(find_object(it->second));
    }
    Il2CppClass* sk = b.type_id == 114 ? clip.resolve_binding_script(binding_index) : nullptr;
    Slot s;
    Object* target = nullptr;
    SlotKey key;
    if (!resolve_binding_slot(rt, t, b, sk, owner_anim_creation, false, s, target, key)) return -1;
    return rt.slot_keys.find(key);
}

namespace {

struct UniqueBindingKey {
    uint32_t path = 0;
    uint32_t attribute = 0;
    int32_t type_id = 0;
    Il2CppClass* script_class = nullptr;
    uint8_t custom_type = 0;
    uint8_t flags = 0;  // bit 0: is_pptr, bit 1: is_int

    bool operator==(const UniqueBindingKey& o) const {
        return path == o.path && attribute == o.attribute && type_id == o.type_id &&
               script_class == o.script_class && custom_type == o.custom_type && flags == o.flags;
    }
};

struct UniqueBindingKeyHash {
    size_t operator()(const UniqueBindingKey& k) const {
        uint64_t h = (uint64_t(k.path) << 32) | uint64_t(k.attribute);
        h ^= (uint64_t(uint32_t(k.type_id)) << 16) ^ (uint64_t(k.custom_type) << 8) ^ uint64_t(k.flags);
        h ^= reinterpret_cast<uintptr_t>(k.script_class) * 0x9e3779b97f4a7c15ull;
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return size_t(h);
    }
};

}  // namespace

std::shared_ptr<const CompiledControllerBindings> compiled_controller_bindings(const RuntimeAnimatorController* ctrl) {
    if (!ctrl) return nullptr;
    // Walk the controller / override chain (up to depth 8) to find the owner of `data` and `clips`.
    const RuntimeAnimatorController* chain[8];
    int chain_len = 0;
    const RuntimeAnimatorController* cur = ctrl;
    const RuntimeAnimatorController* owner = nullptr;
    while (cur && chain_len < 8) {
        chain[chain_len++] = cur;
        if (cur->data) {
            owner = cur;
            break;
        }
        cur = (cur->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(cur->base_controller)))
                  ? cur->base_controller
                  : nullptr;
    }
    if (!owner || !owner->data || owner->clips.empty()) {
        ctrl->binding_plan.reset();
        return nullptr;
    }
    const bool is_override = (owner != ctrl) || !ctrl->overrides.empty();
    const uint64_t cur_clip_gen = class_generation(ClassID::AnimationClip);
    const uint64_t cur_anim_asset_epoch = anim_asset_retire_epoch();
    const uint64_t cur_clip_mut_epoch = clip_data_mutation_epoch();

    auto apply_overrides = [&](AnimationClip* raw) -> AnimationClip* {
        if (!raw || !is_override) return raw;
        for (int ci = chain_len - 1; ci >= 0; ci--) {
            for (const auto& ov : chain[ci]->overrides) {
                if (ov.first == raw && ov.second) {
                    raw = ov.second;
                    break;
                }
            }
        }
        return raw;
    };

    if (CompiledControllerBindings* cached = ctrl->binding_plan.get()) {
        bool match = cached->data == owner->data.get() && cached->owner == owner &&
                     cached->is_override == is_override && cached->clip_sigs.size() == owner->clips.size();
        if (match && is_override) {
            if (int(cached->chain_sigs.size()) != chain_len) {
                match = false;
            } else {
                for (int i = 0; i < chain_len; i++) {
                    if (cached->chain_sigs[size_t(i)].ctrl != chain[i] ||
                        cached->chain_sigs[size_t(i)].override_version != chain[i]->overrides.version()) {
                        match = false;
                        break;
                    }
                }
            }
        }
        if (match) {
            const bool gen_changed = cached->clip_gen != cur_clip_gen;
            for (size_t i = 0; i < owner->clips.size(); i++) {
                AnimationClip* base_raw = owner->clips[i];
                AnimationClip* raw = apply_overrides(base_raw);
                const auto& sig = cached->clip_sigs[i];
                if (base_raw != sig.base_raw_clip || raw != sig.raw_clip) {
                    match = false;
                    break;
                }
                const bool now_live = gen_changed ? (raw && object_from_ptr(reinterpret_cast<intptr_t>(raw)) != nullptr)
                                                  : sig.live;
                if (now_live != sig.live) {
                    match = false;
                    break;
                }
                if (now_live) {
                    const ClipData* cd = raw->ensure_bindings().get();
                    if (raw->instance_id != sig.instance_id || cd != sig.data ||
                        raw->data_version != sig.data_version ||
                        (cd && cd->bindings.size() != sig.binding_count)) {
                        match = false;
                        break;
                    }
                }
            }
            if (match && !cached->unresolved_scripts.empty()) {
                for (const auto& [ci, bi] : cached->unresolved_scripts) {
                    AnimationClip* raw = cached->resolved_clips[ci];
                    if (raw) {
                        const auto& cd = raw->ensure_bindings();
                        if (cd && cd->resolve_binding_script(bi) != nullptr) {
                            match = false;
                            break;
                        }
                    }
                }
            }
            if (match) {
                if (gen_changed) cached->clip_gen = cur_clip_gen;
                cached->anim_asset_epoch = cur_anim_asset_epoch;
                cached->clip_mutation_epoch = cur_clip_mut_epoch;
                return ctrl->binding_plan;
            }
        }
    }

    auto plan = std::make_shared<CompiledControllerBindings>();
    plan->data = owner->data.get();
    plan->owner = owner;
    plan->is_override = is_override;
    plan->clip_gen = cur_clip_gen;
    plan->anim_asset_epoch = cur_anim_asset_epoch;
    plan->clip_mutation_epoch = cur_clip_mut_epoch;
    if (is_override) {
        plan->chain_sigs.reserve(size_t(chain_len));
        for (int i = 0; i < chain_len; i++) plan->chain_sigs.push_back({chain[i], chain[i]->overrides.version()});
    }
    const size_t nclips = owner->clips.size();
    plan->clip_sigs.reserve(nclips);
    plan->resolved_clips.assign(nclips, nullptr);
    plan->clip_index_to_unique.resize(nclips);

    std::unordered_map<UniqueBindingKey, int32_t, UniqueBindingKeyHash> seen;
    for (size_t ci = 0; ci < nclips; ci++) {
        AnimationClip* base_raw = owner->clips[ci];
        AnimationClip* raw = apply_overrides(base_raw);
        const bool live = raw && object_from_ptr(reinterpret_cast<intptr_t>(raw)) != nullptr;
        const ClipData* cd = live ? raw->ensure_bindings().get() : nullptr;
        plan->clip_sigs.push_back(
            {base_raw, raw, live, live ? raw->instance_id : 0, cd, live ? raw->data_version : 0,
             cd ? cd->bindings.size() : 0});
        if (!live) continue;
        plan->resolved_clips[ci] = raw;
        if (!cd) continue;
        auto existing = plan->clip_to_unique.find(raw->instance_id);
        if (existing != plan->clip_to_unique.end()) {
            plan->clip_index_to_unique[ci] = existing->second;
            continue;
        }
        std::vector<int32_t> map;
        map.reserve(cd->bindings.size());
        for (size_t bi = 0; bi < cd->bindings.size(); bi++) {
            const Binding& b = cd->bindings[bi];
            if (b.custom_type == kCustomRendererMaterial) plan->has_material_bindings = true;
            Il2CppClass* sk = b.type_id == 114 ? cd->resolve_binding_script(bi) : nullptr;
            if (b.type_id == 114 && !sk) plan->unresolved_scripts.emplace_back(ci, bi);
            const UniqueBindingKey uk{b.path, b.attribute, b.type_id, sk, b.custom_type,
                                      uint8_t((b.is_pptr ? 1u : 0u) | (b.is_int ? 2u : 0u))};
            auto [uit, inserted] = seen.emplace(uk, int32_t(plan->unique.size()));
            if (inserted) {
                plan->unique.push_back({b, sk, -1});
                if (int32_t i = float_parameter(plan->data, b); i >= 0) {
                    if (plan->curve_parameters.empty()) plan->curve_parameters.resize(plan->data->parameters.size());
                    plan->curve_parameters[size_t(i)] = 1;
                }
                if (b.path != 0) plan->unique_paths.push_back(b.path);
            }
            map.push_back(uit->second);
        }
        plan->clip_index_to_unique[ci] = map;
        plan->clip_to_unique.emplace(raw->instance_id, std::move(map));
    }

    std::sort(plan->unique_paths.begin(), plan->unique_paths.end());
    plan->unique_paths.erase(std::unique(plan->unique_paths.begin(), plan->unique_paths.end()),
                             plan->unique_paths.end());
    for (uint32_t h : plan->unique_paths) {
        plan->path_bloom0 |= 1ull << (h & 63u);
        plan->path_bloom1 |= 1ull << ((h >> 6u) & 63u);
    }
    for (auto& ub : plan->unique) {
        if (ub.binding.path != 0) {
            auto pit = std::lower_bound(plan->unique_paths.begin(), plan->unique_paths.end(), ub.binding.path);
            ub.path_index = int32_t(pit - plan->unique_paths.begin());
        }
    }

    ctrl->binding_plan = plan;
    return plan;
}

std::shared_ptr<const ParameterCurvePlan> parameter_curve_plan(const RuntimeAnimatorController* ctrl) {
    if (!ctrl) return nullptr;
    const RuntimeAnimatorController* chain[8];
    int chain_len = 0;
    const RuntimeAnimatorController* cur = ctrl;
    const RuntimeAnimatorController* owner = nullptr;
    while (cur && chain_len < 8) {
        chain[chain_len++] = cur;
        if (cur->data) {
            owner = cur;
            break;
        }
        cur = (cur->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(cur->base_controller)))
                  ? cur->base_controller
                  : nullptr;
    }
    if (!owner || !owner->data) {
        ctrl->param_curve_plan.reset();
        return nullptr;
    }
    const bool is_override = (owner != ctrl) || !ctrl->overrides.empty();
    const uint64_t cur_clip_gen = class_generation(ClassID::AnimationClip);
    const uint64_t cur_anim_asset_epoch = anim_asset_retire_epoch();
    const uint64_t cur_mut_epoch = clip_data_mutation_epoch();

    auto apply_overrides = [&](AnimationClip* raw) -> AnimationClip* {
        if (!raw || !is_override) return raw;
        for (int ci = chain_len - 1; ci >= 0; ci--) {
            for (const auto& ov : chain[ci]->overrides) {
                if (ov.first == raw && ov.second) {
                    raw = ov.second;
                    break;
                }
            }
        }
        return raw;
    };

    if (ParameterCurvePlan* cached = ctrl->param_curve_plan.get()) {
        bool match = cached->data == owner->data.get() && cached->owner == owner &&
                     cached->is_override == is_override && cached->clip_sigs.size() == owner->clips.size();
        if (match && is_override) {
            if (int(cached->chain_sigs.size()) != chain_len) {
                match = false;
            } else {
                for (int i = 0; i < chain_len; i++) {
                    if (cached->chain_sigs[size_t(i)].ctrl != chain[i] ||
                        cached->chain_sigs[size_t(i)].override_version != chain[i]->overrides.version()) {
                        match = false;
                        break;
                    }
                }
            }
        }
        if (match) {
            const bool gen_changed = cached->clip_gen != cur_clip_gen;
            for (size_t i = 0; i < owner->clips.size(); i++) {
                AnimationClip* base_raw = owner->clips[i];
                AnimationClip* raw = apply_overrides(base_raw);
                const auto& sig = cached->clip_sigs[i];
                if (base_raw != sig.base_raw_clip || raw != sig.raw_clip) {
                    match = false;
                    break;
                }
                const bool now_live = gen_changed ? (raw && object_from_ptr(reinterpret_cast<intptr_t>(raw)) != nullptr)
                                                  : sig.live;
                if (now_live != sig.live) {
                    match = false;
                    break;
                }
                if (now_live) {
                    const bool hashes_loaded = raw->param_curve_hashes_loaded;
                    if (raw->instance_id != sig.instance_id || hashes_loaded != sig.hashes_loaded ||
                        raw->data_version != sig.data_version) {
                        match = false;
                        break;
                    }
                    if (!hashes_loaded) {
                        const ClipData* cd = raw->data.get();
                        if (cd != sig.data || (cd && cd->bindings.size() != sig.binding_count)) {
                            match = false;
                            break;
                        }
                    }
                }
            }
            if (match) {
                if (gen_changed) cached->clip_gen = cur_clip_gen;
                cached->anim_asset_epoch = cur_anim_asset_epoch;
                cached->clip_mutation_epoch = cur_mut_epoch;
                return ctrl->param_curve_plan;
            }
        }
    }

    auto plan = std::make_shared<ParameterCurvePlan>();
    plan->data = owner->data.get();
    plan->owner = owner;
    plan->is_override = is_override;
    plan->clip_gen = cur_clip_gen;
    plan->anim_asset_epoch = cur_anim_asset_epoch;
    plan->clip_mutation_epoch = cur_mut_epoch;
    if (is_override) {
        plan->chain_sigs.reserve(size_t(chain_len));
        for (int i = 0; i < chain_len; i++) plan->chain_sigs.push_back({chain[i], chain[i]->overrides.version()});
    }
    const size_t nclips = owner->clips.size();
    plan->clip_sigs.reserve(nclips);

    auto mark_param_hash = [&](uint32_t attr) {
        const int32_t idx = plan->data->parameter_index(attr);
        if (idx >= 0 && plan->data->parameters[size_t(idx)].type == kParamFloat) {
            if (plan->curve_parameters.empty()) plan->curve_parameters.resize(plan->data->parameters.size(), 0);
            plan->curve_parameters[size_t(idx)] = 1;
        }
    };

    for (size_t ci = 0; ci < nclips; ci++) {
        AnimationClip* base_raw = owner->clips[ci];
        AnimationClip* raw = apply_overrides(base_raw);
        const bool live = raw && object_from_ptr(reinterpret_cast<intptr_t>(raw)) != nullptr;
        if (!live) {
            plan->clip_sigs.push_back({base_raw, raw, false, 0, nullptr, 0, 0, false});
            continue;
        }
        if (raw->param_curve_hashes_loaded) {
            plan->clip_sigs.push_back({base_raw, raw, true, raw->instance_id, nullptr, raw->data_version, 0, true});
            if (!raw->param_curve_hashes.empty() &&
                (!raw->bindings_loaded() || (raw->data && !raw->data->bindings.empty()))) {
                for (uint32_t h : raw->param_curve_hashes) mark_param_hash(h);
            }
        } else {
            const ClipData* cd = raw->data.get();
            if (!cd && raw->source) cd = raw->ensure_bindings().get();
            plan->clip_sigs.push_back(
                {base_raw, raw, true, raw->instance_id, cd, raw->data_version, cd ? cd->bindings.size() : 0, false});
            if (cd) {
                for (const Binding& b : cd->bindings) {
                    if (int32_t idx = float_parameter(plan->data, b); idx >= 0) {
                        if (plan->curve_parameters.empty())
                            plan->curve_parameters.resize(plan->data->parameters.size(), 0);
                        plan->curve_parameters[size_t(idx)] = 1;
                    }
                }
            }
        }
    }

    ctrl->param_curve_plan = plan;
    return plan;
}


// A new child or material can require resolving paths again while the controller is kept.
// Retain defaults only for the same property on the same object. Material properties depend
// on the current material, which can change independently of its renderer.
namespace {

void apply_prebound_defs(AnimatorRuntime& rt) {
    if (rt.prebound_defs.empty()) return;
    for (Slot& s : rt.slots) {
        if (s.kind == Kind::Root) continue;
        for (const Slot& p : rt.prebound_defs) {
            if (slot_matches_timeline_write(s, p)) {
                std::memcpy(s.def, p.def, sizeof s.def);
                s.def_obj = p.def_obj;
                break;
            }
        }
    }
    rt.prebound_defs.clear();
}

// Groups plain Transform P/R/S slots by target Transform* within each script-free barrier segment so
// evaluate()'s hot write loop writes all TRS channels of a bone together and calls
// mark_transform_changed_from_animator() at most once per dirty bone per frame.
void group_transform_trs_slots(AnimatorRuntime& rt) {
    const size_t n = rt.slots.size();
    if (n < 2) return;
    auto is_plain_trs = [](const Slot& s) -> bool {
        return s.kind <= Kind::Scale && s.target_ptr && s.target_ptr->class_id == ClassID::Transform;
    };
    auto is_barrier = [](const Slot& s) -> bool {
        return slot_may_run_scripts(s.kind, s.prop) || s.kind == Kind::RendererEnabled ||
               s.kind == Kind::ManagedValue || s.kind == Kind::ManagedObject;
    };

    struct BoneGroup {
        uint16_t depth;
        uint32_t first_idx;
    };

    std::vector<int32_t> next_same(n, -1);
    std::unordered_map<int32_t, int32_t> last_for_target;
    std::vector<int32_t> new_order;
    new_order.reserve(n);
    std::vector<BoneGroup> groups;
    std::vector<int32_t> non_trs;
    bool needs_reorder = false;

    size_t seg_start = 0;
    while (seg_start < n) {
        if (is_barrier(rt.slots[seg_start])) {
            new_order.push_back(int32_t(seg_start));
            ++seg_start;
            continue;
        }
        size_t seg_end = seg_start;
        while (seg_end < n && !is_barrier(rt.slots[seg_end])) ++seg_end;
        last_for_target.clear();
        groups.clear();
        non_trs.clear();
        for (size_t i = seg_start; i < seg_end; ++i) {
            const Slot& s = rt.slots[i];
            if (!is_plain_trs(s)) {
                non_trs.push_back(int32_t(i));
                continue;
            }
            auto [it, inserted] = last_for_target.emplace(s.target, int32_t(i));
            if (inserted) {
                const uint16_t depth = transform_depth(static_cast<const Transform*>(s.target_ptr));
                groups.push_back({depth, uint32_t(i)});
            } else {
                const int32_t prev = it->second;
                next_same[size_t(prev)] = int32_t(i);
                it->second = int32_t(i);
            }
        }
        if (groups.size() > 1) {
            std::stable_sort(groups.begin(), groups.end(), [](const BoneGroup& a, const BoneGroup& b) {
                return a.depth < b.depth;
            });
        }
        // Emit plain-Transform bone groups in top-down parent-before-child depth order so writing
        // the rootmost bone clears kSubtreeHasCache across its entire descendant chain once.
        for (const BoneGroup& g : groups) {
            for (int32_t j = int32_t(g.first_idx); j >= 0; j = next_same[size_t(j)]) {
                if (new_order.size() != size_t(j)) needs_reorder = true;
                new_order.push_back(j);
            }
        }
        for (int32_t idx : non_trs) {
            if (new_order.size() != size_t(idx)) needs_reorder = true;
            new_order.push_back(idx);
        }
        seg_start = seg_end;
    }
    if (!needs_reorder) return;

    std::vector<Slot> reordered;
    reordered.reserve(n);
    std::vector<int32_t> old_to_new(n, -1);
    for (size_t new_i = 0; new_i < n; ++new_i) {
        const size_t old_i = size_t(new_order[new_i]);
        old_to_new[old_i] = int32_t(new_i);
        reordered.push_back(rt.slots[old_i]);
    }
    rt.slots.swap(reordered);

    for (int32_t& idx : rt.compiled_unique_slots) {
        if (idx >= 0) idx = old_to_new[size_t(idx)];
    }
    for (auto& kv : rt.clip_slots) {
        for (int32_t& idx : kv.second) {
            if (idx >= 0) idx = old_to_new[size_t(idx)];
        }
    }
    if (!rt.non_skippable_slots.empty()) {
        for (int32_t& idx : rt.non_skippable_slots) idx = old_to_new[size_t(idx)];
        std::sort(rt.non_skippable_slots.begin(), rt.non_skippable_slots.end());
    }
    rt.slot_keys.clear();
    rt.slot_keys_built = false;
}

}  // namespace

void rebind_kept(Animator* a, AnimatorRuntime& rt, std::vector<Slot>& previous) {
    previous.swap(rt.slots);
    bind(a, rt);
    ensure_slot_keys_built(rt);
    for (const Slot& old : previous) {
        const int32_t i = rt.slot_keys.find({old.target, old.key_attr, uint8_t(old.kind), old.key_custom_type, 0});
        if (i < 0) continue;
        Slot& s = rt.slots[size_t(i)];
        if (s.kind == Kind::Material &&
            (s.index != old.index || s.prop_id != old.prop_id || s.comp != old.comp ||
             s.material_index != old.material_index || s.st_base_prop_id != old.st_base_prop_id))
            continue;
        std::memcpy(s.def, old.def, sizeof s.def);
        s.def_obj = old.def_obj;
    }
    previous.clear();
}

void register_cull_renderers(uint32_t owner_anim_creation, const std::vector<int32_t>& renderers) {
    for (int32_t id : renderers) {
        Object* o = find_object(id);
        if (!o || o->destroyed || o->destroying) continue;
        if (o->class_id == ClassID::SpriteRenderer)
            register_bound_target(owner_anim_creation, o, AnimWriteDomain::Sprite);
        else if (o->class_id != ClassID::CanvasRenderer)
            register_bound_target(owner_anim_creation, o, AnimWriteDomain::FloatField);
    }
}

void bind(Animator* a, AnimatorRuntime& rt) {
    const auto* av = live_avatar(a);
    rt.bound_avatar_id = av ? av->instance_id : 0;
    rt.bound_avatar_creation = av ? av->creation : 0;
    rt.bound = true;
    rt.paths_full = false;
    rt.slot_keys_built = false;
    rt.slots.clear();
    rt.slot_blends.clear();
    rt.slot_keys.clear();
    rt.compiled_plan.reset();
    rt.bind_cache_ref.reset();
    rt.compiled_unique_slots.clear();
    rt.clip_slots.clear();
    rt.last_clip_id = 0;
    rt.last_compiled_map = nullptr;
    rt.last_direct_slots = nullptr;
    rt.fast_clip_maps.clear();
    rt.last_fast_clip_id = 0;
    rt.last_fast_clip = nullptr;
    rt.clip_cache.clear();
    rt.path_snapshot.clear();
    rt.paths.clear();
    rt.renderers.clear();
    rt.renderer_ptrs.clear();
    rt.renderer_ptrs_epoch = 0;
    rt.renderer_bounds.clear();
    rt.last_visible_renderer = 0;
    rt.skippable_domain_mask = 0;
    rt.has_script_non_skippable = false;
    rt.has_callback_capable_slot = false;
    rt.has_unculled_slots = false;
    rt.has_root_slots = false;
    rt.has_root_translation = false;
    rt.written_valid = false;
    rt.slots_out_synced = true;
    rt.non_skippable_slots.clear();
    if (++rt.stamp == 0) rt.stamp = 1;
    invalidate_single_cache(rt);
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    rt.revalidate = false;
    if (!root || !controller_live(a)) {
        rt.prebound_defs.clear();
        return;
    }
    rt.bound_root_id = root->instance_id;
    rt.bound_root_version = root->subtree_structure_version;
    rt.bound_apply_root_motion = a->apply_root_motion;

    auto plan = compiled_controller_bindings(a->controller);
    const uint64_t cur_id_ep = instance_id_change_epoch();
    const uint64_t cur_mc_ep = managed_class_epoch();
    const uint64_t cur_props_ver = g_registered_props_version.load(std::memory_order_relaxed);

    // Fast path: reuse per-Animator structural bind cache across pooled SetActive(false)/SetActive(true) cycles
    // when hierarchy structure, controller plan, and global epochs are unchanged.
    if (plan && !plan->has_material_bindings && a->bind_cache) {
        const AnimatorBindCache& bc = *a->bind_cache;
        if (bc.avatar_id == rt.bound_avatar_id && bc.avatar_creation == rt.bound_avatar_creation &&
            bc.controller_id == a->controller->instance_id &&
            bc.plan.get() == plan.get() &&
            bc.root_transform_id == root->instance_id && bc.root_subtree_version == root->subtree_structure_version &&
            bc.id_change_epoch == cur_id_ep && bc.managed_class_ep == cur_mc_ep &&
            bc.registered_props_ver == cur_props_ver && bc.apply_root_motion == a->apply_root_motion) {
            const uint64_t cur_name_ep =
                bc.has_empty_child_name ? compact_name_any_write_epoch() : compact_name_rename_epoch();
            bool names_ok = (bc.name_epoch == cur_name_ep);
            if (!names_ok) {
                // Global CompactName epoch moved (possibly an unrelated object): verify this subtree's child
                // names in O(children) via ABA-free interned Entry* comparison before invalidating the cache.
                names_ok = true;
                for (const auto& [go, saved_name] : bc.child_names) {
                    if (!go || go->destroyed || go->name.pool_key() != saved_name.pool_key()) {
                        names_ok = false;
                        break;
                    }
                }
                if (names_ok) bc.name_epoch = cur_name_ep;
            }
            if (names_ok) {
                rt.has_on_animator_move = bc.has_on_animator_move;
                rt.root_motion = bc.root_motion;
                rt.compiled_plan = bc.plan;
                rt.bind_cache_ref = a->bind_cache;
                rt.compiled_unique_slots = bc.compiled_unique_slots;
                rt.skippable_domain_mask = bc.skippable_domain_mask;
                rt.has_script_non_skippable = bc.has_script_non_skippable;
                rt.has_callback_capable_slot = bc.has_callback_capable_slot;
                rt.has_unculled_slots = bc.has_unculled_slots;
                rt.has_root_slots = bc.has_root_slots;
                rt.has_root_translation = bc.has_root_translation;
                rt.non_skippable_slots = bc.non_skippable_slots;
                rt.written_valid = false;
                rt.slots_out_synced = true;
                const size_t nslots = bc.slots.size();
                rt.slots.resize(nslots);
                rt.slot_blends.assign(nslots, SlotBlend{});
                for (size_t i = 0; i < nslots; i++) {
                    const AnimatorBindCache::SlotTemplate& st = bc.slots[i];
                    Slot& s = rt.slots[i];
                    s = Slot{};
                    s.kind = st.kind;
                    s.width = st.width;
                    s.discrete = st.discrete;
                    s.comp = st.comp;
                    s.vtype = st.vtype;
                    s.write_domain = st.write_domain;
                    if (st.target_ptr && !st.target_ptr->destroyed && !st.target_ptr->destroying)
                        st.target_ptr->mark_cull_bound();
                    s.target = st.target;
                    s.target_ptr = st.target_ptr;
                    s.target_flush_epoch = cull_retire_epoch();
                    s.prop = st.prop;
                    s.field_class = st.field_class;
                    s.prop_id = st.prop_id;
                    s.st_base_prop_id = st.st_base_prop_id;
                    s.offset = st.offset;
                    s.index = st.index;
                    s.key_attr = st.key_attr;
                    s.material_index = st.material_index;
                    s.key_custom_type = st.key_custom_type;
                    s.culled_offscreen = st.culled_offscreen;
                    if (s.target_ptr && !s.target_ptr->destroyed && !s.target_ptr->destroying) {
                        capture_default(rt, s, s.target_ptr);
                        if (s.write_domain < kAnimWriteDomainCount)
                            register_bound_target(a->creation, s.target_ptr, AnimWriteDomain(s.write_domain));
                        else if (s.kind == Kind::Position || s.kind == Kind::Root)
                            register_bound_target(a->creation, s.target_ptr, AnimWriteDomain::Transform);
                        if ((s.kind <= Kind::Scale || s.kind == Kind::Root) && s.target_ptr != root)
                            mark_shared_if_descendant_has_animator(static_cast<Transform*>(s.target_ptr), root);
                    }
                }
                register_cull_renderers(a->creation, bc.renderers);
                apply_prebound_defs(rt);
                return;
            }
        }
    }

    rt.has_on_animator_move = go_has_on_animator_move(a->game_object);
    rt.root_motion = a->apply_root_motion || rt.has_on_animator_move;
    rt.slot_keys_built = true;

    if (plan) {
        const size_t npaths = plan->unique_paths.size();
        Transform* stack_paths[64];
        std::vector<Transform*> heap_paths;
        Transform** resolved = stack_paths;
        if (npaths > 64) {
            heap_paths.assign(npaths, nullptr);
            resolved = heap_paths.data();
        } else if (npaths > 0) {
            std::memset(stack_paths, 0, sizeof(Transform*) * npaths);
        }
        bool has_empty_child_name = false;
        std::vector<std::pair<GameObject*, CompactName>> child_names;
        collect_bind_hierarchy(root, 0xffffffffu, false, plan->unique_paths, plan->path_bloom0,
                               plan->path_bloom1, resolved, rt.path_snapshot, rt.renderers, child_names,
                               has_empty_child_name, 0);
        if (av) {
            // Late overrides materialize the first entry for each hash. Use the
            // same precedence here and in the compiled Transform lookup.
            std::vector<AnimatorRuntime::PathEntry> bones;
            const auto& wanted = plan->unique_paths;
            visit_generic_model_paths(av, root, &rt.path_snapshot, [&](uint32_t hash, int32_t id, bool bone) {
                (bone ? bones : rt.path_snapshot).push_back({hash, id});
                auto it = std::lower_bound(wanted.begin(), wanted.end(), hash);
                if (it == wanted.end() || *it != hash) return;
                auto& target = resolved[it - wanted.begin()];
                if (bone || !target) target = fast_object_cast<Transform>(find_object(id));
            });
            if (!bones.empty()) rt.path_snapshot.insert(rt.path_snapshot.begin(), bones.begin(), bones.end());
        }
        rt.compiled_unique_slots.reserve(plan->unique.size());
        for (const auto& ub : plan->unique) {
            Transform* t = ub.path_index < 0 ? root : resolved[size_t(ub.path_index)];
            rt.compiled_unique_slots.push_back(t ? bind_one_resolved(rt, t, ub.binding, ub.script_class, a->creation, root)
                                                 : -1);
        }
        rt.compiled_plan = plan;
        group_transform_trs_slots(rt);

        if (!plan->has_material_bindings) {
            auto bc = std::make_shared<AnimatorBindCache>();
            bc->avatar_id = rt.bound_avatar_id;
            bc->avatar_creation = rt.bound_avatar_creation;
            bc->controller_id = a->controller->instance_id;
            bc->plan = std::move(plan);
            bc->root_transform_id = root->instance_id;
            bc->root_subtree_version = root->subtree_structure_version;
            bc->id_change_epoch = cur_id_ep;
            bc->managed_class_ep = cur_mc_ep;
            bc->has_empty_child_name = has_empty_child_name;
            bc->name_epoch = has_empty_child_name ? compact_name_any_write_epoch() : compact_name_rename_epoch();
            bc->registered_props_ver = cur_props_ver;
            bc->apply_root_motion = a->apply_root_motion;
            bc->has_on_animator_move = rt.has_on_animator_move;
            bc->root_motion = rt.root_motion;
            bc->skippable_domain_mask = rt.skippable_domain_mask;
            bc->has_script_non_skippable = rt.has_script_non_skippable;
            bc->has_callback_capable_slot = rt.has_callback_capable_slot;
            bc->has_unculled_slots = rt.has_unculled_slots;
            bc->has_root_slots = rt.has_root_slots;
            bc->has_root_translation = rt.has_root_translation;
            bc->non_skippable_slots = rt.non_skippable_slots;
            bc->slots.reserve(rt.slots.size());
            for (const Slot& s : rt.slots) {
                bc->slots.push_back({s.kind, s.width, s.discrete, s.comp, s.vtype, s.target, s.target_ptr,
                                     s.prop, s.field_class, s.prop_id, s.st_base_prop_id, s.offset, s.index,
                                     s.key_attr, s.material_index, s.key_custom_type, s.write_domain,
                                     s.culled_offscreen});
            }
            bc->compiled_unique_slots = rt.compiled_unique_slots;
            bc->renderers = rt.renderers;
            bc->path_snapshot = rt.path_snapshot;
            bc->child_names = std::move(child_names);
            a->bind_cache = std::move(bc);
        } else {
            a->bind_cache.reset();
        }
    } else {
        a->bind_cache.reset();
        collect_renderers(root, rt.renderers, 0);
        collect_animator_paths(av, root, rt.paths);
        rt.paths_full = true;
        for (AnimationClip* c : a->controller->all_clips()) {
            if (!c) continue;
            const auto& cd = c->ensure_bindings();
            if (!cd || rt.clip_slots.count(c->instance_id)) continue;
            std::vector<int32_t> per;
            per.reserve(cd->bindings.size());
            for (size_t bi = 0; bi < cd->bindings.size(); bi++)
                per.push_back(bind_one(a, rt, *cd, bi, cd->bindings[bi], a->creation));
            rt.clip_slots.emplace(c->instance_id, std::move(per));
        }
        group_transform_trs_slots(rt);
    }

    register_cull_renderers(a->creation, rt.renderers);
    apply_prebound_defs(rt);

    static const bool trace = env_switch("RADICAL_ANIM_TRACE", false);
    if (trace) {
        size_t clips = 0, bindings = 0, bound = 0;
        if (rt.compiled_plan) {
            clips = rt.compiled_plan->clip_to_unique.size();
            for (const auto& kv : rt.compiled_plan->clip_to_unique)
                for (int32_t ui : kv.second) bindings++, bound += rt.compiled_unique_slots[size_t(ui)] >= 0;
        } else {
            clips = rt.clip_slots.size();
            for (const auto& kv : rt.clip_slots)
                for (int32_t si : kv.second) bindings++, bound += si >= 0;
        }
        RLOG("anim", "bound '%s' (%s): %zu clips, %zu of %zu bindings to %zu properties%s", a->name.c_str(),
             a->controller->name.c_str(), clips, bound, bindings, rt.slots.size(),
             rt.root_motion ? ", root motion" : "");
    }
}

// ---- public API ----------------------------------------------------------------------------------------------

void register_float_property(int32_t class_id, const char* attribute, FloatGetter get, FloatSetter set, bool pure,
                             uint8_t write_domain) {
    properties()[prop_key(class_id, crc32(attribute, std::strlen(attribute)))] = {get, set, 0, false, pure,
                                                                                  write_domain};
    g_registered_props_version.fetch_add(1, std::memory_order_release);
}

void register_float_field(int32_t class_id, const char* attribute, uint32_t byte_offset) {
    properties()[prop_key(class_id, crc32(attribute, std::strlen(attribute)))] = {nullptr, nullptr, byte_offset, true,
                                                                                  true, uint8_t(AnimWriteDomain::FloatField)};
    g_registered_props_version.fetch_add(1, std::memory_order_release);
}

}  // namespace radical::anim

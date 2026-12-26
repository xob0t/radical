// Unity legacy Animation and runtime AnimationClip authoring.
// State clocks, fades, queueing, layer normalization, and wrap rules belong to Animation,
// while binding, curve evaluation, and AnimationEvent delivery share the Animator infrastructure.
#include "animation/legacy.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <shared_mutex>
#include <unordered_map>

#include "animation/animator_internal.h"
#include "core/animation_curve.h"
#include "core/class_cache.h"
#include "core/unity_math.h"
#include "player/player.h"
#include "render/properties.h"
#include "scripting/managed.h"

namespace radical {

namespace anim {

struct RuntimeClipCurves {
    struct Key {
        float time = 0.0f;
        float v[4] = {0, 0, 0, 0};
        float in[4] = {0, 0, 0, 0};
        float out[4] = {0, 0, 0, 0};
    };
    struct Curve {
        std::string path;
        int32_t type_id = 0;
        uint8_t custom_type = kCustomNone;
        uint32_t attribute = 0;  // TransformAttr, encoded material prop, or crc32(prop)
        uint8_t channels = 1;    // 1, 3, or 4
        Il2CppClass* script_class = nullptr;
        std::vector<Key> keys;
    };
    std::vector<Curve> curves;
    std::vector<Event> events;
};

}  // namespace anim

namespace {

constexpr int kLoop = 2, kPingPong = 4, kClampForever = 8;
constexpr int kStopAll = 4;
constexpr int kQueuePlayNow = 2;

double current_sim_time() {
    return player::state.in_fixed_update ? player::state.fixed_time : player::state.time;
}

FieldInfo* tracked_pointer() {
    static auto* klass = managed::find_class("UnityEngine", "TrackedReference");
    static auto* field = klass ? il2cpp::il2cpp_class_get_field_from_name(klass, "m_Ptr") : nullptr;
    return field;
}

std::atomic<uint64_t> g_clip_data_version{1};
uint64_t next_clip_data_version() { return g_clip_data_version.fetch_add(1, std::memory_order_acq_rel); }

void on_legacy_game_object_activity_changed(GameObject* go) {
    if (!go || go->destroying || go->persistent_asset ||
        !go->has_activity_observer(GameObject::kObserverLegacyAnimation))
        return;
    const bool active = go->active_in_hierarchy();
    for (Component* c : go->components) {
        if (!c || c->class_id != ClassID::Animation || c->destroying || c->persistent_asset) continue;
        auto* a = static_cast<Animation*>(c);
        if (!active) {
            a->stop_all();
            a->started = false;
        } else if (a->enabled && !a->started) {
            a->started = true;
            if (a->play_automatically) a->play(a->default_state(), 0);
        }
    }
}

void ensure_legacy_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_legacy_game_object_activity_changed);
        return true;
    }();
    (void)installed;
}

const bool registered =
    (player::register_component_maker(
         "UnityEngine.Animation", []() -> Component* { return new Animation(); }, nullptr,
         [](Component*) { ensure_legacy_hooks(); }),
     true);

float ping_pong(float t) {
    return 1.0f - std::abs(1.0f - (t - 2.0f * std::floor(t * 0.5f)));
}

// ---- Runtime AnimationClip curve authoring helpers ----

void eval_hermite_val_deriv(float t0, float v0, float out0, float t1, float v1, float in1, float t,
                            float& out_val, float& out_deriv) {
    const float dt = t1 - t0;
    if (!(dt > 0.0f) || !std::isfinite(out0) || !std::isfinite(in1)) {
        out_val = v0;
        out_deriv = 0.0f;
        return;
    }
    const float slope = (v1 - v0) / dt;
    const float c = out0;
    const float b = (3.0f * slope - 2.0f * c - in1) / dt;
    const float a = (c + in1 - 2.0f * slope) / (dt * dt);
    const float x = t - t0;
    out_val = ((a * x + b) * x + c) * x + v0;
    out_deriv = (3.0f * a * x + 2.0f * b) * x + c;
}

void sample_vec_channel(const std::vector<anim::RuntimeClipCurves::Key>& keys, int ch, float t,
                        float& val, float& in_t, float& out_t) {
    if (keys.empty()) {
        val = in_t = out_t = 0.0f;
        return;
    }
    if (t <= keys.front().time) {
        val = keys.front().v[ch];
        in_t = out_t = (std::fabs(t - keys.front().time) <= 1e-6f) ? keys.front().out[ch] : 0.0f;
        if (std::fabs(t - keys.front().time) <= 1e-6f) in_t = keys.front().in[ch];
        return;
    }
    if (t >= keys.back().time) {
        val = keys.back().v[ch];
        in_t = out_t = (std::fabs(t - keys.back().time) <= 1e-6f) ? keys.back().in[ch] : 0.0f;
        if (std::fabs(t - keys.back().time) <= 1e-6f) out_t = keys.back().out[ch];
        return;
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        if (std::fabs(keys[i].time - t) <= 1e-6f) {
            val = keys[i].v[ch];
            in_t = keys[i].in[ch];
            out_t = keys[i].out[ch];
            return;
        }
        if (i + 1 < keys.size() && keys[i].time < t && t < keys[i + 1].time) {
            float d = 0.0f;
            eval_hermite_val_deriv(keys[i].time, keys[i].v[ch], keys[i].out[ch],
                                   keys[i + 1].time, keys[i + 1].v[ch], keys[i + 1].in[ch], t, val, d);
            in_t = out_t = d;
            return;
        }
    }
    val = keys.back().v[ch];
    in_t = out_t = 0.0f;
}

void sample_native_curve(const std::vector<NativeKeyframe>& keys, float t, float& val, float& in_t, float& out_t) {
    if (keys.empty()) {
        val = in_t = out_t = 0.0f;
        return;
    }
    if (t <= keys.front().time) {
        val = keys.front().value;
        if (std::fabs(t - keys.front().time) <= 1e-6f) {
            in_t = keys.front().in_tangent;
            out_t = keys.front().out_tangent;
        } else {
            in_t = out_t = 0.0f;
        }
        return;
    }
    if (t >= keys.back().time) {
        val = keys.back().value;
        if (std::fabs(t - keys.back().time) <= 1e-6f) {
            in_t = keys.back().in_tangent;
            out_t = keys.back().out_tangent;
        } else {
            in_t = out_t = 0.0f;
        }
        return;
    }
    for (size_t i = 0; i < keys.size(); ++i) {
        if (std::fabs(keys[i].time - t) <= 1e-6f) {
            val = keys[i].value;
            in_t = keys[i].in_tangent;
            out_t = keys[i].out_tangent;
            return;
        }
        if (i + 1 < keys.size() && keys[i].time < t && t < keys[i + 1].time) {
            float d = 0.0f;
            eval_hermite_val_deriv(keys[i].time, keys[i].value, keys[i].out_tangent,
                                   keys[i + 1].time, keys[i + 1].value, keys[i + 1].in_tangent, t, val, d);
            in_t = out_t = d;
            return;
        }
    }
    val = keys.back().value;
    in_t = out_t = 0.0f;
}

void merge_channel(anim::RuntimeClipCurves::Curve& dst, int ch, const std::vector<NativeKeyframe>& src) {
    if (src.empty()) return;
    if (dst.keys.empty()) {
        dst.keys.reserve(src.size());
        for (const NativeKeyframe& nk : src) {
            anim::RuntimeClipCurves::Key k;
            k.time = nk.time;
            k.v[ch] = nk.value;
            k.in[ch] = nk.in_tangent;
            k.out[ch] = nk.out_tangent;
            dst.keys.push_back(k);
        }
        return;
    }
    std::vector<float> times;
    times.reserve(dst.keys.size() + src.size());
    for (const auto& k : dst.keys) times.push_back(k.time);
    for (const auto& nk : src) times.push_back(nk.time);
    std::sort(times.begin(), times.end());
    std::vector<float> uniq;
    uniq.reserve(times.size());
    for (float t : times) {
        if (uniq.empty() || std::fabs(t - uniq.back()) > 1e-6f) uniq.push_back(t);
    }
    std::vector<anim::RuntimeClipCurves::Key> merged;
    merged.reserve(uniq.size());
    for (float t : uniq) {
        anim::RuntimeClipCurves::Key k;
        k.time = t;
        for (int c = 0; c < dst.channels; ++c) {
            if (c == ch) sample_native_curve(src, t, k.v[c], k.in[c], k.out[c]);
            else sample_vec_channel(dst.keys, c, t, k.v[c], k.in[c], k.out[c]);
        }
        merged.push_back(k);
    }
    dst.keys = std::move(merged);
}

void rebuild_clip_data(AnimationClip* clip) {
    if (!clip || !clip->runtime_curves) return;
    const auto& rc = *clip->runtime_curves;
    auto d = std::make_shared<anim::ClipData>();
    d->start = 0.0f;
    d->stop = 0.0f;
    d->loop_time = clip->legacy ? (clip->wrap_mode == kLoop) : clip->loop_time;
    d->seg_begin.push_back(0);
    bool has_any = false;
    float max_t = 0.0f;

    uint32_t next_curve = 0;
    for (const auto& curve : rc.curves) {
        if (curve.keys.empty()) continue;
        has_any = true;
        max_t = std::max(max_t, curve.keys.back().time);
        anim::Binding b;
        b.path = curve.path.empty() ? 0u : anim::crc32(curve.path);
        b.attribute = curve.attribute;
        b.type_id = curve.type_id;
        b.custom_type = curve.custom_type;
        b.curves = curve.channels;
        b.first_curve = next_curve;
        next_curve += b.curves;
        if (!clip->legacy && b.type_id == 4 && b.path == 0 && b.attribute == anim::kTransformPosition &&
            b.custom_type != anim::kCustomRectTransform) {
            d->has_root_curve = true;
            d->root_binding = int32_t(d->bindings.size());
        }
        d->bindings.push_back(b);
        d->binding_scripts.push_back(curve.script_class);
        d->binding_script_resolved.push_back(curve.script_class ? 1 : 0);

        for (unsigned ch = 0; ch < curve.channels; ++ch) {
            d->segs.push_back({-FLT_MAX, 0.0f, 0.0f, 0.0f, curve.keys.front().v[ch]});
            for (size_t i = 0; i < curve.keys.size(); ++i) {
                const auto& key = curve.keys[i];
                anim::Segment s{key.time, 0.0f, 0.0f, 0.0f, key.v[ch]};
                if (i + 1 < curve.keys.size()) {
                    const auto& nxt = curve.keys[i + 1];
                    const float dt = nxt.time - key.time;
                    if (dt > 0.0f && std::isfinite(key.out[ch]) && std::isfinite(nxt.in[ch])) {
                        const float slope = (nxt.v[ch] - s.d) / dt;
                        s.c = key.out[ch];
                        s.b = (3.0f * slope - 2.0f * s.c - nxt.in[ch]) / dt;
                        s.a = (s.c + nxt.in[ch] - 2.0f * slope) / (dt * dt);
                    }
                }
                d->segs.push_back(s);
            }
            d->seg_begin.push_back(uint32_t(d->segs.size()));
        }
    }
    d->streamed_count = d->continuous_streamed_count = next_curve;
    d->normalize_streamed_sentinels();

    d->events = rc.events;
    std::stable_sort(d->events.begin(), d->events.end(),
                     [](const anim::Event& a, const anim::Event& b) { return a.time < b.time; });
    for (const auto& ev : d->events) {
        has_any = true;
        max_t = std::max(max_t, ev.time);
    }

    // Unity's AnimationClip.length returns 1.0f when a clip is completely empty (no curves and no events).
    d->stop = has_any ? max_t : 1.0f;
    clip->length = d->stop;
    d->ensure_meta();
    clip->mark_mutated();
    clip->data = std::move(d);
    clip->sync_param_curve_hashes_from_data();
    clip->data_version = next_clip_data_version();
}

// Parse Transform property name (SetCurve). Returns true if it is a Transform vector/quat property.
bool parse_transform_prop(const std::string& prop, uint32_t& out_attr, uint8_t& out_channels, int& out_ch,
                          bool& out_whole_remove) {
    out_whole_remove = false;
    auto check_vec3 = [&](const char* base, uint32_t attr) -> bool {
        const size_t n = std::strlen(base);
        if (prop == base) {
            out_attr = attr;
            out_channels = 3;
            out_ch = -1;
            out_whole_remove = true;
            return true;
        }
        if (prop.size() == n + 2 && prop.compare(0, n, base) == 0 && prop[n] == '.') {
            const char c = prop[n + 1];
            if (c == 'x' || c == 'y' || c == 'z') {
                out_attr = attr;
                out_channels = 3;
                out_ch = (c == 'x') ? 0 : (c == 'y') ? 1 : 2;
                return true;
            }
        }
        return false;
    };
    auto check_quat = [&](const char* base) -> bool {
        const size_t n = std::strlen(base);
        if (prop == base) {
            out_attr = anim::kTransformRotation;
            out_channels = 4;
            out_ch = -1;
            out_whole_remove = true;
            return true;
        }
        if (prop.size() == n + 2 && prop.compare(0, n, base) == 0 && prop[n] == '.') {
            const char c = prop[n + 1];
            if (c == 'x' || c == 'y' || c == 'z' || c == 'w') {
                out_attr = anim::kTransformRotation;
                out_channels = 4;
                out_ch = (c == 'x') ? 0 : (c == 'y') ? 1 : (c == 'z') ? 2 : 3;
                return true;
            }
        }
        return false;
    };
    if (check_vec3("localPosition", anim::kTransformPosition) ||
        check_vec3("m_LocalPosition", anim::kTransformPosition))
        return true;
    if (check_vec3("localScale", anim::kTransformScale) || check_vec3("m_LocalScale", anim::kTransformScale))
        return true;
    if (check_quat("localRotation") || check_quat("m_LocalRotation")) return true;
    if (check_vec3("localEulerAnglesRaw", anim::kTransformEuler) ||
        check_vec3("localEulerAngles", anim::kTransformEuler) ||
        check_vec3("localEulerAnglesBaked", anim::kTransformEuler) ||
        check_vec3("m_LocalEulerAngles", anim::kTransformEuler))
        return true;
    return false;
}

bool parse_material_prop(const std::string& prop, uint32_t& out_attr) {
    if (prop.compare(0, 9, "material.") != 0) return false;
    std::string rest = prop.substr(9);
    uint32_t top = 8u;  // scalar float
    if (rest.size() > 2 && rest[rest.size() - 2] == '.') {
        const char c = rest.back();
        if (c == 'r' || c == 'x') { top = 0u; rest.resize(rest.size() - 2); }
        else if (c == 'g' || c == 'y') { top = 1u; rest.resize(rest.size() - 2); }
        else if (c == 'b' || c == 'z') { top = 2u; rest.resize(rest.size() - 2); }
        else if (c == 'a' || c == 'w') { top = 3u; rest.resize(rest.size() - 2); }
    }
    out_attr = (top << 28) | (anim::crc32(rest) & 0x0fffffffu);
    return true;
}

void ensure_runtime_curves(AnimationClip* clip) {
    if (clip->runtime_curves) return;
    clip->runtime_curves = std::make_shared<anim::RuntimeClipCurves>();
    const auto& cd = clip->ensure_bindings();
    if (cd) clip->runtime_curves->events = cd->events;
}

// ---- Legacy pose evaluation & mixing ----

bool slot_allowed_by_mixing(const AnimationState* s, const anim::Slot& slot, Object* target) {
    if (s->mixing_transforms.empty()) return true;
    if (!target) return false;
    Transform* tr = nullptr;
    if (slot.kind == anim::Kind::Active) tr = static_cast<GameObject*>(target)->transform();
    else if (slot.kind <= anim::Kind::Scale || slot.kind == anim::Kind::Root) tr = static_cast<Transform*>(target);
    else if (GameObject* go = static_cast<Component*>(target)->game_object) tr = go->transform();
    if (!tr) return false;
    for (const auto& mt : s->mixing_transforms) {
        auto* mix = fast_object_cast<Transform>(find_object(mt.transform_id));
        if (!mix || mix->destroying) continue;
        if (tr == mix) return true;
        if (mt.recursive && tr->is_child_of(mix)) return true;
    }
    return false;
}

void queue_events(const Animation* a, AnimationState* s, AnimationClip* clip, float from, float to, int wrap, bool fresh,
                  std::vector<anim::PendingEvent>& events) {
    const auto& cd = clip->ensure_bindings();
    if (from == to || !cd || cd->events.empty()) return;
    const size_t before = events.size();
    anim::Contribution c{clip, cd.get(), 1, from, to, fresh, wrap == kLoop, clip->length, 0, 0, false};
    if (wrap != kPingPong) {
        anim::collect_events(a, c, events);
    } else {
        // Split at each turnaround. A key on the boundary belongs to the arriving leg.
        for (int i = 0; i < 5 && from != to; ++i) {
            const float end = from < to ? std::min(to, std::floor(from) + 1.0f) : std::max(to, std::ceil(from) - 1.0f);
            c.prev_nt = ping_pong(from);
            c.nt = ping_pong(end);
            anim::collect_events(a, c, events);
            c.fresh = false;
            from = end;
        }
    }
    for (size_t i = before; i < events.size(); ++i) events[i].legacy_state_name = s->name;
}

struct LegacySampleEntry {
    AnimationState* state = nullptr;
    AnimationClip* clip = nullptr;
    float time = 0.0f;
    float weight = 0.0f;
    int32_t layer = 0;
    bool additive = false;
};

void apply_legacy_pose(Component* owner, GameObject* root_go, const std::shared_ptr<anim::TimelineRuntime>& pose,
                       const std::vector<LegacySampleEntry>& samples) {
    if (!root_go || samples.empty()) return;
    Transform* root = root_go->transform();
    if (!root) return;

    const auto hold = pose;
    anim::TimelineRuntime* tl = hold.get();
    if (!tl || tl->rt.evaluating) return;
    anim::AnimatorRuntime& rt = tl->rt;
    const int32_t owner_id = owner ? owner->instance_id : 0;
    const int32_t root_go_id = root_go->instance_id;
    auto still_alive = [&]() {
        if (owner_id && find_object(owner_id) != owner) return false;
        return find_object(root_go_id) == root_go;
    };

    anim::EvaluatingScope scope(&rt);

    // Refresh hierarchy paths if unbound or hierarchy changed.
    if (!rt.bound || rt.bound_root_id != root->instance_id ||
        rt.bound_root_version != root->subtree_structure_version) {
        rt.bound = true;
        rt.root_motion = false;
        rt.slot_keys_built = true;
        rt.bound_root_id = root->instance_id;
        rt.bound_root_version = root->subtree_structure_version;
        rt.paths.clear();
        anim::collect_paths_full(root, 0xffffffffu, false, rt.paths, 0);
        rt.paths_full = true;
        rt.clip_slots.clear();
        rt.fast_clip_maps.clear();
        tl->legacy_clip_versions.clear();
    }

    // Track monotonic data_version per clip instance_id so runtime SetCurve/ClearCurves immediately rebind
    // slots without any raw ClipData* ABA hazard.
    auto resolve_clip_slots = [&](const AnimationClip* clip) -> const std::vector<int32_t>& {
        const anim::ClipData* cur_data = clip->data.get();
        auto cs = rt.clip_slots.find(clip->instance_id);
        auto vit = tl->legacy_clip_versions.find(clip->instance_id);
        if (cs == rt.clip_slots.end() || vit == tl->legacy_clip_versions.end() || vit->second != clip->data_version) {
            std::vector<int32_t> per;
            per.reserve(cur_data->bindings.size());
            // bind_one needs a Component* whose game_object is root_go.
            Component* bind_owner = owner ? owner : static_cast<Component*>(root);
            for (size_t bi = 0; bi < cur_data->bindings.size(); ++bi)
                per.push_back(anim::bind_one(bind_owner, rt, *cur_data, bi, cur_data->bindings[bi], 0));
            tl->legacy_clip_versions.insert_or_assign(clip->instance_id, clip->data_version);
            cs = rt.clip_slots.insert_or_assign(clip->instance_id, std::move(per)).first;
        }
        return cs->second;
    };

    // Split samples into Blend (grouped by descending layer) and Additive (ascending layer).
    std::vector<const LegacySampleEntry*> blend_samples;
    std::vector<const LegacySampleEntry*> add_samples;
    for (const auto& se : samples) {
        if (!se.clip || se.clip->destroying || !se.clip->data || se.clip->data->bindings.empty()) continue;
        if (!(se.weight > 0.0f)) continue;
        if (se.additive) add_samples.push_back(&se);
        else blend_samples.push_back(&se);
    }

    // Bind all referenced clips upfront so rt.slots won't reallocate mid-accumulation.
    for (const auto* se : blend_samples) resolve_clip_slots(se->clip);
    for (const auto* se : add_samples) resolve_clip_slots(se->clip);

    const size_t nslots = rt.slots.size();
    if (nslots == 0) return;

    struct LegacySlotAccum {
        bool has_blend = false;
        bool has_add = false;
        float remaining = 1.0f;
        float blend_w = 0.0f;
        float blend_acc[4] = {0, 0, 0, 0};
        int32_t blend_obj = 0;
        float blend_obj_w = -1.0f;

        // Per-layer scratch
        uint32_t layer_stamp = 0;
        float lw = 0.0f;
        float lacc[4] = {0, 0, 0, 0};
        int32_t lobj = 0;
        float lobj_w = -1.0f;

        // Final output
        float out[4] = {0, 0, 0, 0};
        int32_t out_obj = 0;
    };
    std::vector<LegacySlotAccum> acc(nslots);
    std::vector<float>& values = scope.scratch->values;
    std::vector<float>& refs = scope.scratch->ref_values;
    std::vector<int32_t>& touched = scope.scratch->touched;

    // 1. Blend layers: walk from HIGHEST layer down to LOWEST layer.
    //    Each layer L takes up to `remaining` weight per slot; after all Blend layers,
    //    total Blend weight `1 - remaining` is normalized to 1.0 (matching Unity Legacy Animation).
    if (!blend_samples.empty()) {
        std::stable_sort(blend_samples.begin(), blend_samples.end(),
                         [](const LegacySampleEntry* a, const LegacySampleEntry* b) { return a->layer > b->layer; });
        uint32_t lstamp = 0;
        size_t idx = 0;
        while (idx < blend_samples.size()) {
            const int32_t cur_layer = blend_samples[idx]->layer;
            ++lstamp;
            touched.clear();
            while (idx < blend_samples.size() && blend_samples[idx]->layer == cur_layer) {
                const LegacySampleEntry* se = blend_samples[idx++];
                const anim::ClipData& d = *se->clip->data;
                const auto& slot_map = rt.clip_slots[se->clip->instance_id];
                values.resize(d.curve_count());
                d.sample(se->time, values.data());
                const float phase = d.loop_phase(se->time);
                for (size_t bi = 0; bi < d.bindings.size() && bi < slot_map.size(); ++bi) {
                    const int32_t si = slot_map[bi];
                    if (si < 0 || size_t(si) >= nslots) continue;
                    const anim::Slot& s = rt.slots[size_t(si)];
                    if (s.kind == anim::Kind::Root || s.retired) continue;
                    Object* target = anim::slot_target(s);
                    if (se->state && !slot_allowed_by_mixing(se->state, s, target)) continue;
                    const anim::Binding& b = d.bindings[bi];
                    float v[4] = {0, 0, 0, 0};
                    int32_t obj = 0;
                    if (b.is_pptr) {
                        Object* o = d.resolve_pptr(int32_t(std::lround(values[b.first_curve])));
                        obj = o ? o->instance_id : 0;
                    } else if (b.type_id == 4 && b.attribute == anim::kTransformEuler && s.kind == anim::Kind::Rotation) {
                        const Quaternion q = anim::euler_to_quat(b.custom_type, values[b.first_curve], values[b.first_curve + 1],
                                                                 values[b.first_curve + 2]);
                        v[0] = q.x; v[1] = q.y; v[2] = q.z; v[3] = q.w;
                    } else {
                        for (int k = 0; k < b.curves && k < 4; ++k) v[k] = values[b.first_curve + uint32_t(k)];
                        if (s.kind == anim::Kind::Rotation) anim::normalize_quat(v);
                    }
                    if (phase && !s.discrete) d.apply_loop_pose(bi, phase, v);

                    LegacySlotAccum& sa = acc[size_t(si)];
                    if (sa.layer_stamp != lstamp) {
                        sa.layer_stamp = lstamp;
                        sa.lw = 0.0f;
                        sa.lacc[0] = sa.lacc[1] = sa.lacc[2] = sa.lacc[3] = 0.0f;
                        sa.lobj = 0;
                        sa.lobj_w = -1.0f;
                        touched.push_back(si);
                    }
                    if (b.is_pptr || s.discrete) {
                        if (se->weight > sa.lobj_w) {
                            sa.lobj_w = se->weight;
                            sa.lobj = obj;
                            std::memcpy(sa.lacc, v, sizeof(float) * s.width);
                        }
                        sa.lw += se->weight;
                    } else if (s.kind == anim::Kind::Rotation && sa.lw > 0.0f) {
                        const float dot = sa.lacc[0] * v[0] + sa.lacc[1] * v[1] + sa.lacc[2] * v[2] + sa.lacc[3] * v[3];
                        const float sign = dot < 0.0f ? -1.0f : 1.0f;
                        for (int k = 0; k < 4; ++k) sa.lacc[k] += sign * se->weight * v[k];
                        sa.lw += se->weight;
                    } else {
                        for (int k = 0; k < s.width; ++k) sa.lacc[k] += se->weight * v[k];
                        sa.lw += se->weight;
                    }
                }
            }
            for (int32_t si : touched) {
                const anim::Slot& s = rt.slots[size_t(si)];
                LegacySlotAccum& sa = acc[size_t(si)];
                if (!(sa.lw > 0.0f) || !(sa.remaining > 0.0f)) continue;
                const float take = std::min(sa.remaining, sa.lw);
                sa.remaining -= take;
                sa.has_blend = true;
                if (s.discrete) {
                    if (take > sa.blend_obj_w) {
                        sa.blend_obj_w = take;
                        sa.blend_obj = sa.lobj;
                        std::memcpy(sa.blend_acc, sa.lacc, sizeof(float) * s.width);
                    }
                    sa.blend_w += take;
                } else {
                    float lv[4];
                    for (int k = 0; k < 4; ++k) lv[k] = sa.lacc[k] / sa.lw;
                    if (s.kind == anim::Kind::Rotation) {
                        anim::normalize_quat(lv);
                        const float sign = (sa.blend_w > 0.0f &&
                                            (sa.blend_acc[0] * lv[0] + sa.blend_acc[1] * lv[1] +
                                             sa.blend_acc[2] * lv[2] + sa.blend_acc[3] * lv[3]) < 0.0f)
                                               ? -1.0f
                                               : 1.0f;
                        for (int k = 0; k < 4; ++k) sa.blend_acc[k] += sign * take * lv[k];
                    } else {
                        for (int k = 0; k < s.width; ++k) sa.blend_acc[k] += take * lv[k];
                    }
                    sa.blend_w += take;
                }
            }
        }
    }

    // Finalize normalized Blend base pose into sa.out.
    for (size_t si = 0; si < nslots; ++si) {
        LegacySlotAccum& sa = acc[si];
        if (!sa.has_blend || !(sa.blend_w > 0.0f)) continue;
        const anim::Slot& s = rt.slots[si];
        if (s.discrete) {
            std::memcpy(sa.out, sa.blend_acc, sizeof(float) * s.width);
            sa.out_obj = sa.blend_obj;
        } else {
            for (int k = 0; k < s.width; ++k) sa.out[k] = sa.blend_acc[k] / sa.blend_w;
            if (s.kind == anim::Kind::Rotation) anim::normalize_quat(sa.out);
        }
    }

    // 2. Additive samples: applied sequentially in ascending layer order on top of Blend base (or live scene value).
    if (!add_samples.empty()) {
        std::stable_sort(add_samples.begin(), add_samples.end(),
                         [](const LegacySampleEntry* a, const LegacySampleEntry* b) { return a->layer < b->layer; });
        for (const LegacySampleEntry* se : add_samples) {
            const anim::ClipData& d = *se->clip->data;
            const auto& slot_map = rt.clip_slots[se->clip->instance_id];
            values.resize(d.curve_count());
            refs.resize(d.curve_count());
            d.sample(se->time, values.data());
            d.sample(0.0f, refs.data());
            const float phase = d.loop_phase(se->time);
            for (size_t bi = 0; bi < d.bindings.size() && bi < slot_map.size(); ++bi) {
                const int32_t si = slot_map[bi];
                if (si < 0 || size_t(si) >= nslots) continue;
                const anim::Slot& s = rt.slots[size_t(si)];
                if (s.kind == anim::Kind::Root || s.retired || s.discrete) continue;
                Object* target = anim::slot_target(s);
                if (!target) continue;
                if (se->state && !slot_allowed_by_mixing(se->state, s, target)) continue;
                const anim::Binding& b = d.bindings[bi];
                float v[4] = {0, 0, 0, 0};
                float ref[4] = {0, 0, 0, 0};
                if (b.type_id == 4 && b.attribute == anim::kTransformEuler && s.kind == anim::Kind::Rotation) {
                    const Quaternion q = anim::euler_to_quat(b.custom_type, values[b.first_curve], values[b.first_curve + 1],
                                                             values[b.first_curve + 2]);
                    v[0] = q.x; v[1] = q.y; v[2] = q.z; v[3] = q.w;
                    const Quaternion rq = anim::euler_to_quat(b.custom_type, refs[b.first_curve], refs[b.first_curve + 1],
                                                              refs[b.first_curve + 2]);
                    ref[0] = rq.x; ref[1] = rq.y; ref[2] = rq.z; ref[3] = rq.w;
                } else {
                    for (int k = 0; k < b.curves && k < 4; ++k) {
                        v[k] = values[b.first_curve + uint32_t(k)];
                        ref[k] = refs[b.first_curve + uint32_t(k)];
                    }
                    if (s.kind == anim::Kind::Rotation) {
                        anim::normalize_quat(v);
                        anim::normalize_quat(ref);
                    }
                }
                if (phase) d.apply_loop_pose(bi, phase, v);

                LegacySlotAccum& sa = acc[size_t(si)];
                if (!sa.has_blend && !sa.has_add) {
                    anim::read_slot(s, target, sa.out, &sa.out_obj);
                }
                sa.has_add = true;
                if (s.kind == anim::Kind::Rotation) {
                    float res[4];
                    anim::add_relative_rotation(res, sa.out, v, ref, se->weight);
                    std::memcpy(sa.out, res, sizeof res);
                } else {
                    for (int k = 0; k < s.width; ++k) sa.out[k] += (v[k] - ref[k]) * se->weight;
                }
            }
        }
    }

    // 3. Write touched slots to the scene.
    std::vector<int32_t>& applied_scripts = scope.scratch->applied_scripts;
    applied_scripts.clear();
    for (size_t si = 0; si < nslots; ++si) {
        const LegacySlotAccum& sa = acc[si];
        if (!sa.has_blend && !sa.has_add) continue;
        const anim::Slot& s = rt.slots[si];
        if (s.kind == anim::Kind::Root || s.retired) continue;
        Object* o = anim::slot_target(s);
        if (!o) continue;
        const anim::Kind kind = s.kind;
        const anim::Property* prop = s.prop;
        const int32_t target_id = s.target;
        const bool changed = anim::write_slot(s, o, sa.out, sa.out_obj);
        if (changed) {
            if (kind == anim::Kind::ManagedValue || kind == anim::Kind::ManagedObject)
                applied_scripts.push_back(target_id);
            if (anim::slot_may_run_scripts(kind, prop) && !still_alive()) return;
        }
    }
    if (!applied_scripts.empty()) {
        if (applied_scripts.size() > 1) {
            std::sort(applied_scripts.begin(), applied_scripts.end());
            applied_scripts.erase(std::unique(applied_scripts.begin(), applied_scripts.end()), applied_scripts.end());
        }
        for (int32_t sid : applied_scripts) {
            Object* o = find_object(sid);
            Il2CppObject* w = o ? managed::bound_wrapper(o) : nullptr;
            const MethodInfo* m = w ? anim::cached_on_did_apply(o->managed_class.load()) : nullptr;
            if (m) {
                managed::invoke(m, w, nullptr, "OnDidApplyAnimationProperties");
                if (!still_alive()) return;
            }
        }
    }
}

}  // namespace

// ---- AnimationClip runtime methods ----

bool AnimationClip::set_curve(const std::string& path, int32_t type_id, Il2CppClass* script_class,
                              const std::string& prop, const NativeAnimationCurve* curve) {
    if (!legacy) return false;
    ensure_runtime_curves(this);
    auto& rc = *runtime_curves;

    uint32_t attr = 0;
    uint8_t channels = 1;
    uint8_t custom_type = anim::kCustomNone;
    int ch = 0;
    bool whole_remove = false;

    if (type_id == 4 || type_id == 224) {
        if (parse_transform_prop(prop, attr, channels, ch, whole_remove)) {
            type_id = 4;
            custom_type = anim::kCustomTransform;
        } else {
            attr = anim::crc32(prop);
        }
    } else if (parse_material_prop(prop, attr)) {
        custom_type = anim::kCustomRendererMaterial;
    } else {
        attr = anim::crc32(prop);
    }

    auto find_curve = [&]() {
        return std::find_if(rc.curves.begin(), rc.curves.end(), [&](const anim::RuntimeClipCurves::Curve& c) {
            return c.path == path && c.type_id == type_id && c.custom_type == custom_type &&
                   c.attribute == attr && c.script_class == script_class;
        });
    };

    if (!curve) {
        auto it = find_curve();
        if (it != rc.curves.end()) {
            rc.curves.erase(it);
            rebuild_clip_data(this);
        }
        return true;
    }

    if (whole_remove) return false;

    std::vector<NativeKeyframe> keys;
    {
        std::shared_lock<NativeAnimationCurve::Mutex> lock(curve->mutex);
        keys = curve->keys;
    }
    if (keys.empty()) return true;

    auto it = find_curve();
    if (it == rc.curves.end()) {
        anim::RuntimeClipCurves::Curve c;
        c.path = path;
        c.type_id = type_id;
        c.custom_type = custom_type;
        c.attribute = attr;
        c.channels = channels;
        c.script_class = script_class;
        merge_channel(c, ch, keys);
        rc.curves.push_back(std::move(c));
    } else if (channels == 1) {
        it->keys.clear();
        merge_channel(*it, 0, keys);
    } else {
        merge_channel(*it, ch, keys);
    }
    rebuild_clip_data(this);
    return true;
}

void AnimationClip::clear_curves() {
    if (!legacy) return;
    ensure_runtime_curves(this);
    runtime_curves->curves.clear();
    rebuild_clip_data(this);
}

void AnimationClip::ensure_quaternion_continuity() {
    if (!legacy || !runtime_curves) return;
    bool changed = false;
    for (auto& curve : runtime_curves->curves) {
        if (curve.type_id != 4 || curve.attribute != anim::kTransformRotation || curve.channels != 4) continue;
        const size_t n = curve.keys.size();
        if (n < 2) continue;
        for (size_t i = 1; i < n; ++i) {
            const float* prev = curve.keys[i - 1].v;
            float* cur = curve.keys[i].v;
            const float dot = prev[0] * cur[0] + prev[1] * cur[1] + prev[2] * cur[2] + prev[3] * cur[3];
            if (dot < 0.0f) {
                for (int k = 0; k < 4; ++k) {
                    cur[k] = -cur[k];
                    curve.keys[i].in[k] = -curve.keys[i].in[k];
                    curve.keys[i].out[k] = -curve.keys[i].out[k];
                }
            }
        }
        // Unity always recomputes quaternion curve tangents in EnsureQuaternionContinuity (even when no flip occurs),
        // using endpoint secants and the unweighted average of adjacent one-sided secants at interior keys.
        for (size_t i = 0; i < n; ++i) {
            for (int k = 0; k < 4; ++k) {
                float slope = 0.0f;
                if (i == 0) {
                    const float dt = curve.keys[1].time - curve.keys[0].time;
                    slope = dt > 0.0f ? (curve.keys[1].v[k] - curve.keys[0].v[k]) / dt : 0.0f;
                } else if (i + 1 == n) {
                    const float dt = curve.keys[i].time - curve.keys[i - 1].time;
                    slope = dt > 0.0f ? (curve.keys[i].v[k] - curve.keys[i - 1].v[k]) / dt : 0.0f;
                } else {
                    const float dt0 = curve.keys[i].time - curve.keys[i - 1].time;
                    const float dt1 = curve.keys[i + 1].time - curve.keys[i].time;
                    const float s0 = dt0 > 0.0f ? (curve.keys[i].v[k] - curve.keys[i - 1].v[k]) / dt0 : 0.0f;
                    const float s1 = dt1 > 0.0f ? (curve.keys[i + 1].v[k] - curve.keys[i].v[k]) / dt1 : 0.0f;
                    slope = 0.5f * (s0 + s1);
                }
                curve.keys[i].in[k] = slope;
                curve.keys[i].out[k] = slope;
            }
        }
        changed = true;
    }
    if (changed) rebuild_clip_data(this);
}

std::shared_ptr<anim::ClipData> clone_clip_data_with_events(const anim::ClipData& src,
                                                            const std::vector<anim::Event>& events) {
    auto d = std::make_shared<anim::ClipData>();
    d->start = src.start;
    d->stop = src.stop;
    d->loop_time = src.loop_time;
    d->loop_blend = src.loop_blend;
    d->streamed_count = src.streamed_count;
    d->continuous_streamed_count = src.continuous_streamed_count;
    d->streamed_branchless = src.streamed_branchless;
    d->seg_begin = src.seg_begin;
    d->segs = src.segs;
    d->normalize_streamed_sentinels();
    d->dense_count = src.dense_count;
    d->dense_frames = src.dense_frames;
    d->dense_rate = src.dense_rate;
    d->dense_begin = src.dense_begin;
    d->dense = src.dense;
    d->constants = src.constants;
    d->bindings = src.bindings;
    d->events = events;
    d->loop_deltas = src.loop_deltas;
    d->has_root_curve = src.has_root_curve;
    d->extracted_root_curves = src.extracted_root_curves;
    d->root_binding = src.root_binding;
    d->file = src.file;
    d->pptrs = src.pptrs;
    d->pptr_ids.assign(d->pptrs.size(), 0);
    d->pptr_resolved.assign(d->pptrs.size(), 0);
    {
        std::lock_guard<platform::Mutex> lock(src.resolve_mutex);
        d->binding_scripts = src.binding_scripts;
        d->binding_script_resolved = src.binding_script_resolved;
    }
    d->ensure_meta();
    return d;
}

void AnimationClip::add_event(anim::Event ev) {
    ensure_runtime_curves(this);
    runtime_curves->events.push_back(std::move(ev));
    std::stable_sort(runtime_curves->events.begin(), runtime_curves->events.end(),
                     [](const anim::Event& a, const anim::Event& b) { return a.time < b.time; });
    has_events = !runtime_curves->events.empty();
    const auto& cur = ensure_curves();
    if (!runtime_curves->curves.empty() || !cur || cur->bindings.empty()) {
        rebuild_clip_data(this);
    } else {
        mark_mutated();
        data = clone_clip_data_with_events(*cur, runtime_curves->events);
        sync_param_curve_hashes_from_data();
        data_version = next_clip_data_version();
    }
}

void AnimationClip::set_events(std::vector<anim::Event> events) {
    ensure_runtime_curves(this);
    std::stable_sort(events.begin(), events.end(),
                     [](const anim::Event& a, const anim::Event& b) { return a.time < b.time; });
    runtime_curves->events = std::move(events);
    has_events = !runtime_curves->events.empty();
    const auto& cur = ensure_curves();
    if (!runtime_curves->curves.empty() || !cur || cur->bindings.empty()) {
        rebuild_clip_data(this);
    } else {
        mark_mutated();
        data = clone_clip_data_with_events(*cur, runtime_curves->events);
        sync_param_curve_hashes_from_data();
        data_version = next_clip_data_version();
    }
}

AnimationClip* AnimationClip::clone_clip(const std::string& new_name, int32_t first_frame, int32_t last_frame,
                                         bool add_loop_frame) const {
    auto* c = new AnimationClip();
    c->managed_class = managed::find_class("UnityEngine", "AnimationClip");
    c->name = new_name;
    c->legacy = legacy;
    c->wrap_mode = wrap_mode;
    c->sample_rate = sample_rate > 0.0f ? sample_rate : 60.0f;
    c->loop_time = loop_time;
    c->runtime_created = true;
    c->local_bounds_center = local_bounds_center;
    c->local_bounds_extents = local_bounds_extents;

    const auto& src_data = ensure_curves();
    const bool has_range = (first_frame != INT32_MIN || last_frame != INT32_MAX) && last_frame >= first_frame;
    if (!has_range) {
        c->length = length;
        c->start_time = start_time;
        c->stop_time = stop_time;
        c->has_pptr_curves = has_pptr_curves;
        c->has_events = has_events;
        c->data = src_data;
        c->sync_param_curve_hashes_from_data();
        if (runtime_curves) c->runtime_curves = std::make_shared<anim::RuntimeClipCurves>(*runtime_curves);
        return c;
    }

    const float fps = c->sample_rate;
    const float t0 = float(first_frame) / fps;
    const float t1 = float(last_frame) / fps;
    const float dur = std::max(0.0f, t1 - t0);
    const float loop_dt = 1.0f / fps;

    if (runtime_curves) {
        auto rc = std::make_shared<anim::RuntimeClipCurves>();
        for (const auto& sc : runtime_curves->curves) {
            if (sc.keys.empty()) continue;
            anim::RuntimeClipCurves::Curve dc;
            dc.path = sc.path;
            dc.type_id = sc.type_id;
            dc.custom_type = sc.custom_type;
            dc.attribute = sc.attribute;
            dc.channels = sc.channels;
            dc.script_class = sc.script_class;

            auto make_key_at = [&](float src_t, float dst_t) {
                anim::RuntimeClipCurves::Key k;
                k.time = dst_t;
                for (int ch = 0; ch < sc.channels; ++ch)
                    sample_vec_channel(sc.keys, ch, src_t, k.v[ch], k.in[ch], k.out[ch]);
                return k;
            };
            dc.keys.push_back(make_key_at(t0, 0.0f));
            for (const auto& sk : sc.keys) {
                if (sk.time > t0 + 1e-6f && sk.time < t1 - 1e-6f) {
                    auto k = sk;
                    k.time = sk.time - t0;
                    dc.keys.push_back(k);
                }
            }
            if (dur > 0.0f) dc.keys.push_back(make_key_at(t1, dur));
            if (add_loop_frame) {
                anim::RuntimeClipCurves::Key lk = dc.keys.front();
                lk.time = dur + loop_dt;
                // Linear segment from end back to start frame over 1/fps.
                auto& prev = dc.keys.back();
                for (int ch = 0; ch < sc.channels; ++ch) {
                    const float slope = (lk.v[ch] - prev.v[ch]) / loop_dt;
                    prev.out[ch] = slope;
                    lk.in[ch] = slope;
                    lk.out[ch] = 0.0f;
                }
                dc.keys.push_back(lk);
            }
            rc->curves.push_back(std::move(dc));
        }
        for (const auto& ev : runtime_curves->events) {
            if (ev.time >= t0 - 1e-6f && ev.time <= t1 + 1e-6f) {
                anim::Event e = ev;
                e.time = std::clamp(ev.time - t0, 0.0f, dur);
                rc->events.push_back(std::move(e));
            }
        }
        c->runtime_curves = std::move(rc);
        rebuild_clip_data(c);
        return c;
    }

    // Fallback for serialized clips without runtime_curves: resample into dense ClipData.
    if (data && !data->bindings.empty()) {
        const int64_t max_frame =
            (length > 0.0f && fps > 0.0f) ? int64_t(std::ceil(double(length) * double(fps))) : 0;
        const int64_t ff = std::clamp<int64_t>(int64_t(first_frame), 0, max_frame);
        const int64_t lf = std::clamp<int64_t>(int64_t(last_frame), ff, max_frame);
        const uint32_t curves = data->curve_count();
        constexpr int64_t kMaxDenseSamples = 1 << 20;
        const int64_t max_frames = curves > 0 ? std::max<int64_t>(1, kMaxDenseSamples / int64_t(curves)) : 1;
        const int64_t raw_frames = (lf - ff) + 1 + (add_loop_frame ? 1 : 0);
        const int32_t frames = int32_t(std::clamp<int64_t>(raw_frames, 1, max_frames));
        const float clamped_t0 = float(double(ff) / double(fps));
        const float clamped_t1 = float(double(lf) / double(fps));
        const float clamped_dur = std::max(0.0f, clamped_t1 - clamped_t0);

        auto d = std::make_shared<anim::ClipData>();
        d->bindings = data->bindings;
        d->extracted_root_curves = data->extracted_root_curves;
        d->pptrs = data->pptrs;
        d->file = data->file;
        d->pptr_ids.assign(d->pptrs.size(), 0);
        d->pptr_resolved.assign(d->pptrs.size(), 0);
        d->binding_scripts = data->binding_scripts;
        d->binding_script_resolved = data->binding_script_resolved;
        d->dense_count = curves;
        d->dense_frames = frames;
        d->dense_rate = fps;
        d->dense_begin = 0.0f;
        d->dense.resize(size_t(frames) * curves);
        for (int32_t f = 0; f < frames; ++f) {
            const float sample_t =
                (add_loop_frame && f == frames - 1) ? clamped_t0 : (clamped_t0 + float(double(f) / double(fps)));
            data->sample(sample_t, d->dense.data() + size_t(f) * curves);
        }
        for (const auto& ev : data->events) {
            if (ev.time >= clamped_t0 - 1e-6f && ev.time <= clamped_t1 + 1e-6f) {
                anim::Event e = ev;
                e.time = std::clamp(ev.time - clamped_t0, 0.0f, clamped_dur);
                d->events.push_back(std::move(e));
            }
        }
        d->start = 0.0f;
        d->stop = clamped_dur + (add_loop_frame ? loop_dt : 0.0f);
        d->normalize_streamed_sentinels();
        d->ensure_meta();
        c->length = d->stop;
        c->start_time = d->start;
        c->stop_time = d->stop;
        c->has_pptr_curves = !d->pptrs.empty();
        c->has_events = !d->events.empty();
        c->data = std::move(d);
        c->sync_param_curve_hashes_from_data();
        c->data_version = next_clip_data_version();
    } else {
        c->length = dur + (add_loop_frame ? loop_dt : 0.0f);
        c->param_curve_hashes_loaded = true;
    }
    return c;
}

void AnimationClip::sample_animation(GameObject* go, float time, int32_t wrap) const {
    if (!go || go->destroying) return;
    const auto& cd = ensure_curves();
    if (!cd || cd->bindings.empty()) return;
    float sample_t = time;
    if (length > 0.0f) {
        float nt = time / length;
        if (wrap == kLoop) nt -= std::floor(nt);
        else if (wrap == kPingPong) nt = ping_pong(nt);
        else nt = std::clamp(nt, 0.0f, 1.0f);
        sample_t = nt * length;
    } else {
        sample_t = 0.0f;
    }
    auto tmp_pose = std::make_shared<anim::TimelineRuntime>();
    std::vector<LegacySampleEntry> samples;
    samples.push_back({nullptr, const_cast<AnimationClip*>(this), sample_t, 1.0f, 0, false});
    apply_legacy_pose(nullptr, go, tmp_pose, samples);
}

// ---- AnimationState ----

void AnimationState::set_enabled(bool v) {
    if (v && !enabled) {
        entering = true;
        last_global_time = current_sim_time();
        has_global_time = true;
    } else if (!v) {
        fading = false;
        stop_when_faded_out = false;
        pending_fade_stop = false;
        has_global_time = false;
    }
    enabled = v;
}

void AnimationState::add_mixing_transform(Transform* mix, bool recursive) {
    if (!mix || mix->destroying) return;
    for (auto& mt : mixing_transforms) {
        if (mt.transform_id == mix->instance_id) {
            mt.recursive = recursive;
            return;
        }
    }
    mixing_transforms.push_back({mix->instance_id, recursive});
}

void AnimationState::remove_mixing_transform(Transform* mix) {
    if (!mix) return;
    mixing_transforms.erase(
        std::remove_if(mixing_transforms.begin(), mixing_transforms.end(),
                       [&](const MixingTransform& mt) { return mt.transform_id == mix->instance_id; }),
        mixing_transforms.end());
}

Il2CppObject* AnimationState::wrapper() {
    if (handle) return il2cpp::il2cpp_gchandle_get_target(handle);
    auto* klass = managed::find_class("UnityEngine", "AnimationState");
    if (!klass || !tracked_pointer()) return nullptr;
    auto* obj = il2cpp::il2cpp_object_new(klass);
    if (!obj) return nullptr;
    handle = il2cpp::il2cpp_gchandle_new(obj, false);
    if (!handle) return nullptr;
    auto* ptr = this;
    il2cpp::il2cpp_field_set_value(obj, tracked_pointer(), &ptr);
    return obj;
}

void AnimationState::release_wrapper() {
    if (!handle) return;
    auto* obj = il2cpp::il2cpp_gchandle_get_target(handle);
    intptr_t zero = 0;
    if (obj) il2cpp::il2cpp_field_set_value(obj, tracked_pointer(), &zero);
    il2cpp::il2cpp_gchandle_free(handle);
    handle = nullptr;
}

// ---- Animation ----

Animation::Animation() : Behaviour(ClassID::Animation, DeferRegister{}) {
    ensure_legacy_hooks();
    register_object();
}

void Animation::on_retire() {
    for (auto& s : states) s->release_wrapper();
    pose.reset();
    Component::on_retire();
}

void Animation::add_clip(AnimationClip* clip) {
    if (!clip) return;
    add_clip(clip, clip->name.str(), INT32_MIN, INT32_MAX, false);
}

void Animation::add_clip(AnimationClip* clip, const std::string& new_name, int32_t first_frame, int32_t last_frame,
                         bool add_loop_frame) {
    if (!clip) return;
    const bool has_range = (first_frame != INT32_MIN || last_frame != INT32_MAX) && last_frame >= first_frame;
    AnimationClip* target_clip = clip;
    if (has_range || new_name != clip->name.str()) {
        target_clip = clip->clone_clip(new_name, first_frame, last_frame, add_loop_frame);
    }
    for (auto& s : states) {
        if (!s->auto_cleanup && s->name == new_name) {
            s->clip_id = target_clip->instance_id;
            s->wrap_mode = target_clip->wrap_mode;
            s->stop();
            s->weight = 1.0f;
            return;
        }
    }
    auto s = std::make_unique<AnimationState>();
    s->name = new_name;
    s->clip_id = target_clip->instance_id;
    s->wrap_mode = target_clip->wrap_mode;
    s->weight = 1.0f;
    states.push_back(std::move(s));
}

void Animation::remove_clip(AnimationClip* clip) {
    if (!clip) return;
    const int32_t id = clip->instance_id;
    for (auto it = states.begin(); it != states.end();) {
        if ((*it)->clip_id == id) {
            (*it)->release_wrapper();
            it = states.erase(it);
        } else {
            ++it;
        }
    }
}

void Animation::remove_clip(const std::string& clip_name) {
    for (auto it = states.begin(); it != states.end();) {
        AnimationClip* c = (*it)->clip();
        if (c && c->name == clip_name) {
            (*it)->release_wrapper();
            it = states.erase(it);
        } else {
            ++it;
        }
    }
}

int32_t Animation::clip_count() const {
    int32_t n = 0;
    for (const auto& s : states)
        if (!s->auto_cleanup) ++n;
    return n;
}

void Animation::set_wrap_mode(int32_t mode) {
    wrap_mode = mode;
    for (auto& s : states) s->wrap_mode = mode;
}

AnimationState* Animation::state(const std::string& name) const {
    for (const auto& s : states)
        if (s->name == name && s->clip()) return s.get();
    return nullptr;
}

AnimationState* Animation::default_state() const {
    for (const auto& s : states)
        if (s->clip_id == default_clip_id && s->clip()) return s.get();
    return nullptr;
}

void Animation::stop_all() {
    started = true;
    for (auto it = states.begin(); it != states.end();) {
        (*it)->stop();
        (*it)->queued = false;
        if ((*it)->auto_cleanup) {
            (*it)->release_wrapper();
            it = states.erase(it);
        } else {
            ++it;
        }
    }
}

bool Animation::play(AnimationState* target, int32_t mode) {
    if (!target) return false;
    started = true;
    for (auto it = states.begin(); it != states.end();) {
        AnimationState* s = it->get();
        if (s != target && (mode == kStopAll || s->layer == target->layer)) {
            s->stop();
            s->queued = false;
            if (s->auto_cleanup) {
                s->release_wrapper();
                it = states.erase(it);
                continue;
            }
        }
        ++it;
    }
    if (!target->enabled) {
        target->entering = true;
        target->fresh = true;
        target->last_global_time = current_sim_time();
        target->has_global_time = true;
    }
    target->enabled = true;
    target->fading = false;
    target->stop_when_faded_out = false;
    target->pending_fade_stop = false;
    target->weight = 1.0f;
    return true;
}

void Animation::cross_fade(AnimationState* target, float fade_length, int32_t mode) {
    if (!target) return;
    if (!(fade_length > 0.0f)) {
        play(target, mode);
        return;
    }
    started = true;
    const double now = current_sim_time();
    for (auto& up : states) {
        AnimationState* s = up.get();
        if (s == target) continue;
        if (mode != kStopAll && s->layer != target->layer) continue;
        if (s->queued) {
            s->queued = false;
            continue;
        }
        if (!s->enabled) continue;
        if (s->weight <= 0.0f) {
            s->stop();
        } else {
            s->fading = true;
            s->fade_target = 0.0f;
            s->fade_rate = -s->weight / fade_length;
            s->stop_when_faded_out = true;
            s->pending_fade_stop = false;
        }
    }
    if (!target->enabled) {
        target->enabled = true;
        target->weight = 0.0f;
        target->entering = true;
        target->fresh = true;
        target->last_global_time = now;
        target->has_global_time = true;
    }
    target->fading = true;
    target->fade_target = 1.0f;
    target->fade_rate = (1.0f - target->weight) / fade_length;
    target->stop_when_faded_out = false;
    target->pending_fade_stop = false;
}

void Animation::blend(AnimationState* target, float target_weight, float fade_length) {
    if (!target) return;
    started = true;
    target_weight = std::max(0.0f, target_weight);
    if (!target->enabled && target_weight > 0.0f) {
        target->enabled = true;
        target->weight = 0.0f;
        target->entering = true;
        target->fresh = true;
        target->last_global_time = current_sim_time();
        target->has_global_time = true;
    }
    if (!(fade_length > 0.0f)) {
        target->weight = target_weight;
        target->fading = false;
        target->stop_when_faded_out = false;
        target->pending_fade_stop = false;
        return;
    }
    target->fading = true;
    target->fade_target = target_weight;
    target->fade_rate = (target_weight - target->weight) / fade_length;
    target->stop_when_faded_out = false;
    target->pending_fade_stop = false;
}

AnimationState* Animation::cross_fade_queued(const std::string& name, float fade_length, int32_t queue_mode,
                                             int32_t play_mode) {
    AnimationState* src = state(name);
    if (!src) return nullptr;
    auto clone = std::make_unique<AnimationState>();
    clone->name = src->name + " - Queued Clone";
    clone->clip_id = src->clip_id;
    clone->wrap_mode = src->wrap_mode;
    clone->layer = src->layer;
    clone->blend_mode = src->blend_mode;
    clone->speed = src->speed;
    clone->mixing_transforms = src->mixing_transforms;
    clone->weight = 0.0f;
    clone->enabled = false;
    clone->auto_cleanup = true;

    AnimationState* ptr = clone.get();
    states.push_back(std::move(clone));

    bool any_active = false;
    if (queue_mode != kQueuePlayNow) {
        for (const auto& s : states) {
            if (s.get() == ptr) continue;
            if ((s->enabled || s->queued) && (play_mode == kStopAll || s->layer == ptr->layer)) {
                any_active = true;
                break;
            }
        }
    }

    if (queue_mode == kQueuePlayNow || !any_active) {
        if (fade_length > 0.0f) cross_fade(ptr, fade_length, play_mode);
        else play(ptr, play_mode);
    } else {
        ptr->queued = true;
        ptr->queued_fade_length = std::max(0.0f, fade_length);
        ptr->queued_play_mode = play_mode;
    }
    return ptr;
}

AnimationState* Animation::play_queued(const std::string& name, int32_t queue_mode, int32_t play_mode) {
    return cross_fade_queued(name, 0.0f, queue_mode, play_mode);
}

void Animation::sync_layer(int32_t layer) {
    if (std::find(synced_layers.begin(), synced_layers.end(), layer) == synced_layers.end())
        synced_layers.push_back(layer);
}

void Animation::evaluate(float dt, bool sample_only, bool use_global_clock, double global_now) {
    if (!game_object || (pose && pose->rt.evaluating)) return;

    auto cleanup_auto = [&]() {
        for (auto it = states.begin(); it != states.end();) {
            if ((*it)->auto_cleanup && !(*it)->enabled && !(*it)->queued) {
                (*it)->release_wrapper();
                it = states.erase(it);
            } else {
                ++it;
            }
        }
    };

    if (!sample_only) {
        // Handle pending fade stops from the previous step: Unity disables the state on the frame after its
        // CrossFade-out weight reaches 0, leaving a tiny residual weight (1e-4) in that frame's blend pass.
        std::vector<anim::PendingEvent> events;
        std::vector<LegacySampleEntry> samples;
        constexpr float kFadeDropoutWeight = 0.0001f;
        for (auto& up : states) {
            AnimationState* s = up.get();
            if (s->enabled && s->pending_fade_stop) {
                if (AnimationClip* clip = s->clip(); clip && clip->ensure_curves() && s->blend_mode == 0) {
                    const float length = clip->length;
                    const int wrap = s->wrap_mode ? s->wrap_mode : (clip->wrap_mode ? clip->wrap_mode : 1);
                    float t = length > 0.0f ? float(s->time / length) : 0.0f;
                    if (std::isfinite(t)) {
                        if (wrap == kLoop) t -= std::floor(t);
                        else if (wrap == kPingPong) t = ping_pong(t);
                        else t = std::clamp(t, 0.0f, 1.0f);
                        samples.push_back({s, clip, t * length, kFadeDropoutWeight, s->layer, false});
                    }
                }
                s->stop();
            }
        }

        // Precompute per-state step_dt (using global clock when driven by player loop).
        std::vector<double> step_dts(states.size(), 0.0);
        for (size_t i = 0; i < states.size(); ++i) {
            AnimationState* s = states[i].get();
            if (!s->enabled) continue;
            double s_dt = 0.0;
            if (use_global_clock) {
                if (s->has_global_time) {
                    s_dt = global_now - s->last_global_time;
                } else {
                    s_dt = s->entering ? 0.0 : double(dt);
                }
                s->last_global_time = global_now;
                s->has_global_time = true;
            } else {
                s_dt = s->entering ? 0.0 : double(dt);
            }
            s->entering = false;
            step_dts[i] = s_dt;
        }

        // Step fades on enabled states.
        for (size_t i = 0; i < states.size(); ++i) {
            AnimationState* s = states[i].get();
            if (!s->enabled || !s->fading) continue;
            const double s_dt = step_dts[i];
            if (s_dt == 0.0) continue;
            const float next_w = s->weight + float(double(s->fade_rate) * s_dt);
            const bool done = (s->fade_rate >= 0.0f) ? (next_w >= s->fade_target) : (next_w <= s->fade_target);
            if (done) {
                s->weight = s->fade_target;
                s->fading = false;
                if (s->stop_when_faded_out && s->weight <= 0.0f) {
                    s->stop_when_faded_out = false;
                    s->pending_fade_stop = true;
                }
            } else {
                s->weight = next_w;
            }
        }

        // Compute synced-layer weighted average normalized speeds.
        std::unordered_map<int32_t, double> synced_norm_speed;
        for (int32_t layer : synced_layers) {
            double wsum = 0.0;
            double vsum = 0.0;
            for (const auto& up : states) {
                const AnimationState* s = up.get();
                if (!s->enabled || s->layer != layer) continue;
                const float len = s->length();
                if (!(len > 0.0f) || !(s->weight > 0.0f)) continue;
                wsum += double(s->weight);
                vsum += double(s->weight) * (double(s->speed) / double(len));
            }
            if (wsum > 0.0) synced_norm_speed[layer] = vsum / wsum;
        }

        // Advance clocks and collect events / check Once completion.
        for (size_t i = 0; i < states.size(); ++i) {
            AnimationState* s = states[i].get();
            if (!s->enabled) continue;
            AnimationClip* clip = s->clip();
            if (!clip || !(s->weight > 0.0f ? clip->ensure_curves() : clip->ensure_bindings())) {
                s->stop();
                continue;
            }
            const float length = clip->length;
            const int wrap = s->wrap_mode ? s->wrap_mode : (clip->wrap_mode ? clip->wrap_mode : 1);
            const float from = length > 0.0f ? float(s->time / length) : 0.0f;
            const double s_dt = step_dts[i];
            if (auto sit = synced_norm_speed.find(s->layer); sit != synced_norm_speed.end()) {
                s->time += sit->second * s_dt * double(s->length());
            } else {
                s->time += s_dt * double(s->speed);
            }
            float t = length > 0.0f ? float(s->time / length) : 0.0f;
            if (!std::isfinite(t) || !std::isfinite(from)) {
                s->stop();
                continue;
            }
            if (from != t) {
                queue_events(this, s, clip, from, t, wrap, s->fresh, events);
                s->fresh = false;
            }
            if (wrap == kLoop) {
                t -= std::floor(t);
            } else if (wrap == kPingPong) {
                t = ping_pong(t);
            } else {
                const bool hit_end =
                    s->cross_faded_queued
                        ? ((s->speed >= 0.0f && t >= 1.0f) || (s->speed < 0.0f && t <= 0.0f) || length <= 0.0f)
                        : (t > 1.0f || t < 0.0f || length <= 0.0f);
                if (wrap != kClampForever && hit_end) {
                    const bool past = s->cross_faded_queued || (from >= 1.0f && t > 1.0f) || (from <= 0.0f && t < 0.0f);
                    s->stop();
                    if (past) continue;
                }
                t = std::clamp(t, 0.0f, 1.0f);
            }
            if (s->weight > 0.0f) {
                samples.push_back({s, clip, t * length, s->weight, s->layer, s->blend_mode == 1});
            }
        }

        // Check queued animations (PlayQueued / CrossFadeQueued with CompleteOthers):
        // Trigger at most one queued state per layer per tick when all blocking states on matching layer(s)
        // have remaining time <= queued_fade_length.
        bool triggered_queued = false;
        std::vector<int32_t> started_layers;
        for (;;) {
            AnimationState* to_start = nullptr;
            for (size_t i = 0; i < states.size(); ++i) {
                AnimationState* q = states[i].get();
                if (!q->queued) continue;
                if (std::find(started_layers.begin(), started_layers.end(), q->layer) != started_layers.end())
                    continue;
                bool blocked = false;
                for (size_t j = 0; j < states.size(); ++j) {
                    if (i == j) continue;
                    AnimationState* other = states[j].get();
                    if (!other->enabled) continue;
                    if (q->queued_play_mode != kStopAll && other->layer != q->layer) continue;
                    AnimationClip* oc = other->clip();
                    const float olen = oc ? oc->length : 0.0f;
                    const int owrap = other->wrap_mode ? other->wrap_mode : (oc && oc->wrap_mode ? oc->wrap_mode : 1);
                    if (owrap == kLoop || owrap == kPingPong || owrap == kClampForever) {
                        blocked = true;
                        break;
                    }
                    const double rem = (other->speed > 0.0f)
                                           ? (double(olen) - other->time) / double(other->speed)
                                           : (other->speed < 0.0f ? other->time / double(-other->speed) : 1e9);
                    if (rem > double(q->queued_fade_length) + 1e-6) {
                        blocked = true;
                        break;
                    }
                }
                if (!blocked) {
                    to_start = q;
                    break;
                }
            }
            if (!to_start) break;
            to_start->queued = false;
            const float fl = to_start->queued_fade_length;
            const int32_t pm = to_start->queued_play_mode;
            started_layers.push_back(to_start->layer);
            if (fl > 0.0f) {
                to_start->cross_faded_queued = true;
                cross_fade(to_start, fl, pm);
                if (use_global_clock) {
                    to_start->last_global_time = global_now;
                    to_start->has_global_time = true;
                }
            } else {
                play(to_start, pm);
                if (use_global_clock) {
                    to_start->last_global_time = global_now;
                    to_start->has_global_time = true;
                }
                // Rebuild sample list if a PlayQueued immediately replaced the completed clip on this frame.
                triggered_queued = true;
            }
            if (pm == kStopAll) break;
        }

        if (triggered_queued) {
            samples.clear();
            for (const auto& up : states) {
                AnimationState* s = up.get();
                if (!s->enabled || !(s->weight > 0.0f)) continue;
                AnimationClip* clip = s->clip();
                if (!clip || !clip->ensure_curves()) continue;
                const float length = clip->length;
                const int wrap = s->wrap_mode ? s->wrap_mode : (clip->wrap_mode ? clip->wrap_mode : 1);
                float t = length > 0.0f ? float(s->time / length) : 0.0f;
                if (wrap == kLoop) t -= std::floor(t);
                else if (wrap == kPingPong) t = ping_pong(t);
                else t = std::clamp(t, 0.0f, 1.0f);
                samples.push_back({s, clip, t * length, s->weight, s->layer, s->blend_mode == 1});
            }
        }

        const int32_t id = instance_id;
        if (!samples.empty()) {
            if (!pose) pose = std::make_shared<anim::TimelineRuntime>();
            apply_legacy_pose(this, game_object, pose, samples);
        }
        // Dispatch events before cleaning up finished queued clones so AnimationEvent.animationState
        // resolves to the clone's own AnimationState on its completion frame (matching Unity).
        if (!events.empty()) anim::dispatch_events(events, id);
        if (find_object(id) == this) cleanup_auto();
        return;
    }

    // sample_only == true (Animation.Sample()): evaluate current times without advancing clocks or firing events.
    std::vector<LegacySampleEntry> samples;
    for (const auto& up : states) {
        AnimationState* s = up.get();
        if (!s->enabled || !(s->weight > 0.0f)) continue;
        AnimationClip* clip = s->clip();
        if (!clip || !clip->ensure_curves()) continue;
        const float length = clip->length;
        const int wrap = s->wrap_mode ? s->wrap_mode : (clip->wrap_mode ? clip->wrap_mode : 1);
        float t = length > 0.0f ? float(s->time / length) : 0.0f;
        if (!std::isfinite(t)) continue;
        if (wrap == kLoop) t -= std::floor(t);
        else if (wrap == kPingPong) t = ping_pong(t);
        else t = std::clamp(t, 0.0f, 1.0f);
        samples.push_back({s, clip, t * length, s->weight, s->layer, s->blend_mode == 1});
    }
    if (!samples.empty()) {
        if (!pose) pose = std::make_shared<anim::TimelineRuntime>();
        apply_legacy_pose(this, game_object, pose, samples);
    }
}

static void update_legacy_pass(float delta_time, bool physics_pass) {
    ensure_legacy_hooks();
    if (objects_of_class_raw(ClassID::Animation).empty()) return;
    static ClassCache<Animation> cache(ClassID::Animation);
    auto snap = cache.get();
    const double now = physics_pass ? player::state.fixed_time : player::state.time;
    for (Animation* a : *snap) {
        if (!a || a->is_destroyed() || a->destroying || a->persistent_asset) continue;
        auto* go = a->game_object;
        if (!go || go->destroying || go->persistent_asset) continue;
        if (!go->active_in_hierarchy()) {
            if (a->started) {
                a->stop_all();
                a->started = false;
            }
            continue;
        }
        // Component disabled pauses evaluation without stopping states or clearing isPlaying.
        if (!a->enabled) continue;
        if (a->animate_physics != physics_pass) continue;
        if (!a->started) {
            a->started = true;
            if (a->play_automatically) a->play(a->default_state(), 0);
        }
        a->evaluate(delta_time, false, true, now);
    }
}

void anim::update_legacy(float delta_time) { update_legacy_pass(delta_time, false); }
void anim::update_legacy_fixed(float fixed_delta_time) { update_legacy_pass(fixed_delta_time, true); }
uint64_t anim::clip_data_mutation_epoch() noexcept {
    return g_clip_data_version.load(std::memory_order_acquire);
}
uint64_t anim::bump_clip_data_mutation_epoch() noexcept {
    return next_clip_data_version();
}

}  // namespace radical

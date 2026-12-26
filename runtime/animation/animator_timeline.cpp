// Timeline's AnimationTracks driving an Animator: the pose a PlayableDirector sets for it (animation/animation.h,
// "Timeline"), applied over what its controller wrote (animation/animator.cpp).
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/data.h"
#include "animation/humanoid.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/object.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::anim {

namespace {

// ---- Timeline: AnimationTracks driving an Animator ----

// The Animators a director holds (Animator::timeline set), so the update visits only those.
std::vector<int32_t>& timeline_animators() {
    static std::vector<int32_t> ids;
    return ids;
}

// The pose a director set for this frame, over what the Animator's controller wrote: each layer's clips blended by
// their weights, over the layers before it (the first over the defaults, so gaps and partial weights reach them).
// Lifetime as in evaluate(): writes may run scripts that destroy the Animator or drop its timeline.
void apply_timeline(Animator* a, int prebind_which) {
    apply_layered_pose(a, a->timeline, prebind_which);
}

// Timeline shares scene properties, but a muscle binding targets only its own Animator.
uint32_t timeline_binding_owner(Component* a, const Binding& b) {
    return a->class_id == ClassID::Animator && b.type_id == int32_t(ClassID::Animator) &&
           b.custom_type == kCustomAnimatorMuscle ? a->creation : 0;
}

bool spec_has_track(const TimelinePruneSpec& spec, int32_t track_id) {
    return track_id != 0 && std::find(spec.surviving_track_ids.begin(), spec.surviving_track_ids.end(), track_id) !=
                                spec.surviving_track_ids.end();
}

bool spec_has_clip(const TimelinePruneSpec& spec, int32_t clip_id) {
    if (!clip_id) return false;
    for (const TimelineSurvivingClip& c : spec.surviving_clips)
        if (c.clip_id == clip_id) return true;
    return false;
}

bool spec_has_root_offset_clip(const TimelinePruneSpec& spec, int32_t clip_id) {
    if (!clip_id) return false;
    for (const TimelineSurvivingClip& c : spec.surviving_clips)
        if (c.clip_id == clip_id && c.root_offset) return true;
    return false;
}

bool clip_has_root_transform(const AnimatorRuntime& rt, int32_t clip_id) {
    if (auto rit = rt.root_clips.find(clip_id); rit != rt.root_clips.end())
        return rit->second.pos_bi >= 0 || rit->second.rot_bi >= 0;
    auto* clip = fast_object_cast<AnimationClip>(find_object(clip_id));
    if (!clip || clip->destroying) return false;
    const auto& cd = clip->ensure_bindings();
    if (!cd) return false;
    for (const Binding& b : cd->bindings) {
        if (b.type_id == 4 && b.path == 0 && !b.is_pptr &&
            (b.attribute == kTransformPosition || b.attribute == kTransformRotation || b.attribute == kTransformEuler))
            return true;
    }
    return false;
}

const TimelineSurvivingClip* find_surviving_clip(const TimelinePruneSpec& spec, const TimelineSample& smp) {
    if (smp.track_id != 0 && smp.layer_index >= 0 && smp.clip_index >= 0) {
        for (const TimelineSurvivingClip& sc : spec.surviving_clips)
            if (sc.track_id == smp.track_id && sc.layer_index == smp.layer_index && sc.clip_index == smp.clip_index &&
                sc.clip_id == smp.clip_id)
                return &sc;
    }
    if (smp.track_id != 0) {
        for (const TimelineSurvivingClip& sc : spec.surviving_clips)
            if (sc.track_id == smp.track_id && sc.clip_id == smp.clip_id) return &sc;
    }
    for (const TimelineSurvivingClip& sc : spec.surviving_clips)
        if (sc.clip_id == smp.clip_id) return &sc;
    return nullptr;
}

void strip_detached_pending_samples(TimelineRuntime* tl, const TimelinePruneSpec& spec) {
    if (!tl) return;
    for (auto& layer : tl->layers) {
        layer.erase(std::remove_if(layer.begin(), layer.end(),
                                   [&](const TimelineSample& smp) {
                                       if (smp.track_id != 0) return !spec_has_track(spec, smp.track_id);
                                       return !spec_has_clip(spec, smp.clip_id);
                                   }),
                    layer.end());
        for (TimelineSample& smp : layer) {
            if (const TimelineSurvivingClip* sc = find_surviving_clip(spec, smp)) {
                smp.root_offset = sc->root_offset;
                smp.remove_start = sc->remove_start;
                smp.offset_pos = sc->offset_pos;
                smp.offset_rot = sc->offset_rot;
            } else if (smp.root_offset) {
                smp.root_offset = false;
            }
        }
    }
}

std::vector<uint8_t> compute_keep_slots(Animator* a, const TimelineRuntime* tl, const TimelinePruneSpec& spec) {
    const AnimatorRuntime& rt = tl->rt;
    const size_t nslots = rt.slots.size();
    std::vector<uint8_t> keep_slot(nslots, 0);
    if (!rt.bound || nslots == 0) return keep_slot;
    bool keep_synthetic_root = false;
    for (const TimelineSurvivingClip& sc : spec.surviving_clips) {
        const int32_t cid = sc.clip_id;
        if (!cid) continue;
        if (auto cs = rt.clip_slots.find(cid); cs != rt.clip_slots.end()) {
            for (int32_t si : cs->second)
                if (si >= 0 && size_t(si) < nslots) keep_slot[size_t(si)] = 1;
        } else if (a && !a->destroying) {
            // Surviving clip hasn't been sampled yet: resolve its bindings with the exact canonical
            // slot identity used by bind_one(), without creating new slots or conflating components.
            auto* clip = fast_object_cast<AnimationClip>(find_object(cid));
            if (clip && !clip->destroying) {
                const auto& cd = clip->ensure_bindings();
                if (cd) {
                    const ClipData& d = *cd;
                    for (size_t bi = 0; bi < d.bindings.size(); bi++) {
                        const auto& b = d.bindings[bi];
                        const int32_t si = find_bound_slot(a, rt, d, bi, b, timeline_binding_owner(a, b));
                        if (si >= 0 && size_t(si) < nslots) keep_slot[size_t(si)] = 1;
                    }
                }
            }
        }
        if (sc.root_offset && clip_has_root_transform(rt, cid)) keep_synthetic_root = true;
    }
    if (keep_synthetic_root) {
        auto keep_root_channel = [&](int32_t cached, uint32_t attr, Kind kind) {
            int32_t si = cached;
            if (si < 0 && a && !a->destroying && a->game_object) {
                if (Transform* root = a->game_object->transform()) {
                    const SlotKey key{root->instance_id, attr, uint8_t(kind), 0, 0};
                    si = rt.slot_keys.find(key);
                }
            }
            if (si >= 0 && size_t(si) < nslots) keep_slot[size_t(si)] = 1;
        };
        keep_root_channel(rt.root_pos_slot, kTransformPosition, Kind::Position);
        keep_root_channel(rt.root_rot_slot, kTransformRotation, Kind::Rotation);
    }
    return keep_slot;
}

void refresh_controller_defaults_for_retired_slots(Animator* a, const AnimatorRuntime& tl_rt,
                                                   const std::vector<uint8_t>& keep_slot) {
    if (!a || a->destroying || !a->runtime || !a->runtime->bound) return;
    AnimatorRuntime& crt = *a->runtime;
    const size_t nslots = tl_rt.slots.size();
    for (size_t si = 0; si < nslots; si++) {
        if (keep_slot[si]) continue;
        const Slot& ts = tl_rt.slots[si];
        if (ts.kind == Kind::Human) continue;
        for (size_t ci = 0; ci < crt.slots.size(); ci++) {
            Slot& cs = crt.slots[ci];
            if (!slot_matches_timeline_write(cs, ts)) continue;
            if (!a->keep_state_on_disable) {
                if (cs.kind == Kind::AnimatorFloat) {
                    cs.def[0] = crt.data->parameters[cs.index].default_float;
                } else if (Object* o = slot_target(cs)) {
                    read_slot(cs, o, cs.def, &cs.def_obj);
                }
            }
            cs.wrote_is_def = false;
            cs.wrote_valid = false;
            cs.last_write_was_def = false;
            if (ci < crt.slot_blends.size()) {
                crt.slot_blends[ci].has_wrote = false;
                crt.slot_blends[ci].hold_valid = false;
            }
            crt.written_valid = false;
        }
    }
}

void prune_timeline_clips_impl(Animator* a, TimelineRuntime* tl, const TimelinePruneSpec& spec) {
    if (!tl) return;
    strip_detached_pending_samples(tl, spec);
    AnimatorRuntime& rt = tl->rt;
    if (!rt.bound || rt.slots.empty()) {
        for (auto it = rt.clip_slots.begin(); it != rt.clip_slots.end();) {
            if (!spec_has_clip(spec, it->first)) it = rt.clip_slots.erase(it);
            else ++it;
        }
        for (auto it = rt.root_clips.begin(); it != rt.root_clips.end();) {
            if (!spec_has_root_offset_clip(spec, it->first)) it = rt.root_clips.erase(it);
            else ++it;
        }
        return;
    }

    const size_t nslots = rt.slots.size();
    const std::vector<uint8_t> keep_slot = compute_keep_slots(a, tl, spec);
    bool any_retired = false;
    for (uint8_t k : keep_slot) {
        if (!k) {
            any_retired = true;
            break;
        }
    }
    if (!any_retired) {
        for (Slot& s : rt.slots) s.retired = false;
        for (auto it = rt.clip_slots.begin(); it != rt.clip_slots.end();) {
            if (!spec_has_clip(spec, it->first)) it = rt.clip_slots.erase(it);
            else ++it;
        }
        for (auto it = rt.root_clips.begin(); it != rt.root_clips.end();) {
            if (!spec_has_root_offset_clip(spec, it->first)) it = rt.root_clips.erase(it);
            else ++it;
        }
        return;
    }

    refresh_controller_defaults_for_retired_slots(a, rt, keep_slot);

    std::vector<int32_t> remap(nslots, -1);
    std::vector<Slot> next_slots;
    std::vector<SlotBlend> next_blends;
    next_slots.reserve(nslots);
    next_blends.reserve(nslots);
    for (size_t si = 0; si < nslots; si++) {
        if (!keep_slot[si]) continue;
        remap[si] = int32_t(next_slots.size());
        Slot kept = rt.slots[si];
        kept.retired = false;
        next_slots.push_back(kept);
        next_blends.push_back(rt.slot_blends[si]);
    }
    rt.slots = std::move(next_slots);
    rt.slot_blends = std::move(next_blends);
    rt.slot_keys.clear();
    for (size_t i = 0; i < rt.slots.size(); i++) {
        const Slot& s = rt.slots[i];
        rt.slot_keys.emplace(SlotKey{s.target, s.key_attr, uint8_t(s.kind), s.key_custom_type, 0}, int32_t(i));
    }
    for (auto it = rt.clip_slots.begin(); it != rt.clip_slots.end();) {
        if (!spec_has_clip(spec, it->first)) {
            it = rt.clip_slots.erase(it);
            continue;
        }
        for (int32_t& si : it->second) si = (si >= 0 && size_t(si) < nslots) ? remap[size_t(si)] : -1;
        ++it;
    }
    for (auto it = rt.root_clips.begin(); it != rt.root_clips.end();) {
        if (!spec_has_root_offset_clip(spec, it->first)) it = rt.root_clips.erase(it);
        else ++it;
    }
    if (rt.root_pos_slot >= 0) {
        const int32_t m = size_t(rt.root_pos_slot) < nslots ? remap[size_t(rt.root_pos_slot)] : -1;
        rt.root_pos_slot = m >= 0 ? m : -2;
    }
    if (rt.root_rot_slot >= 0) {
        const int32_t m = size_t(rt.root_rot_slot) < nslots ? remap[size_t(rt.root_rot_slot)] : -1;
        rt.root_rot_slot = m >= 0 ? m : -2;
    }
}

}  // namespace

// Timeline and legacy Animation both supply a stack of weighted clip samples without a controller.
void apply_layered_pose(Component* a, const std::shared_ptr<TimelineRuntime>& pose, int prebind_which) {
    const auto hold = pose;  // a callback may destroy the owner or release the timeline
    TimelineRuntime* tl = hold.get();
    const bool legacy = a->class_id == ClassID::Animation;
    if (!tl || tl->rt.evaluating) return;
    tl->pending = false;
    AnimatorRuntime& rt = tl->rt;
    const int32_t id = a->instance_id;
    // Declared before EvaluatingScope so its destructor runs AFTER rt.evaluating returns to false,
    // compacting any slots retired reentrantly by prune_timeline_clips() during callbacks.
    struct DeferredPruneGuard {
        int32_t anim_id;
        bool legacy;
        TimelineRuntime* tl;
        ~DeferredPruneGuard() {
            if (!legacy && tl->pending_prune) {
                TimelinePruneSpec spec = std::move(tl->pending_prune_spec);
                tl->pending_prune = false;
                tl->pending_prune_spec = {};
                auto* anim = fast_object_cast<Animator>(find_object(anim_id));
                if (anim && !anim->destroying && anim->timeline.get() == tl)
                    prune_timeline_clips_impl(anim, tl, spec);
            }
        }
    } prune_guard{id, legacy, tl};
    EvaluatingScope scope(&rt);
    auto still_ours = [&]() { return find_object(id) == a && (legacy || pose.get() == tl); };
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    if (!root) return;
    const auto* av = a->class_id == ClassID::Animator ? live_avatar(static_cast<Animator*>(a)) : nullptr;
    const int32_t avatar_id = av ? av->instance_id : 0;
    const uint32_t avatar_creation = av ? av->creation : 0;
    if (!rt.bound || rt.bound_avatar_id != avatar_id || rt.bound_avatar_creation != avatar_creation) {
        rt.bound_avatar_id = avatar_id;
        rt.bound_avatar_creation = avatar_creation;
        rt.clip_slots.clear();
        rt.slots.clear();
        rt.slot_blends.clear();
        rt.slot_keys.clear();
        rt.root_clips.clear();
        rt.root_pos_slot = rt.root_rot_slot = -2;
        rt.bound = true;
        rt.root_motion = false;
        rt.slot_keys_built = true;
        rt.paths.clear();
        collect_paths_full(root, 0xffffffffu, false, rt.paths, 0);
        if (av) rt.paths.merge(generic_model_paths(av, root));
        rt.paths_full = true;
    }

    std::vector<float>& values = scope.scratch->values;
    std::vector<int32_t>& touched = scope.scratch->touched;
    auto blend_layers = [&](bool bind_new_slots) -> uint32_t {
        const uint32_t stamp = ++rt.stamp;
        for (const std::vector<TimelineSample>& layer : tl->layers) {
            const bool additive = !layer.empty() && layer.front().additive;
            const uint32_t layer_stamp = ++rt.stamp;
            touched.clear();
            for (const TimelineSample& smp : layer) {
                Object* clip_obj = find_object(smp.clip_id);
                auto* clip = (clip_obj && clip_obj->class_id == ClassID::AnimationClip)
                                 ? static_cast<AnimationClip*>(clip_obj)
                                 : nullptr;
                if (!clip || clip->destroying || smp.weight <= 0.0f) continue;
                const auto& cd = clip->ensure_curves();
                if (!cd) continue;
                auto cs = rt.clip_slots.find(clip->instance_id);
                if (cs == rt.clip_slots.end()) {
                    if (!bind_new_slots) continue;
                    std::vector<int32_t> per;
                    per.reserve(cd->bindings.size());
                    for (size_t bi = 0; bi < cd->bindings.size(); bi++) {
                        const auto& b = cd->bindings[bi];
                        per.push_back(bind_one(a, rt, *cd, bi, b, timeline_binding_owner(a, b)));
                    }
                    static const bool trace = env_switch("RADICAL_ANIM_TRACE", false);
                    if (trace) {
                        size_t bound = 0;
                        for (int32_t si : per) bound += si >= 0;
                        RLOG("anim", "timeline bound '%s' clip '%s': %zu of %zu bindings, %zu properties",
                             a->name.c_str(), clip->name.c_str(), bound, per.size(), rt.slots.size());
                    }
                    cs = rt.clip_slots.emplace(clip->instance_id, std::move(per)).first;
                }
                const ClipData& d = *cd;
                if (d.bindings.empty()) continue;
                if (!d.meta_ready) d.ensure_meta();
                values.resize(d.curve_count());
                d.sample(smp.time, values.data());
                const float phase = d.loop_phase(smp.time);
                auto& refs = scope.scratch->ref_values;
                if (additive) {
                    refs.resize(d.curve_count());
                    d.sample(0, refs.data());
                }
                // Timeline's root transform offsets (TimelineSample.root_offset): the root's position and rotation
                // become offset_pos + offset_rot * value, each channel the clip doesn't key starting from the root's
                // rest value.
                int32_t root_ps = -1, root_qs = -1;
                Vector3 root_pos{0, 0, 0};
                Quaternion root_rot{0, 0, 0, 1};
                if (smp.root_offset) {
                    auto root_value = [&](const float* vals, size_t bi, float progress, Vector3& p, Quaternion& q) {
                        const Binding& b = d.bindings[bi];
                        const float* c = &vals[b.first_curve];
                        float v[4] = {c[0], c[1], c[2], 0};
                        if (b.attribute == kTransformRotation) v[3] = c[3];
                        if (b.attribute == kTransformEuler) {
                            const Quaternion e = euler_to_quat(b.custom_type, c[0], c[1], c[2]);
                            v[0] = e.x, v[1] = e.y, v[2] = e.z, v[3] = e.w;
                        }
                        if (progress) d.apply_loop_pose(bi, progress, v);
                        if (b.attribute == kTransformPosition) p = {v[0], v[1], v[2]};
                        else q = {v[0], v[1], v[2], v[3]};
                    };
                    auto ri_it = rt.root_clips.find(clip->instance_id);
                    if (ri_it == rt.root_clips.end()) {
                        AnimatorRuntime::RootClipInfo info;
                        for (size_t bi = 0; bi < d.bindings.size(); bi++) {
                            const Binding& b = d.bindings[bi];
                            if (b.type_id != 4 || b.path != 0 || b.is_pptr) continue;
                            if (b.attribute == kTransformPosition) info.pos_bi = int32_t(bi);
                            else if (b.attribute == kTransformRotation || b.attribute == kTransformEuler)
                                info.rot_bi = int32_t(bi);
                        }
                        if (info.pos_bi >= 0 || info.rot_bi >= 0) {
                            std::vector<float> first(d.curve_count());
                            d.sample(0.0f, first.data());  // clip-local, as the timeline samples it
                            if (info.pos_bi >= 0) root_value(first.data(), size_t(info.pos_bi), 0, info.p0, info.q0);
                            if (info.rot_bi >= 0) root_value(first.data(), size_t(info.rot_bi), 0, info.p0, info.q0);
                        }
                        ri_it = rt.root_clips.emplace(clip->instance_id, info).first;
                    }
                    const AnimatorRuntime::RootClipInfo& ri = ri_it->second;
                    // AnimationPlayableAsset.HasRootTransforms: a clip that animates neither the root's position nor
                    // its rotation gets no offset.
                    const bool has_root = ri.pos_bi >= 0 || ri.rot_bi >= 0;
                    auto root_slot = [&](int32_t& cached, uint32_t attr, Kind kind) {
                        if (cached == -2) {
                            if (bind_new_slots) {
                                Binding b;
                                b.path = 0;
                                b.type_id = 4;
                                b.attribute = attr;
                                b.curves = attr == kTransformRotation ? 4 : 3;
                                cached = bind_one_resolved(rt, root, b, nullptr, 0);
                            } else {
                                const SlotKey key{root->instance_id, attr, uint8_t(kind), 0, 0};
                                if (const int32_t found = rt.slot_keys.find(key); found >= 0) cached = found;
                            }
                        }
                        return cached >= 0 && rt.slots[size_t(cached)].kind == kind &&
                                       !rt.slots[size_t(cached)].retired
                                   ? cached
                                   : -1;
                    };
                    root_ps = has_root ? root_slot(rt.root_pos_slot, kTransformPosition, Kind::Position) : -1;
                    root_qs = has_root ? root_slot(rt.root_rot_slot, kTransformRotation, Kind::Rotation) : -1;
                    Vector3 rest_p{0, 0, 0};
                    Quaternion rest_q{0, 0, 0, 1};
                    if (root_ps >= 0) {
                        const float* dv = rt.slots[size_t(root_ps)].def;
                        rest_p = {dv[0], dv[1], dv[2]};
                    }
                    if (root_qs >= 0) {
                        const float* dv = rt.slots[size_t(root_qs)].def;
                        rest_q = {dv[0], dv[1], dv[2], dv[3]};
                    }
                    root_pos = rest_p;
                    root_rot = rest_q;
                    if (ri.pos_bi >= 0) root_value(values.data(), size_t(ri.pos_bi), phase, root_pos, root_rot);
                    if (ri.rot_bi >= 0) root_value(values.data(), size_t(ri.rot_bi), phase, root_pos, root_rot);
                    if (smp.remove_start) {  // keyed channels relative to the clip's first frame; unkeyed stay at rest
                        const Quaternion q0 = ri.rot_bi >= 0 ? ri.q0 : Quaternion{0, 0, 0, 1};
                        const Quaternion inv0{-q0.x, -q0.y, -q0.z, q0.w};
                        if (ri.pos_bi >= 0)
                            root_pos = rotate(inv0, {root_pos.x - ri.p0.x, root_pos.y - ri.p0.y, root_pos.z - ri.p0.z});
                        if (ri.rot_bi >= 0) root_rot = inv0 * root_rot;
                    }
                    // When the bound Animator applies root motion, Unity evaluates the clip's keyed root position in
                    // the root Transform's local space (scaled by local_scale) before AnimationOffsetPlayable applies
                    // the clip/track offset_rot and offset_pos; unkeyed rest_p and offset_pos stay unscaled.
                    if (!legacy && a->class_id == ClassID::Animator &&
                        static_cast<const Animator*>(a)->apply_root_motion && ri.pos_bi >= 0) {
                        const Vector3 ls = root->local_scale;
                        root_pos = {root_pos.x * ls.x, root_pos.y * ls.y, root_pos.z * ls.z};
                    }
                    const Vector3 r = rotate(smp.offset_rot, root_pos);
                    root_pos = {smp.offset_pos.x + r.x, smp.offset_pos.y + r.y, smp.offset_pos.z + r.z};
                    root_rot = smp.offset_rot * root_rot;
                }
                for (size_t bi = 0; bi < d.bindings.size() && bi < cs->second.size(); bi++) {
                    const int32_t si = cs->second[bi];
                    if (si < 0) continue;
                    Slot& s = rt.slots[size_t(si)];
                    if (s.kind == Kind::Root || s.retired) continue;
                    const Binding& b = d.bindings[bi];
                    float v[4] = {0, 0, 0, 0};
                    int32_t obj = 0;
                    if (si == root_ps || si == root_qs) continue;  // written below, with the offsets
                    if (s.human_rotation()) {
                        if (!d.read_human_rotation(bi, values.data(), phase, v)) continue;
                    } else if (b.is_pptr) {
                        Object* o = d.resolve_pptr(int32_t(std::lround(values[b.first_curve])));
                        obj = o ? o->instance_id : 0;
                    } else if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                        const Quaternion q = euler_to_quat(b.custom_type, values[b.first_curve], values[b.first_curve + 1],
                                                           values[b.first_curve + 2]);
                        v[0] = q.x, v[1] = q.y, v[2] = q.z, v[3] = q.w;
                    } else {
                        for (int k = 0; k < b.curves && k < 4; k++) v[k] = values[b.first_curve + uint32_t(k)];
                        if (s.kind == Kind::Rotation) normalize_quat(v);
                    }
                    if (phase && !s.discrete && !s.human_rotation()) d.apply_loop_pose(bi, phase, v);
                    SlotBlend& sb = rt.slot_blends[size_t(si)];
                    if (sb.layer_stamp != layer_stamp) touched.push_back(si);
                    float ref[4]{};
                    if (additive) {
                        const float* first = &refs[b.first_curve];
                        if (s.human_rotation()) {
                            d.read_human_rotation(bi, refs.data(), 0, ref);
                        } else if (s.kind == Kind::Rotation && b.attribute == kTransformEuler) {
                            const Quaternion q = euler_to_quat(b.custom_type, first[0], first[1], first[2]);
                            ref[0] = q.x, ref[1] = q.y, ref[2] = q.z, ref[3] = q.w;
                        } else {
                            std::copy_n(first, b.curves, ref);
                            if (s.kind == Kind::Rotation) normalize_quat(ref);
                        }
                    }
                    accumulate(s, sb, layer_stamp, v, additive ? ref : nullptr, smp.weight, b.is_pptr, obj, 0);
                }
                if (root_ps >= 0) {
                    Slot& s = rt.slots[size_t(root_ps)];
                    SlotBlend& sb = rt.slot_blends[size_t(root_ps)];
                    const float v[4] = {root_pos.x, root_pos.y, root_pos.z, 0};
                    if (sb.layer_stamp != layer_stamp) touched.push_back(root_ps);
                    accumulate(s, sb, layer_stamp, v, nullptr, smp.weight, false, 0, 0);
                }
                if (root_qs >= 0) {
                    Slot& s = rt.slots[size_t(root_qs)];
                    SlotBlend& sb = rt.slot_blends[size_t(root_qs)];
                    float v[4] = {root_rot.x, root_rot.y, root_rot.z, root_rot.w};
                    normalize_quat(v);
                    if (sb.layer_stamp != layer_stamp) touched.push_back(root_qs);
                    accumulate(s, sb, layer_stamp, v, nullptr, smp.weight, false, 0, 0);
                }
            }
            for (int32_t si : touched) {
                Slot& s = rt.slots[size_t(si)];
                SlotBlend& sb = rt.slot_blends[size_t(si)];
                float base[4];
                int32_t base_obj;
                if (s.out_stamp == stamp) {
                    std::memcpy(base, sb.out, sizeof base);
                    base_obj = sb.out_obj;
                } else {
                    std::memcpy(base, s.def, sizeof base);
                    base_obj = s.def_obj;
                    if (legacy) {
                        if (Object* target = slot_target(s)) read_slot(s, target, base, &base_obj);
                    }
                }
                const float w = std::min(1.0f, sb.w);
                float res[4];
                int32_t res_obj = base_obj;
                if (s.discrete) {
                    std::memcpy(res, base, sizeof res);
                    if (w >= 0.5f) {
                        std::memcpy(res, sb.acc, sizeof res);
                        res_obj = sb.obj;
                    }
                } else {
                    float lv[4];
                    for (int i = 0; i < 4; i++) lv[i] = sb.w > 0 ? sb.acc[i] / sb.w : base[i];
                    if (additive) {
                        float ref[4];
                        for (int i = 0; i < 4; i++) ref[i] = sb.ref_acc[i] / sb.w;
                        if (s.rotation()) {
                            normalize_quat(lv);
                            normalize_quat(ref);
                            add_relative_rotation(res, base, lv, ref, w, s.human_rotation());
                        } else {
                            for (int i = 0; i < 4; i++) res[i] = base[i] + (lv[i] - ref[i]) * w;
                        }
                    } else if (s.rotation()) {
                        normalize_quat(lv);
                        const float dot = base[0] * lv[0] + base[1] * lv[1] + base[2] * lv[2] + base[3] * lv[3];
                        const float sign = dot < 0 ? -1.0f : 1.0f;
                        for (int i = 0; i < 4; i++) res[i] = base[i] * (1 - w) + sign * lv[i] * w;
                        normalize_quat(res);
                    } else {
                        for (int i = 0; i < 4; i++) res[i] = base[i] + (lv[i] - base[i]) * w;
                    }
                }
                std::memcpy(sb.out, res, sizeof res);
                sb.out_obj = res_obj;
                s.out_stamp = stamp;
            }
        }
        return stamp;
    };

    uint32_t out_stamp = blend_layers(/*bind_new_slots=*/true);
    uint64_t blended_prune_epoch = tl->prune_epoch;

    // Prebind descendant Animators ONLY for the exact slots this Timeline is actually about to write
    // (including cached slot defaults written during Timeline gaps), so pre-Timeline rest poses are
    // captured without pinning defaults for untouched properties.
    if (!legacy && prebind_which >= -1 && !rt.slots.empty()) {
        std::vector<const Slot*> written_slots;
        written_slots.reserve(rt.slots.size());
        for (size_t si = 0; si < rt.slots.size(); si++) {
            Slot& s = rt.slots[si];
            if (s.kind == Kind::Root || s.retired) continue;
            if (!slot_target(s)) continue;
            written_slots.push_back(&s);
        }
        if (!written_slots.empty()) {
            prebind_for_timeline_writes(prebind_which, root, written_slots);
            if (!still_ours()) return;
        }
    }

    // The scene: every property the tracks' clips bind, the default where no clip animates it now.
    auto* animator = legacy ? nullptr : static_cast<Animator*>(a);
    auto* human = human_rig(animator);
    const auto keep_rig = animator ? animator->human : nullptr;
    if (human) human->begin_pose();
    const uint16_t writer_depth = legacy ? 0 : transform_depth(root);
    std::vector<int32_t>& applied_scripts = scope.scratch->applied_scripts;
    applied_scripts.clear();
    for (size_t si = 0; si < rt.slots.size(); si++) {
        Slot& s = rt.slots[si];
        if (s.kind == Kind::Root || s.retired) continue;
        if (!legacy && tl->prune_epoch != blended_prune_epoch) {
            out_stamp = blend_layers(/*bind_new_slots=*/false);
            blended_prune_epoch = tl->prune_epoch;
        }
        Object* o = slot_target(s);
        if (!o) continue;
        const bool animated = s.out_stamp == out_stamp;
        if (legacy && !animated) continue;
        if (!legacy && s.kind <= Kind::Scale)
            record_timeline_transform_write(static_cast<Transform*>(o), s.kind, writer_depth);
        const SlotBlend& sb = rt.slot_blends[si];
        float v[4];
        std::memcpy(v, animated ? sb.out : s.def, sizeof v);
        const int32_t obj = animated ? sb.out_obj : s.def_obj;
        const Kind kind = s.kind;
        const Property* prop = s.prop;
        const int32_t target = s.target;
        const bool changed = write_slot(s, o, v, obj, nullptr, false, nullptr, animated);
        if (changed) {
            if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) applied_scripts.push_back(target);
            if (slot_may_run_scripts(kind, prop) && !still_ours()) return;
        }
    }
    if (human && human_rig(animator) == human && human->has_pose) apply_human(animator, *human);
    if (!applied_scripts.empty()) {
        if (applied_scripts.size() > 1) {
            std::sort(applied_scripts.begin(), applied_scripts.end());
            applied_scripts.erase(std::unique(applied_scripts.begin(), applied_scripts.end()), applied_scripts.end());
        }
        for (int32_t sid : applied_scripts) {
            Object* o = find_object(sid);
            Il2CppObject* w = o ? managed::bound_wrapper(o) : nullptr;
            const MethodInfo* m = w ? cached_on_did_apply(o->managed_class.load()) : nullptr;
            if (m) {
                managed::invoke(m, w, nullptr, "OnDidApplyAnimationProperties");
                if (!still_ours()) return;
            }
        }
    }
}

namespace {

bool director_alive(int32_t id) {
    Object* o = find_object(id);
    return o && !o->destroying && o->class_id == ClassID::PlayableDirector;
}

}  // namespace

// The Animators directors hold, before the controllers run: a destroyed director's Animators are let go
// (release_timeline); the others get the pose set for this frame, in creation order.
void apply_timelines() {
    std::vector<int32_t>& reg = timeline_animators();
    if (reg.empty()) return;
    std::vector<Animator*> anims;
    std::vector<std::pair<Animator*, int32_t>> orphaned;
    for (size_t i = 0; i < reg.size();) {
        auto* a = fast_object_cast<Animator>(find_object(reg[i]));
        if (!a || a->destroying || !a->timeline) {
            reg[i] = reg.back();
            reg.pop_back();
            continue;
        }
        if (!director_alive(a->timeline->director_id)) orphaned.push_back({a, a->timeline->director_id});
        else if (a->timeline->pending) anims.push_back(a);
        i++;
    }
    std::vector<int32_t> orphan_ids;
    for (const auto& [a, director] : orphaned) orphan_ids.push_back(a->instance_id);
    for (size_t i = 0; i < orphan_ids.size(); i++) {
        auto* a = fast_object_cast<Animator>(find_object(orphan_ids[i]));
        if (a && a->timeline) release_timeline(a, a->timeline->director_id);
    }
    std::sort(anims.begin(), anims.end(), [](const Animator* x, const Animator* y) { return x->creation < y->creation; });
    std::vector<int32_t> ids;
    for (Animator* a : anims) ids.push_back(a->instance_id);
    for (int32_t id : ids) {
        auto* a = fast_object_cast<Animator>(find_object(id));
        if (!a || a->destroying || !a->timeline) continue;
        if (!animator_runs(a)) {
            a->timeline->pending = false;
            continue;
        }
        apply_timeline(a, -1);
    }
}

void set_timeline_pose(Animator* a, int32_t director_id, std::vector<std::vector<TimelineSample>> layers) {
    if (!a || a->destroying) return;
    if (!a->timeline || a->timeline->director_id != director_id) {
        // Another director's tracks had it: they let go first.
        if (a->timeline) release_timeline(a, a->timeline->director_id);
        if (find_object(a->instance_id) != a || a->destroying) return;
        a->timeline = std::make_shared<TimelineRuntime>();
        a->timeline->director_id = director_id;
        std::vector<int32_t>& reg = timeline_animators();
        if (std::find(reg.begin(), reg.end(), a->instance_id) == reg.end()) reg.push_back(a->instance_id);
    }
    a->timeline->layers = std::move(layers);
    a->timeline->pending = true;
}

int32_t timeline_director(const Animator* a) { return a && a->timeline ? a->timeline->director_id : 0; }

void apply_timeline_now(Animator* a) {
    if (!a || a->destroying || !a->timeline || !a->timeline->pending) return;
    if (!animator_runs(a)) return;  // applied when it runs again, as in the update
    apply_timeline(a, -1);
}

void release_timeline(Animator* a, int32_t director_id) {
    if (!a || !a->timeline || a->timeline->director_id != director_id) return;
    // The graph leaves its last pose in the scene. When keepAnimatorStateOnDisable is false (the
    // default), Unity refreshes the controller's scene defaults from the live scene so WriteDefaults
    // states omitting Timeline-animated properties retain the outgoing pose (tests/conformance
    // timeline-handoff-enabled, timeline-rebind-handoff-*). When keepAnimatorStateOnDisable is true,
    // the original controller defaults are preserved (timeline-handoff-keep,
    // timeline-rebind-handoff-keep-rebind). In both cases, invalidate cached write/hold state so the
    // controller writes cleanly on its next evaluation (deferred until EvaluatingScope exits if
    // called reentrantly during controller evaluation).
    if (!a->destroying && a->runtime) {
        const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
        AnimatorRuntime& rt = *hold;
        if (!a->keep_state_on_disable) refresh_binding_defaults(rt);
        if (rt.bound) {
            if (rt.evaluating) rt.pending_timeline_release = true;
            else resume_binding(rt);
        }
    }
    a->timeline.reset();
    std::vector<int32_t>& reg = timeline_animators();
    reg.erase(std::remove(reg.begin(), reg.end(), a->instance_id), reg.end());
}

void prune_timeline_clips(Animator* a, int32_t director_id, const TimelinePruneSpec& spec) {
    if (!a || a->destroying || !a->timeline || a->timeline->director_id != director_id) return;
    TimelineRuntime* tl = a->timeline.get();
    if (tl->rt.evaluating) {
        // Mark retired slots immediately (without resizing rt.slots during iteration) so the in-flight
        // write loop skips detached properties right away; DeferredPruneGuard compacts them on exit.
        strip_detached_pending_samples(tl, spec);
        if (tl->rt.bound && !tl->rt.slots.empty()) {
            const std::vector<uint8_t> keep_slot = compute_keep_slots(a, tl, spec);
            for (size_t si = 0; si < tl->rt.slots.size(); si++) tl->rt.slots[si].retired = !keep_slot[si];
            refresh_controller_defaults_for_retired_slots(a, tl->rt, keep_slot);
        }
        tl->prune_epoch++;
        tl->pending_prune = true;
        tl->pending_prune_spec = spec;
        return;
    }
    prune_timeline_clips_impl(a, tl, spec);
}

}  // namespace radical::anim

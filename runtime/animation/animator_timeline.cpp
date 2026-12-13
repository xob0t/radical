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
void apply_timeline(Animator* a) {
    const std::shared_ptr<TimelineRuntime> hold = a->timeline;
    TimelineRuntime* tl = hold.get();
    if (!tl || tl->rt.evaluating) return;
    tl->pending = false;
    AnimatorRuntime& rt = tl->rt;
    EvaluatingScope scope(&rt);
    const int32_t id = a->instance_id;
    auto still_ours = [&]() { return find_object(id) == a && a->timeline.get() == tl; };
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    if (!root) return;
    if (!rt.bound) {
        rt.bound = true;
        rt.root_motion = false;
        rt.slot_keys_built = true;
        rt.paths.clear();
        collect_paths_full(root, 0xffffffffu, false, rt.paths, 0);
        rt.paths_full = true;
    }

    const uint32_t out_stamp = ++rt.stamp;
    std::vector<float>& values = scope.scratch->values;
    std::vector<int32_t>& touched = scope.scratch->touched;
    for (const std::vector<TimelineSample>& layer : tl->layers) {
        const uint32_t layer_stamp = ++rt.stamp;
        touched.clear();
        for (const TimelineSample& smp : layer) {
            Object* clip_obj = find_object(smp.clip_id);
            auto* clip = (clip_obj && clip_obj->class_id == ClassID::AnimationClip)
                             ? static_cast<AnimationClip*>(clip_obj)
                             : nullptr;
            if (!clip || clip->destroying || !clip->data || smp.weight <= 0.0f) continue;
            auto cs = rt.clip_slots.find(clip->instance_id);
            if (cs == rt.clip_slots.end()) {
                std::vector<int32_t> per;
                per.reserve(clip->data->bindings.size());
                for (size_t bi = 0; bi < clip->data->bindings.size(); bi++)
                    per.push_back(bind_one(a, rt, *clip->data, bi, clip->data->bindings[bi], 0));
                static const bool trace = env_switch("RADICAL_ANIM_TRACE", false);
                if (trace) {
                    size_t bound = 0;
                    for (int32_t si : per) bound += si >= 0;
                    RLOG("anim", "timeline bound '%s' clip '%s': %zu of %zu bindings, %zu properties", a->name.c_str(),
                         clip->name.c_str(), bound, per.size(), rt.slots.size());
                }
                cs = rt.clip_slots.emplace(clip->instance_id, std::move(per)).first;
            }
            const ClipData& d = *clip->data;
            if (d.bindings.empty()) continue;
            values.resize(d.curve_count());
            d.sample(smp.time, values.data());
            // Timeline's root transform offsets (TimelineSample.root_offset): the root's position and rotation become
            // offset_pos + offset_rot * value, each channel the clip doesn't key starting from the root's rest value.
            int32_t root_ps = -1, root_qs = -1;
            Vector3 root_pos{0, 0, 0};
            Quaternion root_rot{0, 0, 0, 1};
            if (smp.root_offset) {
                auto root_value = [&](const float* vals, const Binding& b, Vector3& p, Quaternion& q) {
                    const float* c = &vals[b.first_curve];
                    if (b.attribute == kTransformPosition) p = {c[0], c[1], c[2]};
                    else if (b.attribute == kTransformRotation) q = {c[0], c[1], c[2], c[3]};
                    else q = euler_to_quat(c[0], c[1], c[2]);
                };
                auto ri_it = rt.root_clips.find(clip->instance_id);
                if (ri_it == rt.root_clips.end()) {
                    AnimatorRuntime::RootClipInfo info;
                    for (size_t bi = 0; bi < d.bindings.size(); bi++) {
                        const Binding& b = d.bindings[bi];
                        if (b.type_id != 4 || b.path != 0 || b.is_pptr) continue;
                        if (b.attribute == kTransformPosition) info.pos_bi = int32_t(bi);
                        else if (b.attribute == kTransformRotation || b.attribute == kTransformEuler) info.rot_bi = int32_t(bi);
                    }
                    if (info.pos_bi >= 0 || info.rot_bi >= 0) {
                        std::vector<float> first(d.curve_count());
                        d.sample(0.0f, first.data());  // clip-local, as the timeline samples it
                        if (info.pos_bi >= 0) root_value(first.data(), d.bindings[size_t(info.pos_bi)], info.p0, info.q0);
                        if (info.rot_bi >= 0) root_value(first.data(), d.bindings[size_t(info.rot_bi)], info.p0, info.q0);
                    }
                    ri_it = rt.root_clips.emplace(clip->instance_id, info).first;
                }
                const AnimatorRuntime::RootClipInfo& ri = ri_it->second;
                // AnimationPlayableAsset.HasRootTransforms: a clip that animates neither the root's position nor its
                // rotation gets no offset.
                const bool has_root = ri.pos_bi >= 0 || ri.rot_bi >= 0;
                auto root_slot = [&](int32_t& cached, uint32_t attr, Kind kind) {
                    if (cached == -2) {
                        Binding b;
                        b.path = 0;
                        b.type_id = 4;
                        b.attribute = attr;
                        b.curves = attr == kTransformRotation ? 4 : 3;
                        cached = bind_one_resolved(rt, root, b, nullptr, 0);
                    }
                    return cached >= 0 && rt.slots[size_t(cached)].kind == kind ? cached : -1;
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
                if (ri.pos_bi >= 0) root_value(values.data(), d.bindings[size_t(ri.pos_bi)], root_pos, root_rot);
                if (ri.rot_bi >= 0) root_value(values.data(), d.bindings[size_t(ri.rot_bi)], root_pos, root_rot);
                if (smp.remove_start) {  // keyed channels relative to the clip's first frame; unkeyed ones stay at rest
                    const Quaternion q0 = ri.rot_bi >= 0 ? ri.q0 : Quaternion{0, 0, 0, 1};
                    const Quaternion inv0{-q0.x, -q0.y, -q0.z, q0.w};
                    if (ri.pos_bi >= 0)
                        root_pos = rotate(inv0, {root_pos.x - ri.p0.x, root_pos.y - ri.p0.y, root_pos.z - ri.p0.z});
                    if (ri.rot_bi >= 0) root_rot = inv0 * root_rot;
                }
                const Vector3 r = rotate(smp.offset_rot, root_pos);
                root_pos = {smp.offset_pos.x + r.x, smp.offset_pos.y + r.y, smp.offset_pos.z + r.z};
                root_rot = smp.offset_rot * root_rot;
            }
            for (size_t bi = 0; bi < d.bindings.size() && bi < cs->second.size(); bi++) {
                const int32_t si = cs->second[bi];
                if (si < 0) continue;
                Slot& s = rt.slots[size_t(si)];
                if (s.kind == Kind::Root) continue;
                const Binding& b = d.bindings[bi];
                float v[4] = {0, 0, 0, 0};
                int32_t obj = 0;
                if (si == root_ps || si == root_qs) continue;  // written below, with the offsets
                if (b.is_pptr) {
                    Object* o = d.resolve_pptr(int32_t(std::lround(values[b.first_curve])));
                    obj = o ? o->instance_id : 0;
                } else if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                    const Quaternion q = euler_to_quat(values[b.first_curve], values[b.first_curve + 1],
                                                       values[b.first_curve + 2]);
                    v[0] = q.x, v[1] = q.y, v[2] = q.z, v[3] = q.w;
                } else {
                    for (int k = 0; k < b.curves && k < 4; k++) v[k] = values[b.first_curve + uint32_t(k)];
                    if (s.kind == Kind::Rotation) normalize_quat(v);
                }
                SlotBlend& sb = rt.slot_blends[size_t(si)];
                if (sb.layer_stamp != layer_stamp) touched.push_back(si);
                accumulate(s, sb, layer_stamp, v, nullptr, smp.weight, b.is_pptr, obj, 0);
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
            if (s.out_stamp == out_stamp) {
                std::memcpy(base, sb.out, sizeof base);
                base_obj = sb.out_obj;
            } else {
                std::memcpy(base, s.def, sizeof base);
                base_obj = s.def_obj;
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
                if (s.kind == Kind::Rotation) {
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
            s.out_stamp = out_stamp;
        }
    }

    // The scene: every property the tracks' clips bind, the default where no clip animates it now.
    std::vector<int32_t>& applied_scripts = scope.scratch->applied_scripts;
    applied_scripts.clear();
    for (size_t si = 0; si < rt.slots.size(); si++) {
        Slot& s = rt.slots[si];
        if (s.kind == Kind::Root) continue;
        Object* o = slot_target(s);
        if (!o) continue;
        const bool animated = s.out_stamp == out_stamp;
        const SlotBlend& sb = rt.slot_blends[si];
        float v[4];
        std::memcpy(v, animated ? sb.out : s.def, sizeof v);
        const int32_t obj = animated ? sb.out_obj : s.def_obj;
        const Kind kind = s.kind;
        const Property* prop = s.prop;
        const int32_t target = s.target;
        const bool changed = write_slot(s, o, v, obj);
        if (changed) {
            if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) applied_scripts.push_back(target);
            if (slot_may_run_scripts(kind, prop) && !still_ours()) return;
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
            const MethodInfo* m = w ? cached_on_did_apply(o->managed_class.load()) : nullptr;
            if (m) {
                managed::invoke(m, w, nullptr, "OnDidApplyAnimationProperties");
                if (!still_ours()) return;
            }
        }
    }
}

bool director_alive(int32_t id) {
    Object* o = find_object(id);
    return o && !o->destroying && o->class_id == ClassID::PlayableDirector;
}

}  // namespace

// The Animators directors hold, once the controllers have run: a destroyed director's Animators are let go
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
        apply_timeline(a);
    }
}

// The controller's first run after a director let go of its Animator (release_timeline): what only the tracks
// animated goes back to its value from before they bound, then the controller writes its own output.
void write_released_defaults(Animator* a) {
    const std::shared_ptr<TimelineRuntime> hold = std::move(a->released_timeline);
    if (!hold || !hold->rt.bound) return;
    const int32_t id = a->instance_id;
    for (const Slot& s : hold->rt.slots) {
        if (s.kind == Kind::Root) continue;
        if (Object* o = slot_target(s)) {
            if (write_slot(s, o, s.def, s.def_obj) && slot_may_run_scripts(s.kind) && find_object(id) != a) return;
        }
    }
}

void set_timeline_pose(Animator* a, int32_t director_id, std::vector<std::vector<TimelineSample>> layers) {
    if (!a || a->destroying) return;
    if (!a->timeline || a->timeline->director_id != director_id) {
        // Another director's tracks had it: they let go first.
        if (a->timeline) release_timeline(a, a->timeline->director_id);
        if (find_object(a->instance_id) != a || a->destroying) return;
        // A new graph takes the Animator before its controller ran: nothing goes back in between.
        a->released_timeline.reset();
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
    apply_timeline(a);
}

void release_timeline(Animator* a, int32_t director_id) {
    if (!a || !a->timeline || a->timeline->director_id != director_id) return;
    // Unity's AnimationTracks don't revert. Without a controller nothing writes what they animated once the output is
    // gone, so it keeps the last pose. With one, the state machine takes over again and always writes its whole
    // binding, so what only the tracks animated goes back to its default at the controller's next update (Unity's
    // Timeline team: "Timeline interrupts the state machine, but returns to it when the timeline completes"; "the
    // animator controller always writes something, even if write defaults is off"). Until then the last pose stays,
    // so a stopped handler or an OnDisable in the same frame reads it.
    std::shared_ptr<TimelineRuntime> hold = std::move(a->timeline);
    a->timeline.reset();
    std::vector<int32_t>& reg = timeline_animators();
    reg.erase(std::remove(reg.begin(), reg.end(), a->instance_id), reg.end());
    if (a->controller && hold && hold->rt.bound && !a->destroying) a->released_timeline = std::move(hold);
}

}  // namespace radical::anim

// The Animator's state machines and its evaluation into the scene (animation/animation.h).
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define RADICAL_ANIM_NEON 1
#else
#define RADICAL_ANIM_NEON 0
#endif

#include "animation/animation.h"
#ifdef RADICAL_PHYSICS3D
#include "physics3d/rigidbody.h"
#endif
#include "animation/animator_internal.h"
#include "animation/data.h"
#include "animation/legacy.h"
#include "animation/humanoid.h"
#include "assets/asset_objects.h"
#include "core/det_math.h"
#include "core/env_switch.h"
#include "core/frame_workers.h"
#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "player/active.h"
#include "player/player.h"
#include "player/timing.h"
#include "render/camera.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/visibility.h"
#include "render/ui.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"
#include "core/mutex.h"

namespace radical::anim {

std::vector<std::unique_ptr<EvalScratch>>& eval_scratch_pool() {
    static auto* pool = new std::vector<std::unique_ptr<EvalScratch>>();
    return *pool;
}

namespace {

inline int32_t round_pptr_index(float f) { return f >= 0.0f ? int32_t(f + 0.5f) : int32_t(f - 0.5f); }

EventObserver g_event_observer = nullptr;

// Unchanged-write skipping (RADICAL_ANIM_SKIP_UNCHANGED, default on) and bone TRS write epsilon
// (RADICAL_ANIM_WRITE_EPS: 0 in deterministic mode / PC default; 1e-5 on Vita real-time runs to
// skip sub-epsilon bone Transform writes and mark_dirty cascades during slow-motion while state
// time still advances accurately and sb.last_v tracks the last written pose so drift never accumulates).
int g_skip_unchanged_override = -1;  // -1: read env, 0: off, 1: on
float g_write_eps_override = -1.0f;  // <0: read env/default, >=0: explicit eps
SkipWriteStats g_skip_stats{};
CullingCacheStats g_culling_stats{};

bool skip_unchanged_enabled() {
    if (g_skip_unchanged_override >= 0) return g_skip_unchanged_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_ANIM_SKIP_UNCHANGED", true);
        if (!on) RLOG("anim", "unchanged write skipping off (RADICAL_ANIM_SKIP_UNCHANGED=0)");
    }
    return on != 0;
}

float anim_write_eps() {
    if (g_write_eps_override >= 0.0f) return g_write_eps_override;
    static const float env_eps = []() -> float {
        const char* s = std::getenv("RADICAL_ANIM_WRITE_EPS");
        if (!s || !*s) return -1.0f;
        char* end = nullptr;
        const float v = std::strtof(s, &end);
        if (end == s || !std::isfinite(v) || v < 0.0f) return 0.0f;
        return v;
    }();
    if (env_eps >= 0.0f) return env_eps;
#if defined(__vita__)
    return player::timing::deterministic() ? 0.0f : 1e-5f;
#else
    return 0.0f;
#endif
}

inline bool vec3_within(const float* a, const float* b, float eps) {
    if (eps <= 0.0f) return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
    return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps && std::fabs(a[2] - b[2]) <= eps;
}

inline bool quat_within(const float* a, const float* b, float eps) {
    if (eps <= 0.0f) return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
    if (std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps && std::fabs(a[2] - b[2]) <= eps &&
        std::fabs(a[3] - b[3]) <= eps)
        return true;
    return std::fabs(a[0] + b[0]) <= eps && std::fabs(a[1] + b[1]) <= eps && std::fabs(a[2] + b[2]) <= eps &&
           std::fabs(a[3] + b[3]) <= eps;
}

inline bool slot_value_matches(const Slot& s, const float* a, int32_t a_obj, const float* b, int32_t b_obj,
                               float eps = 0.0f) {
    switch (s.kind) {
        case Kind::Active:
        case Kind::BehaviourEnabled:
        case Kind::RendererEnabled: return float_to_bool(a[0]) == float_to_bool(b[0]);
        case Kind::Sprite: return a_obj == b_obj;
        case Kind::Position:
        case Kind::Scale: return vec3_within(a, b, eps);
        case Kind::Rotation: return quat_within(a, b, eps);
        case Kind::FloatField:
        case Kind::Registered:
        case Kind::Material: return a[0] == b[0];
        default: return false;
    }
}

// ---- helpers ----

using unity_math::kDeg2Rad;

}  // namespace

Quaternion euler_to_quat(uint8_t order, float x, float y, float z) {
    const float hx = x * kDeg2Rad * 0.5f, hy = y * kDeg2Rad * 0.5f, hz = z * kDeg2Rad * 0.5f;
    const detmath::SinCos sx = detmath::sincos(hx), sy = detmath::sincos(hy), sz = detmath::sincos(hz);
    // Expand (qa * qb) * qc in product-axis coordinates, keeping the original
    // grouping of the products. Odd axis permutations reverse the cross terms.
    auto product = [](detmath::SinCos a, detmath::SinCos b, detmath::SinCos c, bool odd) {
        const float ac = a.s * b.c, bc = a.c * b.s, ss = a.s * b.s, cc = a.c * b.c;
        const float signed_s = odd ? -c.s : c.s;
        return Quaternion{ac * c.c + bc * signed_s, bc * c.c - ac * signed_s,
                          cc * c.s + (odd ? -ss : ss) * c.c, cc * c.c - ss * signed_s};
    };
    // RotationOrder applies the first axis last in the product. Unknown orders use ZXY.
    switch (order) {
        case 0: { const auto q = product(sz, sy, sx, true); return {q.z, q.y, q.x, q.w}; }   // XYZ
        case 1: { const auto q = product(sy, sz, sx, false); return {q.z, q.x, q.y, q.w}; }  // XZY
        case 2: { const auto q = product(sx, sz, sy, true); return {q.x, q.z, q.y, q.w}; }   // YZX
        case 3: { const auto q = product(sz, sx, sy, false); return {q.y, q.z, q.x, q.w}; }  // YXZ
        case 5: return product(sx, sy, sz, false);                                           // ZYX
        default: { const auto q = product(sy, sx, sz, true); return {q.y, q.x, q.z, q.w}; }  // ZXY
    }
}

namespace {

float frac(float x) { return x - std::floor(x); }

const AnimatorRuntime* rt_of(const Animator* a) { return a ? a->runtime.get() : nullptr; }

const ControllerData* data_ptr_of(const RuntimeAnimatorController* c) {
    for (int depth = 0; c && depth < 8; depth++) {
        if (c->data) return c->data.get();
        c = c->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(c->base_controller)) ? c->base_controller
                                                                                                    : nullptr;
    }
    return nullptr;
}

std::shared_ptr<const ControllerData> data_of(const RuntimeAnimatorController* c) {
    for (int depth = 0; c && depth < 8; depth++) {
        if (c->data) return c->data;
        c = c->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(c->base_controller)) ? c->base_controller
                                                                                                    : nullptr;
    }
    return nullptr;
}

uint64_t override_chain_version(const RuntimeAnimatorController* c) {
    if (!c) return 0;
    if (c->data) return c->overrides.version();
    // Chained AnimatorOverrideControllers: walk every live link (cycle-safe, matching data_of())
    // so mutating or re-chaining any intermediate override controller invalidates cached jobs/poses.
    const RuntimeAnimatorController* seen[8];
    uint64_t h = 0x9e3779b97f4a7c15ull;
    auto mix = [&](uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    const RuntimeAnimatorController* cur = c;
    for (int depth = 0; cur && depth < 8; ++depth) {
        for (int i = 0; i < depth; ++i) {
            if (seen[i] == cur) {
                mix(0xdeadbeefull);
                return h ? h : 1ull;
            }
        }
        seen[depth] = cur;
        mix(uint64_t(uintptr_t(cur)));
        mix(uint64_t(uint32_t(cur->instance_id)));
        mix(cur->overrides.version());
        if (cur->data) break;
        const auto* next = cur->base_controller;
        cur = (next && object_from_ptr(reinterpret_cast<intptr_t>(next))) ? next : nullptr;
    }
    return h ? h : 1ull;
}

// ---- runtime lifetime ----

constexpr size_t kMaxPooledAnimatorRuntimes = 16;

std::vector<std::shared_ptr<AnimatorRuntime>>& runtime_pool() {
    static auto* pool = new std::vector<std::shared_ptr<AnimatorRuntime>>();
    return *pool;
}

std::shared_ptr<AnimatorRuntime> acquire_runtime() {
    if (!profile::detail::g_main_set.load(std::memory_order_relaxed) || profile::on_main()) {
        auto& pool = runtime_pool();
        if (!pool.empty()) {
            std::shared_ptr<AnimatorRuntime> rt = std::move(pool.back());
            pool.pop_back();
            return rt;
        }
    }
    return std::make_shared<AnimatorRuntime>();
}

void drop_runtime(std::shared_ptr<AnimatorRuntime>& slot) {
    if (!slot) return;
    std::shared_ptr<AnimatorRuntime> rt = std::move(slot);
    if (rt.use_count() == 1 && !rt->evaluating &&
        (!profile::detail::g_main_set.load(std::memory_order_relaxed) || profile::on_main())) {
        auto& pool = runtime_pool();
        if (pool.size() < kMaxPooledAnimatorRuntimes) {
            rt->data.reset();
            rt->controller_id = 0;
            rt->machines.clear();
            rt->layer_weights.clear();
            rt->fval.clear();
            rt->ival.clear();
            rt->bval.clear();
            rt->param_version = 1;
            rt->paused.valid = false;
            rt->fired_triggers.clear();
            rt->layer_len_cache.clear();
            rt->bound = false;
            rt->paths_full = false;
            rt->slot_keys_built = false;
            rt->pending_timeline_release = false;
            rt->root_motion = false;
            rt->has_on_animator_move = false;
            rt->was_active = false;
            rt->prebound_only = false;
            rt->prebound_defs.clear();
            rt->revalidate = false;
            rt->slots.clear();
            rt->slot_blends.clear();
            rt->compiled_plan.reset();
            rt->bind_cache_ref.reset();
            rt->compiled_unique_slots.clear();
            rt->clip_slots.clear();
            rt->last_clip_id = 0;
            rt->last_compiled_map = nullptr;
            rt->last_direct_slots = nullptr;
            rt->fast_clip_maps.clear();
            rt->last_fast_clip_id = 0;
            rt->last_fast_clip = nullptr;
            rt->clip_cursors.clear();
            rt->cached_controller = nullptr;
            rt->cached_data_owner = nullptr;
            rt->cached_controller_epoch = 0;
            rt->clip_cache.clear();
            rt->root_clips.clear();
            rt->root_pos_slot = -2;
            rt->root_rot_slot = -2;
            rt->slot_keys.clear();
            rt->path_snapshot.clear();
            rt->paths.clear();
            rt->renderers.clear();
            rt->renderer_ptrs.clear();
            rt->renderer_ptrs_epoch = 0;
            rt->last_visible_renderer = 0;
            rt->stamp = 0;
            rt->skippable_domain_mask = 0;
            rt->has_script_non_skippable = false;
            rt->has_callback_capable_slot = false;
            rt->written_valid = false;
            rt->slots_out_synced = true;
            rt->non_skippable_slots.clear();
            rt->multi_pose.machines.clear();
            rt->multi_pose.layer_weights.clear();
            invalidate_single_cache(*rt);
            rt->delta_position = {0, 0, 0};
            rt->delta_rotation = {0, 0, 0, 1};
            rt->velocity = {0, 0, 0};
            pool.push_back(std::move(rt));
            return;
        }
    }
}

void init_runtime(Animator* a) {
    std::shared_ptr<const ControllerData> data = data_of(a->controller);
    if (!data) {
        drop_runtime(a->runtime);
        return;
    }
    auto rt = acquire_runtime();
    rt->data = std::move(data);
    rt->controller_id = a->controller ? a->controller->instance_id : 0;
    const ControllerData& d = *rt->data;
    rt->machines.assign(d.state_machines.size(), MachineRuntime{});
    rt->layer_weights.resize(d.layers.size());
    rt->layer_len_cache.assign(d.layers.size(), AnimatorRuntime::LayerLengthCache{});
    for (size_t i = 0; i < d.layers.size(); i++) rt->layer_weights[i] = i == 0 ? 1.0f : d.layers[i].default_weight;
    rt->fval.resize(d.parameters.size());
    rt->ival.resize(d.parameters.size());
    rt->bval.resize(d.parameters.size());
    rt->param_version = 1;
    for (size_t i = 0; i < d.parameters.size(); i++) {
        rt->fval[i] = d.parameters[i].default_float;
        rt->ival[i] = d.parameters[i].default_int;
        rt->bval[i] = d.parameters[i].default_bool;
    }
    // The entry states are entered at once, with the default parameters, so state queries see them before the
    // first update; that update goes through Entry again with the parameters scripts have set by then.
    for (size_t l = 0; l < d.layers.size(); l++) {
        const uint32_t m = d.layers[l].state_machine;
        if (m >= d.state_machines.size() || rt->machines[m].started) continue;
        rt->machines[m].started = true;
        rt->machines[m].entry_pending = true;
        rt->machines[m].cur = make_playing(entry_state(*rt, m, false), 0);
    }
    a->runtime = std::move(rt);
}

AnimatorRuntime* runtime_fast(Animator* a, uint64_t asset_epoch, bool existing_only = false) {
    if (!a) return nullptr;
    AnimatorRuntime* rt = a->runtime.get();
    if (rt && asset_epoch != 0 && a->controller && a->controller == rt->cached_controller &&
        rt->cached_controller_epoch == asset_epoch && !a->controller->destroyed && !a->controller->destroying &&
        rt->controller_id == a->controller->instance_id) {
        if (a->controller->data) {
            if (rt->data.get() == a->controller->data.get()) return rt;
        } else if (rt->cached_data_owner && a->controller->base_controller == rt->cached_data_owner &&
                   !rt->cached_data_owner->destroyed && !rt->cached_data_owner->destroying &&
                   rt->cached_data_owner->data && rt->data.get() == rt->cached_data_owner->data.get()) {
            return rt;
        }
    }
    if (!controller_live(a)) {
        if (!existing_only && a->runtime) drop_runtime(a->runtime);
        return nullptr;
    }
    if (rt && (rt->controller_id != a->controller->instance_id || rt->data.get() != data_ptr_of(a->controller))) {
        if (existing_only) return nullptr;
        drop_runtime(a->runtime);
        rt = nullptr;
    }
    if (!rt) {
        if (existing_only) return nullptr;
        init_runtime(a);
        rt = a->runtime.get();
    }
    if (rt && asset_epoch != 0 && a->controller) {
        if (a->controller->data) {
            rt->cached_controller = a->controller;
            rt->cached_data_owner = nullptr;
            rt->cached_controller_epoch = asset_epoch;
        } else if (a->controller->base_controller &&
                   object_from_ptr(reinterpret_cast<intptr_t>(a->controller->base_controller)) &&
                   a->controller->base_controller->data) {
            rt->cached_controller = a->controller;
            rt->cached_data_owner = a->controller->base_controller;
            rt->cached_controller_epoch = asset_epoch;
        }
    }
    return rt;
}

AnimatorRuntime* runtime(Animator* a) { return runtime_fast(a, anim_asset_retire_epoch()); }

// Fast-path validation for a cached Tier-1 ParameterCurvePlan across base controllers and
// arbitrary-depth AnimatorOverrideController chains without calling ensure_bindings().
static bool parameter_curve_plan_fast_valid(const RuntimeAnimatorController* ctrl, const ParameterCurvePlan* plan,
                                            const ControllerData* rt_data, uint64_t cur_asset_epoch,
                                            uint64_t cur_mut_epoch) {
    if (!plan || plan->data != rt_data || plan->anim_asset_epoch != cur_asset_epoch ||
        plan->clip_mutation_epoch != cur_mut_epoch)
        return false;
    if (!plan->is_override) {
        return plan->owner == ctrl && ctrl->data.get() == rt_data && ctrl->overrides.empty() &&
               plan->clip_sigs.size() == ctrl->clips.size();
    }
    const size_t n = plan->chain_sigs.size();
    if (n == 0) return false;
    const RuntimeAnimatorController* cur = ctrl;
    for (size_t i = 0; i < n; ++i) {
        const auto& sig = plan->chain_sigs[i];
        if (cur != sig.ctrl || cur->overrides.version() != sig.override_version) return false;
        if (i + 1 < n) {
            if (cur->data) return false;
            cur = cur->base_controller;
            if (!cur) return false;
        }
    }
    return cur == plan->owner && cur->data.get() == rt_data && plan->clip_sigs.size() == cur->clips.size();
}

static bool compiled_plan_fast_valid(const RuntimeAnimatorController* ctrl, const CompiledControllerBindings* plan,
                                     const ControllerData* rt_data, uint64_t cur_asset_epoch,
                                     uint64_t cur_mut_epoch) {
    if (!ctrl || !plan || plan->data != rt_data || plan->anim_asset_epoch != cur_asset_epoch ||
        plan->clip_mutation_epoch != cur_mut_epoch)
        return false;
    if (!plan->is_override) {
        return plan->owner == ctrl && ctrl->data.get() == rt_data && ctrl->overrides.empty() &&
               plan->clip_sigs.size() == ctrl->clips.size();
    }
    const size_t n = plan->chain_sigs.size();
    if (n == 0) return false;
    const RuntimeAnimatorController* cur = ctrl;
    for (size_t i = 0; i < n; ++i) {
        const auto& sig = plan->chain_sigs[i];
        if (cur != sig.ctrl || cur->overrides.version() != sig.override_version) return false;
        if (i + 1 < n) {
            if (cur->data) return false;
            cur = cur->base_controller;
            if (!cur) return false;
        }
    }
    return cur == plan->owner && cur->data.get() == rt_data && plan->clip_sigs.size() == cur->clips.size();
}

// Parameter control covers the effective clips of the entire controller, even
// before the first evaluation or while playing a state with no keyed floats.
static const ParameterCurvePlan* parameter_plan(Animator* a, AnimatorRuntime& rt, bool allow_rebind = true) {
    auto* ctrl = a->controller;
    if (!ctrl) return nullptr;
    const uint64_t cur_asset_epoch = anim_asset_retire_epoch();
    const uint64_t cur_mut_epoch = clip_data_mutation_epoch();
    const ParameterCurvePlan* plan = ctrl->param_curve_plan.get();
    if (!parameter_curve_plan_fast_valid(ctrl, plan, rt.data.get(), cur_asset_epoch, cur_mut_epoch))
        plan = parameter_curve_plan(ctrl).get();  // held by the controller

    // An override can remove the last clip driving a parameter. Release it at
    // its authored default and remove the stale slot before the next script write.
    const auto* previous = rt.compiled_plan.get();
    if (previous && plan && !rt.evaluating && previous->curve_parameters != plan->curve_parameters) {
        if (!allow_rebind) return nullptr;
        for (size_t i = 0; i < previous->curve_parameters.size(); ++i) {
            if (!previous->curve_parameters[i] || plan->controls(i)) continue;
            rt.fval[i] = rt.data->parameters[i].default_float;
            ++rt.param_version;
        }
        std::vector<Slot> old_slots;
        rebind_kept(a, rt, old_slots);
    }
    return plan;
}

// ---- evaluation ----

void gather(Animator* a, AnimatorRuntime& rt, int32_t layer, LayerMotions& out, std::vector<Leaf>& leaves,
            float& layer_weight, uint64_t asset_epoch) {
    out.list.clear();
    out.state_weight[0] = 1, out.state_weight[1] = 0;
    out.state_wd[0] = out.state_wd[1] = true;
    out.wd_weight = 1;
    const StateMachine* sm = machine_of(rt, layer);
    const MachineRuntime* m = machine_rt(rt, layer);
    if (!sm || !m) return;
    const uint32_t motion_set = rt.data->layers[size_t(layer)].motion_set;
    // A state's clips. Weight 0 (a transition's first step, a state left this step) still fires their events.
    auto add = [&](const Playing& p, float sw, uint8_t which) {
        const State* st = state_at(*sm, p.state);
        if (!st) return;
        const BlendTree* tree = st->tree(motion_set);
        if (!tree || tree->nodes.empty()) {
            // An empty upper state with Write Defaults fades the whole layer
            // against the pose below. With Write Defaults off, Unity instead
            // mixes in the bind pose, as for a clip missing this binding.
            // Dropped states (which == 2) contribute events only.
            if (layer > 0 && which < 2 && m->in_transition) {
                if (st->write_defaults) {
                    layer_weight *= out.state_weight[1 - which];
                    out.state_wd[which] = false;
                } else {
                    out.state_wd[which] = true;
                }
            }
            return;
        }
        const float offset = state_cycle_offset(rt, *st);
        const float dir = state_clip_dir(*st);
        const float prev_nt = dir * p.prev;
        const float nt = dir * p.time;
        const bool events_only = sw <= 0.0f;
        if (tree->nodes[0].children.empty()) {
            const BlendNode& leaf = tree->nodes[0];
            AnimationClip* c = resolve_clip_fast(a->controller, &rt, leaf.clip_index, asset_epoch);
            if (!c) return;
            const auto& cd = c->ensure_bindings();
            if (!cd) return;
            if (events_only && cd->events.empty()) return;
            out.list.push_back({c, cd.get(), events_only ? 0.0f : sw, prev_nt, nt, p.fresh, c->loop_time,
                                c->length, offset + leaf.cycle_offset, which, events_only, leaf.clip_index});
            return;
        }
        const std::vector<Leaf>* active_leaves = nullptr;
        if (which < 2) active_leaves = cached_blend_leaves(rt, layer, int(which), p.state, a->controller);
        if (!active_leaves) {
            leaves.clear();
            collect_leaves(rt, *tree, 0, 1.0f, 0, leaves);
            active_leaves = &leaves;
        }
        for (const Leaf& l : *active_leaves) {
            AnimationClip* c = resolve_clip_fast(a->controller, &rt, l.clip_index, asset_epoch);
            if (!c || l.weight <= 0.0f) continue;
            const auto& cd = c->ensure_bindings();
            if (!cd) continue;
            if (events_only && cd->events.empty()) continue;
            out.list.push_back({c, cd.get(), events_only ? 0.0f : sw * l.weight, l.sample_time(prev_nt),
                                l.sample_time(nt), p.fresh, c->loop_time, c->length, offset + l.cycle_offset,
                                which, events_only, l.clip_index});
        }
    };
    for (const Playing& p : m->dropped) add(p, 0.0f, 2);
    const State* cur = state_at(*sm, m->cur.state);
    out.state_wd[0] = cur ? cur->write_defaults : true;
    if (m->in_transition) {
        const State* next = state_at(*sm, m->next.state);
        out.state_wd[1] = next ? next->write_defaults : true;
        const float p = std::clamp(m->progress, 0.0f, 1.0f);
        out.state_weight[0] = 1.0f - p;
        out.state_weight[1] = p;
        add(m->cur, 1.0f - p, 0);
        add(m->next, p, 1);
    } else {
        add(m->cur, 1.0f, 0);
    }
    out.wd_weight = (out.state_wd[0] ? out.state_weight[0] : 0.0f) + (out.state_wd[1] ? out.state_weight[1] : 0.0f);
}

// The clip-local time of normalized time nt.
float clip_time(const Contribution& c, float nt) {
    nt += c.cycle_offset;
    const float len = c.length;
    if (c.loop) return frac(nt) * len;
    return std::clamp(nt, 0.0f, 1.0f) * len;
}

// The root curve's position at normalized time nt, unwrapped (each loop adds one cycle's motion).
Vector3 root_at(const Contribution& c, uint32_t first_curve, float nt) {
    const ClipData& d = *c.data;
    auto at = [&](float t) {
        return Vector3{d.sample_curve(first_curve, t), d.sample_curve(first_curve + 1, t),
                       d.sample_curve(first_curve + 2, t)};
    };
    if (!c.loop) return at(std::clamp(nt + c.cycle_offset, 0.0f, 1.0f) * c.length);
    const float x = nt + c.cycle_offset;
    const float cycles = std::floor(x);
    const Vector3 s = at(0), e = at(c.length), p = at(frac(x) * c.length);
    return {(e.x - s.x) * cycles + p.x, (e.y - s.y) * cycles + p.y, (e.z - s.z) * cycles + p.z};
}

}  // namespace

void add_relative_rotation(float* res, const float* base, const float* lv, const float* ref, float lw, bool spherical) {
    // base * (inverse(reference) * value), the difference scaled by the weight from identity.
    const Quaternion r{-ref[0], -ref[1], -ref[2], ref[3]};
    const Quaternion q = r * Quaternion{lv[0], lv[1], lv[2], lv[3]};
    float dq[4] = {q.x * lw, q.y * lw, q.z * lw, (q.w < 0 ? -1.0f : 1.0f) * (1 - lw) + q.w * lw};
    if (spherical) {
        const auto step = unity_math::slerp_unclamped({0,0,0,1}, q, lw);
        dq[0] = step.x, dq[1] = step.y, dq[2] = step.z, dq[3] = step.w;
    } else normalize_quat(dq);
    const Quaternion o = Quaternion{base[0], base[1], base[2], base[3]} * Quaternion{dq[0], dq[1], dq[2], dq[3]};
    res[0] = o.x, res[1] = o.y, res[2] = o.z, res[3] = o.w;
    normalize_quat(res);
}

// Animator Euler layers use the same relative rotation scaling as loop pose correction.
// Unity scales the vector part only, then normalizes the composed rotation.
static void add_euler_delta(float* out, const float* base, const float* value, const float* ref, float weight) {
    const Quaternion delta = Quaternion{-ref[0], -ref[1], -ref[2], ref[3]} *
                             Quaternion{value[0], value[1], value[2], value[3]};
    const Quaternion q = Quaternion{base[0], base[1], base[2], base[3]} *
                         Quaternion{delta.x * weight, delta.y * weight, delta.z * weight, delta.w};
    out[0] = q.x, out[1] = q.y, out[2] = q.z, out[3] = q.w;
    normalize_quat(out);
}

void collect_events(const Component* a, const Contribution& c, std::vector<PendingEvent>& out) {
    const ClipData& d = *c.data;
    if (d.events.empty() || c.length <= 0.0f) return;
    float lo = c.prev_nt + c.cycle_offset, hi = c.nt + c.cycle_offset;
    const bool inclusive = c.fresh;
    if (hi < lo) {
        // Reverse playback: collect events in [hi, lo) (or [hi, lo] when fresh) in descending playback order.
        if (!c.loop) {
            lo = std::clamp(lo, 0.0f, 1.0f);
            hi = std::clamp(hi, 0.0f, 1.0f);
            if (hi == lo && !inclusive) return;
            for (size_t i = d.events.size(); i-- > 0;) {
                const float e = d.events[i].time / c.length;
                if (e >= hi && (inclusive ? e <= lo : e < lo))
                    out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id, {}});
            }
            return;
        }
        const float k0 = std::floor(lo), k1 = std::floor(hi);
        for (int step = 0; step <= 4 && k0 - step >= k1; ++step) {
            const float k = k0 - step;
            const bool inc = inclusive || (k < k0);
            for (size_t i = d.events.size(); i-- > 0;) {
                const float e = k + d.events[i].time / c.length;
                if (e >= hi && (inc ? e <= lo : e < lo))
                    out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id, {}});
            }
        }
        return;
    }
    if (!c.loop) {
        lo = std::clamp(lo, 0.0f, 1.0f);
        hi = std::clamp(hi, 0.0f, 1.0f);
        if (hi == lo && !inclusive) return;
        for (size_t i = 0; i < d.events.size(); i++) {
            const float e = d.events[i].time / c.length;
            if ((inclusive ? e >= lo : e > lo) && e <= hi) out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id, {}});
        }
        return;
    }
    // Looping: every crossing of k + e in (lo, hi], at most a few loops in one step.
    const float k0 = std::floor(lo), k1 = std::floor(hi);
    for (int step = 0; step <= 4 && k0 + step <= k1; ++step) {
        const float k = k0 + step;
        for (size_t i = 0; i < d.events.size(); i++) {
            const float e = k + d.events[i].time / c.length;
            if ((inclusive ? e >= lo : e > lo) && e <= hi) out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id, {}});
        }
    }
}

namespace {

// Adds w * v into acc (a quaternion on the hemisphere of what acc holds so far, when `some` is set).
void add_weighted(const Slot& s, float* acc, bool some, const float* v, float w) {
    if (s.rotation() && some) {
        const float dot = acc[0] * v[0] + acc[1] * v[1] + acc[2] * v[2] + acc[3] * v[3];
        const float sign = dot < 0 ? -1.0f : 1.0f;
        for (int i = 0; i < 4; i++) acc[i] += sign * w * v[i];
    } else {
        for (int i = 0; i < s.width; i++) acc[i] += w * v[i];
    }
}

}  // namespace

// `ref`: the clip's reference pose for an additive layer (null otherwise).
void accumulate(const Slot& s, SlotBlend& sb, uint32_t stamp, const float* v, const float* ref, float w,
                bool discrete_obj, int32_t obj, uint8_t state, Object* obj_ptr) {
    if (sb.layer_stamp != stamp) {
        sb.layer_stamp = stamp;
        sb.acc[0] = sb.acc[1] = sb.acc[2] = sb.acc[3] = 0;
        sb.ref_acc[0] = sb.ref_acc[1] = sb.ref_acc[2] = sb.ref_acc[3] = 0;
        sb.w = 0;
        sb.w_state[0] = sb.w_state[1] = 0;
        sb.obj = 0;
        sb.obj_ptr = nullptr;
        sb.obj_w = -1;
    }
    if (state < 2) sb.w_state[state] += w;
    if (discrete_obj || s.discrete) {
        if (w > sb.obj_w) {
            sb.obj_w = w;
            sb.obj = obj;
            sb.obj_ptr = obj_ptr;
            std::memcpy(sb.acc, v, sizeof(float) * s.width);
        }
        sb.w += w;
        return;
    }
    add_weighted(s, sb.acc, sb.w > 0, v, w);
    if (ref) add_weighted(s, sb.ref_acc, sb.w > 0, ref, w);
    sb.w += w;
}

inline void normalize_quat_inline(float* q) {
#if RADICAL_ANIM_NEON
    const float32x4_t v = vld1q_f32(q);
    const float32x4_t v2 = vmulq_f32(v, v);
    float32x2_t s = vpadd_f32(vget_low_f32(v2), vget_high_f32(v2));
    s = vpadd_f32(s, s);
    // Match scalar threshold `n > 1e-8f` (`n^2 > 1e-16f`): degenerate quaternions map to identity (0,0,0,1).
    const uint32x2_t ok = vand_u32(vcgt_f32(s, vdup_n_f32(1e-16f)),
                                   vcle_f32(s, vdup_n_f32(std::numeric_limits<float>::max())));
    s = vbsl_f32(ok, s, vdup_n_f32(1.0f));
    float32x2_t e = vrsqrte_f32(s);
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(s, e), e));
    e = vmul_f32(e, vrsqrts_f32(vmul_f32(s, e), e));
    const float32x4_t identity = vsetq_lane_f32(1.0f, vdupq_n_f32(0.0f), 3);
    vst1q_f32(q, vbslq_f32(vcombine_u32(ok, ok), vmulq_lane_f32(v, e, 0), identity));
#else
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 1e-8f && std::isfinite(n)) {
        q[0] /= n;
        q[1] /= n;
        q[2] /= n;
        q[3] /= n;
    } else {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
    }
#endif
}

void normalize_quat(float* q) { normalize_quat_inline(q); }

void ClipData::read_euler(size_t bi, uint8_t order, const float* src, float* out, bool normalize) const {
    if (!euler_index.empty() && euler_index[bi] != UINT32_MAX) {
        const ConstantEuler& e = constant_eulers[euler_index[bi]];
        std::memcpy(out, normalize ? e.normalized : e.product, sizeof(e.product));
        return;
    }
    const Quaternion q = euler_to_quat(order, src[0], src[1], src[2]);
    out[0] = q.x, out[1] = q.y, out[2] = q.z, out[3] = q.w;
    if (normalize) normalize_quat_inline(out);
}

namespace {

// Cached active binding indices for an immutable (AvatarMask, ClipData) pair so masked layers
// iterate only enabled curves (skipping per-binding std::binary_search and excluded bones) and
// reuse the specialized non-additive hot loop. Weak-pointer validation prevents ABA aliasing.
struct MaskClipKey {
    const Layer* mask;
    const ClipData* clip;
    bool operator==(const MaskClipKey& o) const { return mask == o.mask && clip == o.clip; }
};
struct MaskClipKeyHash {
    size_t operator()(const MaskClipKey& k) const noexcept {
        uint64_t h = uintptr_t(k.mask) * 11400714819323198485ull ^ (uintptr_t(k.clip) * 14029467366897019727ull);
        return size_t(h ^ (h >> 33));
    }
};
struct MaskClipEntry {
    std::weak_ptr<const ControllerData> data_w;
    std::weak_ptr<const ClipData> clip_w;
    std::vector<uint32_t> active_bindings;
    ClipData::CurveSubset active_curves;
};

const MaskClipEntry& masked_clip_entry(const std::shared_ptr<const ControllerData>& data_owner,
                                       const Layer& mask,
                                       const std::shared_ptr<const ClipData>& clip_owner) {
    static std::unordered_map<MaskClipKey, MaskClipEntry, MaskClipKeyHash> cache;
    static const Layer* last_mask = nullptr;
    static const ClipData* last_clip = nullptr;
    static const MaskClipEntry* last_entry = nullptr;

    const Layer* mp = &mask;
    const ClipData* cp = clip_owner.get();
    if (last_entry && last_mask == mp && last_clip == cp && !last_entry->data_w.expired() &&
        !last_entry->clip_w.expired()) {
        return *last_entry;
    }
    const MaskClipKey key{mp, cp};
    auto it = cache.find(key);
    if (it != cache.end()) {
        if (!it->second.data_w.expired() && !it->second.clip_w.expired()) {
            last_mask = mp;
            last_clip = cp;
            last_entry = &it->second;
            return it->second;
        }
        cache.erase(it);
    }
    if (cache.size() >= 512) {
        last_entry = nullptr;
        for (auto ci = cache.begin(); ci != cache.end();) {
            if (ci->second.data_w.expired() || ci->second.clip_w.expired()) ci = cache.erase(ci);
            else ++ci;
        }
    }
    MaskClipEntry entry;
    entry.data_w = data_owner;
    entry.clip_w = clip_owner;
    const auto& binds = cp->bindings;
    entry.active_bindings.reserve(binds.size());
    for (size_t bi = 0; bi < binds.size(); ++bi) {
        const Binding& b = binds[bi];
        const auto& paths = mp->skeleton_mask;
        if (b.type_id == 4 && paths && !std::binary_search(paths->begin(), paths->end(), b.path)) continue;
        if (b.type_id == int32_t(ClassID::Animator) && b.custom_type == kCustomAnimatorMuscle &&
            !human_active(mask, b.attribute)) continue;
        entry.active_bindings.push_back(uint32_t(bi));
    }
    cp->build_curve_subset(entry.active_bindings, entry.active_curves);
    auto [ins, _] = cache.emplace(key, std::move(entry));
    last_mask = mp;
    last_clip = cp;
    last_entry = &ins->second;
    return ins->second;
}

struct CullingPlane {
    float a, b, c, d;
    float ax, ay, az;
};

struct CullingCam {
    Camera* cam = nullptr;
    Transform* transform = nullptr;
    uint32_t transform_creation = 0;
    uint32_t culling_mask = 0;
    bool orthographic = false;
    bool use_physical_properties = false;
    bool frustum_valid = false;
    bool ortho_axis_aligned = false;
    float left = 0, right = 0, bottom = 0, top = 0;
    bool target_tex_alive = false;
    Object* target_texture = nullptr;
    int32_t target_tex_w = 0;
    int32_t target_tex_h = 0;
    float orthographic_size = 0.0f;
    float field_of_view = 0.0f;
    float near_clip = 0.0f;
    float far_clip = 0.0f;
    float aspect = 0.0f;
    Rect rect{0, 0, 1, 1};
    Vector2 lens_shift{0, 0};
    bool has_custom_projection = false;
    bool has_custom_world_to_camera = false;
    render::Matrix4 custom_projection = render::Matrix4::identity();
    render::Matrix4 custom_world_to_camera = render::Matrix4::identity();
    CullingPlane planes[6] = {};
};

struct CullingCache {
    bool valid = false;
    bool needs_verify = true;
    bool has_unattached = false;
    uint64_t cam_gen = ~uint64_t(0);
    uint64_t cull_retire = 0;
    uint64_t frustum_epoch = 0;
    uint64_t last_tgen = ~uint64_t(0);
    uint64_t last_ui_tgen = ~uint64_t(0);
    uint64_t last_canvas_gen = ~uint64_t(0);
    int screen_w = 0;
    int screen_h = 0;
    std::vector<Camera*> cams;
    std::vector<CullingCam> active_cams;
};

uint64_t cam_chain_transform_version(const Transform* t) {
    uint64_t h = 14695981039346656037ull;
    for (const Transform* p = t; p; p = p->parent) {
        h ^= uint64_t(p->transform_version) | (uint64_t(p->creation) << 32);
        h *= 1099511628211ull;
    }
    return h;
}

inline bool culling_cam_active(const Camera* cam) {
    return cam && !cam->destroyed && !cam->destroying && cam->enabled && cam->game_object &&
           player::active_in_hierarchy(cam->game_object);
}

inline bool matrix4_exact_eq(const render::Matrix4& a, const render::Matrix4& b) {
    return std::memcmp(a.m, b.m, sizeof a.m) == 0;
}

inline bool culling_cam_matches(const CullingCam& cc, const Camera* cam, bool check_transforms) {
    if (cc.culling_mask != cam->culling_mask || cc.orthographic != cam->orthographic) return false;
    if (cc.has_custom_projection != cam->has_custom_projection ||
        cc.has_custom_world_to_camera != cam->has_custom_world_to_camera)
        return false;
    if (cc.has_custom_world_to_camera) {
        if (!matrix4_exact_eq(cc.custom_world_to_camera, cam->custom_world_to_camera)) return false;
        if (check_transforms) {
            Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr;
            if ((cc.transform != nullptr) != (ct != nullptr)) return false;
        }
    } else if (check_transforms) {
        Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr;
        if (cc.transform != ct) return false;
        if (ct && (ct->creation != cc.transform_creation ||
                   !(ct->world_cache_flags_ & Transform::kAnimatorCameraValid))) return false;
    }
    if (cc.has_custom_projection) {
        if (!matrix4_exact_eq(cc.custom_projection, cam->custom_projection)) return false;
        if (!cc.orthographic && cc.target_texture != cam->target_texture) return false;
        if (!cc.orthographic && cam->target_texture) {
            const bool alive = !cam->target_texture->is_destroyed();
            if (alive != cc.target_tex_alive) return false;
        }
        return true;
    }
    if (cc.rect.x != cam->rect.x || cc.rect.y != cam->rect.y || cc.rect.width != cam->rect.width ||
        cc.rect.height != cam->rect.height)
        return false;
    if (cc.target_texture != cam->target_texture) return false;
    if (cam->target_texture) {
        const bool alive = !cam->target_texture->is_destroyed();
        if (alive != cc.target_tex_alive) return false;
        if (alive) {
            if (auto* rt = fast_object_cast<render::RenderTexture>(cam->target_texture)) {
                if (rt->width != cc.target_tex_w || rt->height != cc.target_tex_h) return false;
            }
        }
    }
    if (cc.aspect != cam->aspect) return false;
    if (cc.orthographic) return cc.orthographic_size == cam->orthographic_size;
    if (cc.near_clip != cam->near_clip || cc.far_clip != cam->far_clip ||
        cc.field_of_view != cam->field_of_view || cc.use_physical_properties != cam->use_physical_properties)
        return false;
    if (cc.use_physical_properties && (cc.lens_shift.x != cam->lens_shift.x || cc.lens_shift.y != cam->lens_shift.y))
        return false;
    return true;
}

void build_culling_cam(Camera* cam, float sw, float sh, CullingCam& out) {
    g_culling_stats.frustum_rebuilds++;
    out.cam = cam;
    out.has_custom_projection = cam->has_custom_projection;
    out.has_custom_world_to_camera = cam->has_custom_world_to_camera;
    if (cam->has_custom_projection) out.custom_projection = cam->custom_projection;
    if (cam->has_custom_world_to_camera) out.custom_world_to_camera = cam->custom_world_to_camera;
    out.culling_mask = cam->culling_mask;
    out.orthographic = cam->orthographic;
    out.use_physical_properties = cam->use_physical_properties;
    out.orthographic_size = cam->orthographic_size;
    out.field_of_view = cam->field_of_view;
    out.near_clip = cam->near_clip;
    out.far_clip = cam->far_clip;
    out.aspect = cam->aspect;
    out.rect = cam->rect;
    out.lens_shift = cam->lens_shift;
    out.target_texture = cam->target_texture;
    if (cam->target_texture) cam->target_texture->mark_cull_bound();
    out.target_tex_alive = cam->target_texture && !cam->target_texture->is_destroyed();
    out.target_tex_w = 0;
    out.target_tex_h = 0;
    if (out.target_tex_alive) {
        if (auto* rt = fast_object_cast<render::RenderTexture>(cam->target_texture)) {
            out.target_tex_w = rt->width;
            out.target_tex_h = rt->height;
        }
    }
    out.frustum_valid = false;
    out.ortho_axis_aligned = false;
    Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr;
    out.transform = ct;
    out.transform_creation = ct ? ct->creation : 0;
    if (out.orthographic && !cam->has_custom_projection && !(out.orthographic_size > 0)) return;
    if (!ct) return;
    const bool has_rt = out.target_tex_alive;
    if (!cam->orthographic && !has_rt && (sw <= 0.0f || sh <= 0.0f)) return;
    const render::Matrix4 vp = render::camera_projection(cam) * render::camera_world_to_camera(cam);
    const float r0[4] = {vp.at(0, 0), vp.at(0, 1), vp.at(0, 2), vp.at(0, 3)};
    const float r1[4] = {vp.at(1, 0), vp.at(1, 1), vp.at(1, 2), vp.at(1, 3)};
    const float r2[4] = {vp.at(2, 0), vp.at(2, 1), vp.at(2, 2), vp.at(2, 3)};
    const float r3[4] = {vp.at(3, 0), vp.at(3, 1), vp.at(3, 2), vp.at(3, 3)};
    auto make_plane = [](float a, float b, float c, float d) {
        return CullingPlane{a, b, c, d, std::fabs(a), std::fabs(b), std::fabs(c)};
    };
    // Test Near plane first to quickly reject objects behind the camera.
    out.planes[0] = make_plane(r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]);
    out.planes[1] = make_plane(r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
    out.planes[2] = make_plane(r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
    out.planes[3] = make_plane(r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
    out.planes[4] = make_plane(r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);
    out.planes[5] = make_plane(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
    bool ok = true;
    // 2D Animators can share the camera's Z. Validate only the planes we test,
    // so even coincident clip distances leave orthographic XY culling usable.
    for (int i = out.orthographic ? 1 : 0; i < (out.orthographic ? 5 : 6); ++i) {
        const CullingPlane& p = out.planes[i];
        if (!std::isfinite(p.a) || !std::isfinite(p.b) || !std::isfinite(p.c) || !std::isfinite(p.d) ||
            (p.ax == 0.0f && p.ay == 0.0f && p.az == 0.0f && p.d == 0.0f)) {
            ok = false;
            break;
        }
    }
    out.frustum_valid = ok;
    if (ok && out.orthographic && !out.has_custom_projection && !out.has_custom_world_to_camera &&
        r0[1] == 0 && r0[2] == 0 && r1[0] == 0 && r1[2] == 0 && r0[0] != 0 && r1[1] != 0) {
        // Convert clip edges once per camera, including flipped axes.
        out.left = (-1 - r0[3]) / r0[0];
        out.right = (1 - r0[3]) / r0[0];
        out.bottom = (-1 - r1[3]) / r1[1];
        out.top = (1 - r1[3]) / r1[1];
        if (out.left > out.right) std::swap(out.left, out.right);
        if (out.bottom > out.top) std::swap(out.bottom, out.top);
        out.ortho_axis_aligned = true;
    }
}

bool canvas_renderer_visible(const render::CanvasRenderer* cr, const std::vector<CullingCam>& cams) {
    if (!cr || cr->cull() || !cr->game_object || !player::active_in_hierarchy(cr->game_object)) return false;
    const render::Canvas* canvas = nullptr;
    for (Transform* t = cr->game_object->transform(); t; t = t->parent) {
        if (!t->game_object) continue;
        for (Component* c : t->game_object->components) {
            if (c && c->class_id == ClassID::Canvas && !c->destroyed && !c->destroying) {
                canvas = static_cast<const render::Canvas*>(c);
                break;
            }
        }
        if (canvas) break;
    }
    if (canvas) {
        if (!canvas->enabled) return false;
        const int32_t mode = canvas->effective_render_mode();
        if (mode == 0) return true;  // ScreenSpaceOverlay: always rendered regardless of cameras
        if (mode == 1) {             // ScreenSpaceCamera
            Camera* cam = canvas->effective_world_camera();
            if (!cam) return true;   // Unity falls back to overlay when worldCamera is null
            return !cam->destroyed && !cam->destroying && cam->enabled && cam->game_object &&
                   player::active_in_hierarchy(cam->game_object);
        }
    }
    const uint32_t layer_bit = 1u << (cr->game_object->layer & 31);
    for (const CullingCam& cc : cams)
        if (cc.culling_mask & layer_bit) return true;
    return false;
}

bool renderer_visible(Object* o, const std::vector<CullingCam>& cams,
                      AnimatorRuntime::RendererBoundCache* bc = nullptr, uint64_t cur_cull_retire = 0,
                      uint64_t cur_tgen = 0, uint64_t cur_ui_tgen = 0, uint32_t cur_qtgen = 0,
                      uint64_t cur_mc_epoch = 0, uint64_t cur_mf_cgen = 0, uint64_t cur_sb_epoch = 0) {
    if (o->class_id == ClassID::CanvasRenderer)
        return canvas_renderer_visible(static_cast<const render::CanvasRenderer*>(o), cams);
    if (cams.empty()) return false;
    auto* r = static_cast<render::Renderer*>(o);
    if (!r->enabled || !r->game_object || !player::active_in_hierarchy(r->game_object)) return false;
    Vector3 c, e;
    bool bounds_cached = false;
    if (bc && cur_cull_retire != 0) {
        auto try_cached_transform = [&]() -> bool {
            if (bc->tgen == cur_tgen && bc->ui_tgen == cur_ui_tgen) {
                if (bc->quiet_tgen == 0 && (bc->tf->has_changed_flags_ & Transform::kQuietTransform))
                    bc->quiet_tgen = cur_qtgen;
                c = bc->c;
                e = bc->e;
                ++g_culling_stats.bounds_cache_hits;
                return true;
            }
            if (bc->ui_tgen == cur_ui_tgen) {
                if (bc->quiet_tgen != 0 && bc->quiet_tgen == cur_qtgen &&
                    (bc->tf->has_changed_flags_ & Transform::kQuietTransform)) {
                    bc->tgen = cur_tgen;
                    c = bc->c;
                    e = bc->e;
                    ++g_culling_stats.bounds_cache_hits;
                    ++g_culling_stats.bounds_quiet_hits;
                    return true;
                }
                if (cam_chain_transform_version(bc->tf) == bc->tf_chain_hash) {
                    bc->tgen = cur_tgen;
                    bc->quiet_tgen = (bc->tf->has_changed_flags_ & Transform::kQuietTransform) ? cur_qtgen : 0;
                    c = bc->c;
                    e = bc->e;
                    ++g_culling_stats.bounds_cache_hits;
                    return true;
                }
            }
            return false;
        };
        if (o->class_id == ClassID::SpriteRenderer) {
            auto* sr = static_cast<const render::SpriteRenderer*>(o);
            if (!sr->has_custom_bounds) {
                render::Sprite* raw_sp = sr->sprite;
                render::Sprite* sp = (raw_sp && !raw_sp->is_destroyed()) ? raw_sp : nullptr;
                const uint8_t flip_bits = uint8_t((sr->flip_x ? 1u : 0u) | (sr->flip_y ? 2u : 0u));
                if (bc->valid && bc->obj == o && bc->cull_retire_epoch == cur_cull_retire &&
                    !bc->has_custom_bounds && bc->sprite == sp &&
                    (!sp || (sp->creation == bc->sprite_meta.creation &&
                             (bc->sprite_bounds_epoch == cur_sb_epoch ||
                              sp->bounds_ver == bc->sprite_meta.bounds_ver))) &&
                    bc->aux_id == sr->draw_mode && bc->flip_bits == flip_bits &&
                    (sr->draw_mode == 0 || (bc->lc.x == sr->size.x && bc->lc.y == sr->size.y))) {
                    if (!bc->tf) {
                        if (!sr->game_object->transform()) {
                            c = bc->c;
                            e = bc->e;
                            ++g_culling_stats.bounds_cache_hits;
                            bounds_cached = true;
                        }
                    } else if (!bc->tf->is_destroyed() && bc->tf->creation == bc->tf_creation &&
                               bc->tf->game_object == sr->game_object) {
                        bounds_cached = try_cached_transform();
                    }
                    if (bounds_cached && sp && bc->sprite_bounds_epoch != cur_sb_epoch) {
                        bc->sprite_bounds_epoch = cur_sb_epoch;
                    }
                }
                if (!bounds_cached) {
                    ++g_culling_stats.bounds_recomputes;
                    r->compute_world_bounds(c, e);
                    Transform* tf = r->render_transform();
                    o->mark_cull_bound();
                    if (tf) tf->mark_cull_bound();
                    if (sp) sp->mark_cull_bound();
                    bc->obj = o;
                    bc->tf = tf;
                    bc->sprite = sp;
                    bc->cull_retire_epoch = cur_cull_retire;
                    bc->tgen = cur_tgen;
                    bc->ui_tgen = cur_ui_tgen;
                    bc->tf_chain_hash = tf ? cam_chain_transform_version(tf) : 0;
                    bc->sprite_bounds_epoch = cur_sb_epoch;
                    bc->sprite_meta = {sp ? sp->creation : 0, sp ? sp->bounds_ver : 0};
                    bc->tf_creation = tf ? tf->creation : 0;
                    bc->quiet_tgen = (tf && (tf->has_changed_flags_ & Transform::kQuietTransform)) ? cur_qtgen : 0;
                    bc->aux_id = sr->draw_mode;
                    bc->flip_bits = flip_bits;
                    bc->has_custom_bounds = false;
                    bc->mesh_is_dynamic = false;
                    bc->lc.x = sr->size.x;
                    bc->lc.y = sr->size.y;
                    bc->c = c;
                    bc->e = e;
                    bc->valid = true;
                    bounds_cached = true;
                }
            } else {
                bc->valid = false;
            }
        } else if (o->class_id == ClassID::MeshRenderer) {
            auto* mr = static_cast<const render::MeshRenderer*>(o);
            if (!mr->has_custom_bounds) {
                if (bc->valid && bc->obj == o && bc->cull_retire_epoch == cur_cull_retire &&
                    !bc->has_custom_bounds && bc->mesh_cull_epoch == cur_mc_epoch &&
                    bc->mf_class_gen == cur_mf_cgen &&
                    (!bc->mesh_is_dynamic ||
                     (bc->mesh && !bc->mesh->is_destroyed() && bc->mesh->revision() == bc->mesh_rev)) &&
                    bc->first_submesh == mr->first_submesh &&
                    bc->batch_count == mr->batch_count && bc->aux_id == mr->batch_root_id) {
                    if (!bc->tf) {
                        if (mr->batch_count != 0 || !mr->game_object->transform()) {
                            c = bc->c;
                            e = bc->e;
                            ++g_culling_stats.bounds_cache_hits;
                            bounds_cached = true;
                        }
                    } else if (!bc->tf->is_destroyed() && bc->tf->creation == bc->tf_creation &&
                               (mr->batch_count != 0 || bc->tf->game_object == mr->game_object)) {
                        bounds_cached = try_cached_transform();
                    }
                }
                if (!bounds_cached) {
                    ++g_culling_stats.bounds_recomputes;
                    const render::MeshFilter* mf = mr->cached_mesh_filter();
                    if (mf) mf->watch_cull();
                    render::Mesh* mesh = mf ? mf->active_mesh() : nullptr;
                    if (mesh) mesh->watch_cull();
                    r->compute_world_bounds(c, e);
                    Transform* tf = r->render_transform();
                    o->mark_cull_bound();
                    if (tf) tf->mark_cull_bound();
                    if (mesh) mesh->mark_cull_bound();
                    bc->obj = o;
                    bc->tf = tf;
                    bc->mesh = mesh;
                    bc->cull_retire_epoch = cur_cull_retire;
                    bc->tgen = cur_tgen;
                    bc->ui_tgen = cur_ui_tgen;
                    bc->tf_chain_hash = tf ? cam_chain_transform_version(tf) : 0;
                    bc->mesh_cull_epoch = cur_mc_epoch;
                    bc->mf_class_gen = cur_mf_cgen;
                    bc->mesh_rev = mesh ? mesh->revision() : 0;
                    bc->mesh_is_dynamic = mesh ? mesh->is_cull_dynamic() : false;
                    bc->tf_creation = tf ? tf->creation : 0;
                    bc->quiet_tgen = (tf && (tf->has_changed_flags_ & Transform::kQuietTransform)) ? cur_qtgen : 0;
                    bc->aux_id = mr->batch_root_id;
                    bc->first_submesh = mr->first_submesh;
                    bc->batch_count = mr->batch_count;
                    bc->has_custom_bounds = false;
                    bc->c = c;
                    bc->e = e;
                    bc->valid = true;
                    bounds_cached = true;
                }
            } else {
                bc->valid = false;
            }
        } else if (o->class_id == ClassID::SkinnedMeshRenderer) {
            auto* smr = static_cast<const render::SkinnedMeshRenderer*>(o);
            if (!smr->update_when_offscreen && !smr->has_active_dynamic_world_bounds()) {
                const bool has_cb = smr->has_custom_bounds;
                Vector3 lc{0, 0, 0}, le{0, 0, 0};
                if (has_cb) smr->get_custom_bounds(lc, le);
                if (bc->valid && bc->obj == o && bc->cull_retire_epoch == cur_cull_retire &&
                    bc->aux_id == smr->root_bone_id && bc->has_custom_bounds == has_cb &&
                    (!has_cb || (bc->lc.x == lc.x && bc->lc.y == lc.y && bc->lc.z == lc.z &&
                                 bc->le.x == le.x && bc->le.y == le.y && bc->le.z == le.z))) {
                    if (!bc->tf) {
                        if (!smr->render_transform()) {
                            c = bc->c;
                            e = bc->e;
                            ++g_culling_stats.bounds_cache_hits;
                            bounds_cached = true;
                        }
                    } else if (!bc->tf->is_destroyed() && bc->tf->creation == bc->tf_creation &&
                               (smr->root_bone_id != 0 || bc->tf->game_object == smr->game_object)) {
                        bounds_cached = try_cached_transform();
                    }
                }
                if (!bounds_cached) {
                    ++g_culling_stats.bounds_recomputes;
                    r->compute_world_bounds(c, e);
                    Transform* tf = r->render_transform();
                    o->mark_cull_bound();
                    if (tf) tf->mark_cull_bound();
                    bc->obj = o;
                    bc->tf = tf;
                    bc->cull_retire_epoch = cur_cull_retire;
                    bc->tgen = cur_tgen;
                    bc->ui_tgen = cur_ui_tgen;
                    bc->tf_chain_hash = tf ? cam_chain_transform_version(tf) : 0;
                    bc->tf_creation = tf ? tf->creation : 0;
                    bc->quiet_tgen = (tf && (tf->has_changed_flags_ & Transform::kQuietTransform)) ? cur_qtgen : 0;
                    bc->aux_id = smr->root_bone_id;
                    bc->has_custom_bounds = has_cb;
                    bc->lc = lc;
                    bc->le = le;
                    bc->c = c;
                    bc->e = e;
                    bc->valid = true;
                    bounds_cached = true;
                }
            } else {
                bc->valid = false;
            }
        }
    }
    if (!bounds_cached) {
        ++g_culling_stats.bounds_recomputes;
        r->compute_world_bounds(c, e);
    }
    const bool has_extents = (e.x > 0.0f || e.y > 0.0f || e.z > 0.0f);
    if (!has_extents && o->class_id == ClassID::ParticleSystemRenderer) {
        if (Transform* tr = r->game_object->transform()) c = tr->position();
    }
    const bool zero_bounds_uncullable =
        !has_extents && o->class_id != ClassID::SpriteRenderer && o->class_id != ClassID::ParticleSystemRenderer;
    const uint32_t layer_bit = 1u << (r->game_object->layer & 31);
    for (const CullingCam& cc : cams) {
        if (!(cc.culling_mask & layer_bit)) continue;
        if (!cc.frustum_valid || zero_bounds_uncullable) return true;
        if (cc.ortho_axis_aligned) {
            if (c.x + e.x < cc.left || c.x - e.x > cc.right ||
                c.y + e.y < cc.bottom || c.y - e.y > cc.top) continue;
            return true;
        }
        // Orthographic cameras can be tilted. Test the four projected edges against the
        // world AABB, keeping the existing depth-independent cull for 2D Animators.
        bool inside = true;
        for (int i = cc.orthographic ? 1 : 0; i < (cc.orthographic ? 5 : 6); ++i) {
            const CullingPlane& p = cc.planes[i];
            const float dist = p.a * c.x + p.b * c.y + p.c * c.z + p.d;
            const float radius = p.ax * e.x + p.ay * e.y + p.az * e.z;
            if (dist + radius < 0.0f) {
                inside = false;
                break;
            }
        }
        if (inside) return true;
    }
    return false;
}

bool animator_visible(AnimatorRuntime& rt, CullingCache* cache, uint64_t flush_epoch,
                      bool* out_all_quiet = nullptr) {
    const std::vector<int32_t>& rends = rt.bind_cache_ref ? rt.bind_cache_ref->renderers : rt.renderers;
    if (rends.empty()) {
        if (out_all_quiet) *out_all_quiet = true;
        return false;
    }
    std::vector<CullingCam> local_active;
    const std::vector<CullingCam>* active_cams = nullptr;
    const int sw_i = player::state.screen_width;
    const int sh_i = player::state.screen_height;
    const float sw = float(sw_i);
    const float sh = float(sh_i);
    const uint64_t cur_tgen = transform_change_generation();
    const uint64_t cur_ui_tgen = ui_transform_change_generation();
    const uint32_t cur_qtgen = quiet_transform_generation();
    const uint64_t cur_canvas_gen = canvas_drive_generation();
    const uint64_t cur_cull_retire = cull_retire_epoch();
    if (cache) {
        const uint64_t gen = class_generation(ClassID::Camera);
        const bool rebuild_list = !cache->valid || cache->cam_gen != gen ||
                                  cache->cull_retire != cur_cull_retire ||
                                  cache->screen_w != sw_i || cache->screen_h != sh_i ||
                                  (cache->needs_verify && cache->has_unattached);
        bool built_camera = false;
        bool rebuilt_active_cams = false;
        auto rebuild = [&](Camera* cam, CullingCam& cc) {
            build_culling_cam(cam, sw, sh, cc);
            built_camera = true;
        };
        if (rebuild_list) {
            g_culling_stats.list_rebuilds++;
            std::vector<Camera*> all_cams = objects_of_class<Camera>(ClassID::Camera);
            bool has_unattached = false;
            cache->cams.clear();
            cache->cams.reserve(all_cams.size());
            for (Camera* cam : all_cams) {
                if (!cam || cam->persistent_asset) continue;
                if (!cam->game_object) {
                    has_unattached = true;
                    continue;
                }
                if (cam->game_object->persistent_asset) continue;
                cam->mark_cull_bound();
                cache->cams.push_back(cam);
            }
            cache->has_unattached = has_unattached;
            cache->cam_gen = gen;
            cache->cull_retire = cur_cull_retire;
            cache->screen_w = sw_i;
            cache->screen_h = sh_i;
            cache->active_cams.clear();
            cache->active_cams.reserve(cache->cams.size());
            for (Camera* cam : cache->cams) {
                if (!culling_cam_active(cam)) continue;
                CullingCam cc;
                rebuild(cam, cc);
                cache->active_cams.push_back(cc);
            }
            rebuilt_active_cams = true;
            cache->valid = true;
            cache->needs_verify = false;
            cache->last_tgen = cur_tgen;
            cache->last_ui_tgen = cur_ui_tgen;
            cache->last_canvas_gen = cur_canvas_gen;
        } else {
            g_culling_stats.cache_hits++;
            const bool check_transforms =
                cache->needs_verify || cache->last_tgen != cur_tgen || cache->last_ui_tgen != cur_ui_tgen;
            const bool check_cam_props = check_transforms || cache->last_canvas_gen != cur_canvas_gen;
            if (cache->needs_verify) {
                // Verify whether the active camera subset changed after scripts or frame boundaries without
                // re-querying player::cameras() or re-extracting frustums for unchanged cameras.
                size_t active_idx = 0;
                bool active_set_same = true;
                for (Camera* cam : cache->cams) {
                    if (!culling_cam_active(cam)) continue;
                    if (active_idx >= cache->active_cams.size() || cache->active_cams[active_idx].cam != cam) {
                        active_set_same = false;
                        break;
                    }
                    ++active_idx;
                }
                if (!active_set_same || active_idx != cache->active_cams.size()) {
                    cache->active_cams.clear();
                    cache->active_cams.reserve(cache->cams.size());
                    for (Camera* cam : cache->cams) {
                        if (!culling_cam_active(cam)) continue;
                        CullingCam cc;
                        rebuild(cam, cc);
                        cache->active_cams.push_back(cc);
                    }
                    rebuilt_active_cams = true;
                } else {
                    for (CullingCam& cc : cache->active_cams) {
                        if (!culling_cam_matches(cc, cc.cam, true)) rebuild(cc.cam, cc);
                    }
                }
                cache->needs_verify = false;
            } else if (check_cam_props) {
                // Recompute frustum when a Transform moved or a camera projection property
                // (FOV / orthographicSize / clip / rect) changed mid-pass.
                for (CullingCam& cc : cache->active_cams) {
                    if (!culling_cam_matches(cc, cc.cam, check_transforms)) rebuild(cc.cam, cc);
                }
            }
            cache->last_tgen = cur_tgen;
            cache->last_ui_tgen = cur_ui_tgen;
            cache->last_canvas_gen = cur_canvas_gen;
        }
        if (built_camera || rebuilt_active_cams) {
            ++cache->frustum_epoch;
        }
        // Only the persistent cache publishes this hint. Arm it after *all* cameras
        // were checked, since two cameras can share one moved Transform. An unrelated
        // bone write leaves the hint intact and requires no camera ancestor walk.
        if (built_camera) {
            for (const CullingCam& cc : cache->active_cams) {
                if (cc.has_custom_world_to_camera) continue;
                Transform* t = cc.transform;
                if (!t || (t->world_cache_flags_ & Transform::kAnimatorCameraValid)) continue;
                ++g_culling_stats.camera_chain_walks;
                t->world_cache_flags_ |= Transform::kAnimatorCameraValid;
                for (; t && !(t->world_cache_flags_ & Transform::kSubtreeHasCache); t = t->parent)
                    t->world_cache_flags_ |= Transform::kSubtreeHasCache;
            }
        }
        active_cams = &cache->active_cams;
    } else {
        auto cams = player::cameras();
        local_active.reserve(cams.size());
        for (Camera* cam : cams) {
            if (!cam || cam->destroyed || cam->destroying || !cam->enabled || !cam->game_object ||
                !player::active_in_hierarchy(cam->game_object))
                continue;
            CullingCam cc;
            build_culling_cam(cam, sw, sh, cc);
            local_active.push_back(cc);
        }
        active_cams = &local_active;
    }
    (void)flush_epoch;
    const uint64_t cur_id_epoch = instance_id_change_epoch();
    if (rt.renderer_ptrs_epoch != cur_cull_retire || rt.renderer_ptrs_id_epoch != cur_id_epoch ||
        rt.renderer_ptrs.size() != rends.size()) {
        rt.renderer_ptrs.assign(rends.size(), nullptr);
        rt.renderer_bounds.assign(rends.size(), AnimatorRuntime::RendererBoundCache{});
        for (size_t i = 0; i < rends.size(); i++) {
            Object* o = find_object(rends[i]);
            if (o && !o->destroying) {
                o->mark_cull_bound();
                rt.renderer_ptrs[i] = o;
            }
        }
        rt.renderer_ptrs_epoch = cur_cull_retire;
        rt.renderer_ptrs_id_epoch = cur_id_epoch;
    }
    if (rt.renderer_ptrs.size() == rends.size()) {
        if (rt.renderer_bounds.size() != rends.size())
            rt.renderer_bounds.assign(rends.size(), AnimatorRuntime::RendererBoundCache{});
        const uint64_t cur_mc_epoch = mesh_cull_epoch();
        const uint64_t cur_mf_cgen = class_generation(ClassID::MeshFilter);
        const uint64_t cur_sb_epoch = render::detail::g_sprite_bounds_epoch.load(std::memory_order_relaxed);
        const size_t n = rends.size();
        bool all_quiet = (out_all_quiet != nullptr);
        auto check_at = [&](size_t i) -> bool {
            Object* o = rt.renderer_ptrs[i];
            if (!o) return false;
            if (o->destroyed || o->destroying || o->instance_id != rends[i]) {
                Object* fresh = find_object(rends[i]);
                o = (fresh && !fresh->destroying) ? fresh : nullptr;
                if (o) o->mark_cull_bound();
                rt.renderer_ptrs[i] = o;
                rt.renderer_bounds[i].valid = false;
                if (!o) return false;
            }
            if (o->class_id == ClassID::CanvasRenderer) {
                all_quiet = false;
                return canvas_renderer_visible(static_cast<const render::CanvasRenderer*>(o), *active_cams);
            }
            if (active_cams->empty()) return false;
            auto* r = static_cast<render::Renderer*>(o);
            if (!r->enabled || !r->game_object || !r->game_object->active_in_hierarchy()) return false;
            if (renderer_visible(o, *active_cams, &rt.renderer_bounds[i], cur_cull_retire, cur_tgen, cur_ui_tgen,
                                 cur_qtgen, cur_mc_epoch, cur_mf_cgen, cur_sb_epoch))
                return true;
            if (all_quiet) {
                const auto& bc = rt.renderer_bounds[i];
                if (!bc.valid || (bc.tf && !(bc.tf->has_changed_flags_ & Transform::kQuietTransform)))
                    all_quiet = false;
            }
            return false;
        };
        const size_t hint = rt.last_visible_renderer < n ? size_t(rt.last_visible_renderer) : 0;
        if (n > 0 && check_at(hint)) return true;
        for (size_t i = 0; i < n; i++) {
            if (i == hint) continue;
            if (check_at(i)) {
                rt.last_visible_renderer = uint32_t(i);
                return true;
            }
        }
        if (out_all_quiet) *out_all_quiet = all_quiet;
        return false;
    }
    for (int32_t id : rends) {
        Object* o = find_object(id);
        if (o && !o->destroying && renderer_visible(o, *active_cams)) return true;
    }
    if (out_all_quiet) *out_all_quiet = false;
    return false;
}

void send_event(GameObject* go, const ClipData& d, const Event& e, const AnimationClip* clip, int32_t legacy_id,
                const std::string& legacy_state_name);

// Whether the scene's value of a slot is still the one this Animator last wrote there (as the scene stores it: a
// bool as on/off, an integer field rounded).
bool scene_is_ours(const Slot& s, const SlotBlend& sb, const float* cur, int32_t cur_obj) {
    if (!sb.has_wrote) return false;
    switch (s.kind) {
        case Kind::Active:
        case Kind::BehaviourEnabled:
        case Kind::RendererEnabled: return float_to_bool(cur[0]) == float_to_bool(sb.wrote[0]);
        case Kind::Sprite:
        case Kind::MaterialRef:
        case Kind::ManagedObject: return cur_obj == sb.wrote_obj;
        case Kind::ManagedValue:
            if (s.vtype == VType::Bool) return float_to_bool(cur[0]) == float_to_bool(sb.wrote[0]);
            if (s.vtype != VType::F32 && s.vtype != VType::F64) return std::lround(cur[0]) == std::lround(sb.wrote[0]);
            break;
        default: break;
    }
    for (int i = 0; i < s.width; i++)
        if (std::fabs(cur[i] - sb.wrote[i]) > 1e-5f * std::max(1.0f, std::fabs(sb.wrote[i]))) return false;
    return true;
}

// The value under this Animator's upper layers is known (the base layer's result, or the default it writes).
// Any update to `hold` invalidates `wrote_is_def` so culled (write == false) evaluations cannot leave `wrote_is_def`
// claiming `hold == def` when `hold` changed.
void set_hold(Slot& s, SlotBlend& sb, const float* v, int32_t obj) {
    std::memcpy(sb.hold, v, sizeof sb.hold);
    sb.hold_obj = obj;
    sb.hold_valid = true;
    s.wrote_is_def = false;
}

// What a property is when no state drives it: its default for the part `wd` (0..1) of the weight whose states write
// defaults, the value it holds apart from this Animator for the rest (a state without write defaults leaves it
// alone). That held value is the scene's, except where the scene still shows this Animator's own last write:
// then it is the value held before (SlotBlend::hold), never the Animator's previous result.
void rest_value(Slot& s, SlotBlend& sb, float wd, float v[4], int32_t* obj, Object* pre_target = nullptr,
                uint64_t flush_epoch = 0) {
    if (wd >= 1.0f) {
        std::memcpy(v, s.def, sizeof s.def);
        *obj = s.def_obj;
        set_hold(s, sb, s.def, s.def_obj);
        return;
    }
    (void)flush_epoch;
    if (Object* o = pre_target ? pre_target : slot_target_fast(s, cull_retire_epoch())) {
        float cur[4];
        int32_t cur_obj;
        read_slot(s, o, cur, &cur_obj);
        if (!sb.hold_valid || !scene_is_ours(s, sb, cur, cur_obj)) {
            std::memcpy(sb.hold, cur, sizeof sb.hold);
            sb.hold_obj = cur_obj;
            sb.hold_valid = true;
            s.wrote_is_def = false;
        }
        std::memcpy(v, sb.hold, sizeof sb.hold);
        *obj = sb.hold_obj;
    } else {
        std::memcpy(v, s.def, sizeof s.def);
        *obj = s.def_obj;
    }
    if (wd <= 0.0f) return;
    if (s.discrete) {
        if (wd >= 0.5f) {
            std::memcpy(v, s.def, sizeof s.def);
            *obj = s.def_obj;
        }
        return;
    }
    if (s.human_rotation()) {
        const float sign = v[3] < 0 ? -1.f : 1.f;  // Identity default, aligned to the held pose.
        for (int i = 0; i < 4; ++i) v[i] += (sign * s.def[i] - v[i]) * wd;
        normalize_quat(v);
        return;
    }
    for (int i = 0; i < 4; i++) v[i] += (s.def[i] - v[i]) * wd;
    if (s.kind == Kind::Rotation) normalize_quat(v);
}

}  // namespace

// Refresh a bound controller runtime's defaults from the live scene (keeping AnimatorFloat at the
// controller's authored parameter default). Safe to call while evaluating: mutates only s.def/s.def_obj.
void refresh_binding_defaults(AnimatorRuntime& rt) {
    if (!rt.bound) {
        rt.prebound_defs.clear();
        return;
    }
    for (Slot& s : rt.slots) {
        if (s.kind == Kind::Root) continue;
        if (s.kind == Kind::Human) continue;
        if (s.kind == Kind::AnimatorFloat) {
            s.def[0] = rt.data->parameters[s.index].default_float;
        } else if (Object* o = slot_target(s)) {
            read_slot(s, o, s.def, &s.def_obj);
        }
    }
}

// The last pose may still be in the scene when a kept Animator wakes or a Timeline releases it.
// Invalidate cached outputs so the next state writes again, keeping the current binding defaults.
void resume_binding(AnimatorRuntime& rt) {
    rt.pending_timeline_release = false;
    Slot* slots = rt.slots.data();
    for (size_t i = 0, n = rt.slots.size(); i < n; i++) {
        Slot& s = slots[i];
        s.wrote_is_def = false;
        s.wrote_valid = false;
        s.last_write_was_def = false;
        s.out_stamp = 0;
    }
    rt.slot_blends.assign(rt.slots.size(), SlotBlend{});
    rt.written_valid = false;
    rt.slots_out_synced = true;
    rt.prebound_defs.clear();
    invalidate_single_cache(rt);
}

namespace {

// Per-pass Transform TRS write claims matching Unity's PreLateUpdate / FixedUpdate Transform precedence:
// An ancestor Timeline AnimationTrack or AnimatorController writing a descendant Transform's TRS component
// beats that descendant's own AnimatorController writing <root> (path == "", tr == anim_root) on the same
// TRS component, regardless of Animator creation order. Non-root child Transform writes (e.g. Child/Sub)
// follow normal evaluation order (Timeline before Controller; Controllers in registration order).
// Generation-stamped open-addressed table: begin_pass() is O(1) with zero per-frame heap allocations.
struct TransformClaimTable {
    static constexpr uint16_t kNone = 0xffffu;
    struct Entry {
        Transform* target = nullptr;
        uint32_t gen = 0;
        uint16_t min_depth[3] = {kNone, kNone, kNone};
    };
    std::vector<Entry> table;
    uint32_t gen = 1;
    size_t count = 0;
    bool active = false;

    void begin_pass() {
        count = 0;
        if (++gen == 0) {
            for (Entry& e : table) e.gen = 0;
            gen = 1;
        }
        active = true;
    }

    void end_pass() { active = false; }

    static size_t hash_ptr(const Transform* p) noexcept {
        uintptr_t v = reinterpret_cast<uintptr_t>(p);
        v ^= v >> 16;
        v *= 0x45d9f3bu;
        v ^= v >> 16;
        return size_t(v);
    }

    void grow() {
        const size_t new_cap = table.empty() ? 32 : table.size() * 2;
        std::vector<Entry> next(new_cap);
        const size_t mask = new_cap - 1;
        for (const Entry& e : table) {
            if (e.gen != gen) continue;
            size_t i = hash_ptr(e.target) & mask;
            while (next[i].gen == gen) i = (i + 1) & mask;
            next[i] = e;
        }
        table.swap(next);
    }

    Entry& find_or_insert(Transform* t) {
        if (count * 2 >= table.size()) grow();
        const size_t mask = table.size() - 1;
        size_t i = hash_ptr(t) & mask;
        while (table[i].gen == gen) {
            if (table[i].target == t) return table[i];
            i = (i + 1) & mask;
        }
        Entry& e = table[i];
        e.target = t;
        e.gen = gen;
        e.min_depth[0] = e.min_depth[1] = e.min_depth[2] = kNone;
        count++;
        return e;
    }
};

TransformClaimTable g_transform_claims;

struct TransformPassGuard {
    bool outer;
    TransformPassGuard() : outer(!g_transform_claims.active) {
        if (outer) g_transform_claims.begin_pass();
    }
    ~TransformPassGuard() {
        if (outer) g_transform_claims.end_pass();
    }
};

}  // namespace

bool allow_controller_transform_write(Transform* target, Kind kind, uint16_t writer_depth, bool is_root) {
    if (!g_transform_claims.active || !target || kind > Kind::Scale) return true;
    auto& e = g_transform_claims.find_or_insert(target);
    const size_t c = size_t(kind);
    if (is_root && e.min_depth[c] < writer_depth) return false;
    if (writer_depth < e.min_depth[c]) e.min_depth[c] = writer_depth;
    return true;
}

namespace {

bool has_same_bound_plan(const Animator* a, const AnimatorRuntime& rt, const Transform* root) {
    const auto* av = live_avatar(a);
    return rt.bound_avatar_id == (av ? av->instance_id : 0) &&
           rt.bound_avatar_creation == (av ? av->creation : 0) &&
           rt.bound && root && root->instance_id == rt.bound_root_id &&
           a->apply_root_motion == rt.bound_apply_root_motion && rt.compiled_plan &&
           controller_live(a) && compiled_controller_bindings(a->controller) == rt.compiled_plan;
}

void ensure_bound(Animator* a, AnimatorRuntime& rt, std::vector<Slot>& previous_slots, uint64_t& flush_epoch,
                  uint64_t& asset_epoch) {
    if (rt.revalidate) {
        // Retain defaults across sleep only for the same root, root motion and controller plan.
        // A changed hierarchy or a material curve still needs fresh target resolution.
        rt.revalidate = false;
        const Transform* root = a->game_object ? a->game_object->transform() : nullptr;
        const bool same_plan = has_same_bound_plan(a, rt, root);
        if (same_plan && root->subtree_structure_version == rt.bound_root_version &&
            !rt.compiled_plan->has_material_bindings) {
            resume_binding(rt);
        } else if (same_plan) {
            rebind_kept(a, rt, previous_slots);
            flush_epoch = graveyard_flush_epoch();
            asset_epoch = anim_asset_retire_epoch();
        } else {
            rt.bound = false;
        }
    }
    if (!rt.bound) {
        bind(a, rt);
        flush_epoch = graveyard_flush_epoch();
        asset_epoch = anim_asset_retire_epoch();
    }
}

// Only the serial evaluator supplies a binding owner. Gather can reuse existing maps only.
bool lookup_clip_slots(Animator* bind_owner, AnimatorRuntime* rt, const AnimationClip* clip, const ClipData& d,
                       uint32_t clip_index, const std::vector<int32_t>*& compiled_map,
                       const std::vector<int32_t>*& direct_slots) {
    const int32_t cid = clip->instance_id;
    if (cid == rt->last_clip_id && (rt->last_compiled_map || rt->last_direct_slots)) {
        compiled_map = rt->last_compiled_map;
        direct_slots = rt->last_direct_slots;
        return true;
    }
    compiled_map = nullptr;
    direct_slots = nullptr;
    if (rt->compiled_plan) {
        if (clip_index < rt->compiled_plan->resolved_clips.size() &&
            rt->compiled_plan->resolved_clips[clip_index] == clip) {
            compiled_map = &rt->compiled_plan->clip_index_to_unique[clip_index];
        } else {
            auto pit = rt->compiled_plan->clip_to_unique.find(cid);
            if (pit != rt->compiled_plan->clip_to_unique.end()) compiled_map = &pit->second;
        }
    }
    if (!compiled_map) {
        auto cs = rt->clip_slots.find(cid);
        if (cs == rt->clip_slots.end()) {
            if (!bind_owner) return false;
            // A clip not seen at bind time (an override set later): bind against the bind-time path snapshot.
            materialize_path_snapshot(*rt);
            std::vector<int32_t> per;
            per.reserve(d.bindings.size());
            for (size_t bi = 0; bi < d.bindings.size(); bi++)
                per.push_back(bind_one(bind_owner, *rt, d, bi, d.bindings[bi], bind_owner->creation));
            cs = rt->clip_slots.emplace(cid, std::move(per)).first;
        }
        direct_slots = &cs->second;
    }
    rt->last_clip_id = cid;
    rt->last_compiled_map = compiled_map;
    rt->last_direct_slots = direct_slots;
    return true;
}

auto lookup_fast_clip_map(AnimatorRuntime* rt, const AnimationClip* clip, const ClipData& d,
                          const std::vector<int32_t>* compiled_map,
                          const std::vector<int32_t>* direct_slots) -> const AnimatorRuntime::FastClipMap* {
    const std::vector<int32_t>* map_ptr = compiled_map ? compiled_map : direct_slots;
    if (!map_ptr || d.bindings.size() > 0xffffu) return nullptr;
    const int32_t cid = clip->instance_id;
    const uint64_t cver = clip->data_version;
    const size_t nld = d.loop_deltas.size();
    if (cid == rt->last_fast_clip_id && rt->last_fast_clip && rt->last_fast_clip->data == &d &&
        rt->last_fast_clip->map_ptr == map_ptr && rt->last_fast_clip->data_version == cver &&
        rt->last_fast_clip->loop_deltas_size == nld) {
        return rt->last_fast_clip;
    }
    auto it = rt->fast_clip_maps.find(cid);
    if (it != rt->fast_clip_maps.end() && it->second.data == &d && it->second.map_ptr == map_ptr &&
        it->second.data_version == cver && it->second.loop_deltas_size == nld) {
        rt->last_fast_clip_id = cid;
        rt->last_fast_clip = &it->second;
        return &it->second;
    }
    AnimatorRuntime::FastClipMap fcm;
    fcm.data = &d;
    fcm.map_ptr = map_ptr;
    fcm.data_version = cver;
    fcm.loop_deltas_size = nld;
    const size_t nbind = std::min(d.bindings.size(), map_ptr->size());
    const int32_t* const unique_slots = compiled_map ? rt->compiled_unique_slots.data() : nullptr;
    const int32_t* const map_data = map_ptr->data();
    const Slot* const sdata = rt->slots.data();
    const uint32_t const_base = d.streamed_count + d.dense_count;
    const bool unit_const_q = d.all_const_quats_unit;
    const size_t nlayers = rt->data ? rt->data->layers.size() : 1u;
    const float* const const_data = d.constants.data();
    const Vector4* const ld_data = nld >= nbind ? d.loop_deltas.data() : nullptr;
    std::vector<uint8_t> seen_slot(rt->slots.size(), 0);
    fcm.binds.reserve(nbind);
    for (size_t bi = 0; bi < nbind; ++bi) {
        const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
        if (si < 0) continue;
        const Slot& s = sdata[size_t(si)];
        if (s.kind == Kind::Root) {
            fcm.has_root = true;
            fcm.root_first_curves.push_back(d.bindings[bi].first_curve);
            continue;
        }
        if (seen_slot[size_t(si)]) fcm.all_unique_slots = false;
        else seen_slot[size_t(si)] = 1;
        const Binding& b = d.bindings[bi];
        const bool is_c = b.first_curve >= const_base;
        if (!is_c) fcm.has_dynamic = true;
        const uint32_t off = is_c ? (b.first_curve - const_base) : b.first_curve;
        uint8_t mode = AnimatorRuntime::FastBind::kFallback;
        if (!b.is_pptr && !s.discrete) {
            if (s.kind == Kind::Rotation) {
                if (b.type_id == 4 && b.attribute == kTransformEuler) mode = AnimatorRuntime::FastBind::kRotEuler;
                else if (unit_const_q && is_c) mode = AnimatorRuntime::FastBind::kRotQuatUnitConst;
                else mode = AnimatorRuntime::FastBind::kRotQuat;
            } else if (s.kind == Kind::Position || s.kind == Kind::Scale) {
                mode = AnimatorRuntime::FastBind::kPosOrScale;
            } else if (b.curves == 1 && !s.human_rotation()) {
                mode = AnimatorRuntime::FastBind::kFloat1;
            }
        }
        const bool has_ld =
            ld_data != nullptr && !s.discrete && !s.human_rotation() &&
            (ld_data[bi].x != 0.0f || ld_data[bi].y != 0.0f || ld_data[bi].z != 0.0f);
        if (has_ld) fcm.has_any_loop_delta = true;
        const AnimatorRuntime::FastBind entry{si, off, uint16_t(bi), mode,
                                              AnimatorRuntime::FastBind::pack(is_c, b.custom_type, has_ld)};
        fcm.binds.push_back(entry);
        if (is_c && !has_ld && mode != AnimatorRuntime::FastBind::kFallback) {
            const float* const src = const_data + off;
            AnimatorRuntime::FastConstBind cb{};
            cb.slot_idx = si;
            switch (mode) {
                case AnimatorRuntime::FastBind::kRotEuler: {
                    float accum_q[4];
                    d.read_euler(uint16_t(bi), entry.euler_order(), src, accum_q);
                    fcm.const_rot_binds.push_back({si, {accum_q[0], accum_q[1], accum_q[2], accum_q[3]}});
                    d.read_euler(uint16_t(bi), entry.euler_order(), src, cb.single_val, nlayers > 1);
                    d.read_euler(uint16_t(bi), entry.euler_order(), src, cb.layer_val, true);
                    break;
                }
                case AnimatorRuntime::FastBind::kRotQuat: {
                    cb.single_val[0] = src[0];
                    cb.single_val[1] = src[1];
                    cb.single_val[2] = src[2];
                    cb.single_val[3] = src[3];
                    normalize_quat_inline(cb.single_val);
                    fcm.const_rot_binds.push_back(
                        {si, {cb.single_val[0], cb.single_val[1], cb.single_val[2], cb.single_val[3]}});
                    std::memcpy(cb.layer_val, cb.single_val, sizeof cb.layer_val);
#if !RADICAL_ANIM_NEON
                    if (nlayers > 1) normalize_quat_inline(cb.single_val);
                    const float n2 = cb.layer_val[0] * cb.layer_val[0] + cb.layer_val[1] * cb.layer_val[1] +
                                     cb.layer_val[2] * cb.layer_val[2] + cb.layer_val[3] * cb.layer_val[3];
                    if (n2 != 1.0f) normalize_quat_inline(cb.layer_val);
#endif
                    break;
                }
                case AnimatorRuntime::FastBind::kRotQuatUnitConst: {
                    cb.single_val[0] = src[0];
                    cb.single_val[1] = src[1];
                    cb.single_val[2] = src[2];
                    cb.single_val[3] = src[3];
                    fcm.const_rot_binds.push_back({si, {src[0], src[1], src[2], src[3]}});
                    std::memcpy(cb.layer_val, cb.single_val, sizeof cb.layer_val);
#if !RADICAL_ANIM_NEON
                    if (nlayers > 1) normalize_quat_inline(cb.single_val);
                    const float n2 = cb.layer_val[0] * cb.layer_val[0] + cb.layer_val[1] * cb.layer_val[1] +
                                     cb.layer_val[2] * cb.layer_val[2] + cb.layer_val[3] * cb.layer_val[3];
                    if (n2 != 1.0f) normalize_quat_inline(cb.layer_val);
#endif
                    break;
                }
                case AnimatorRuntime::FastBind::kPosOrScale:
                    cb.single_val[0] = src[0];
                    cb.single_val[1] = src[1];
                    cb.single_val[2] = src[2];
                    cb.single_val[3] = 0.0f;
                    fcm.const_vec3_binds.push_back({si, {src[0], src[1], src[2], 0.0f}});
                    std::memcpy(cb.layer_val, cb.single_val, sizeof cb.layer_val);
                    break;
                case AnimatorRuntime::FastBind::kFloat1:
                    cb.single_val[0] = src[0];
                    cb.single_val[1] = cb.single_val[2] = cb.single_val[3] = 0.0f;
                    fcm.const_f1_binds.push_back({si, src[0]});
                    std::memcpy(cb.layer_val, cb.single_val, sizeof cb.layer_val);
                    break;
                default:
                    break;
            }
            fcm.const_binds.push_back(cb);
        } else {
            fcm.dyn_binds.push_back(entry);
        }
    }
    auto& ref = rt->fast_clip_maps[cid];
    ref = std::move(fcm);
    rt->last_fast_clip_id = cid;
    rt->last_fast_clip = &ref;
    return &ref;
}

// A frame borrows scene pointers only between gather and the end of update_mode.
// All spans are offsets until gather finishes, so arena growth cannot invalidate them.
struct PreparedClip : Contribution {
    const MaskClipEntry* mask = nullptr;
    const std::vector<int32_t>* compiled = nullptr;
    const std::vector<int32_t>* direct = nullptr;
    const AnimatorRuntime::FastClipMap* fast = nullptr;
    ClipData::StreamedCursor* cursor = nullptr;
};

struct PreparedLayer : LayerWeights {
    size_t index, first, end;
    float weight;
};

struct PreparedMotions : LayerWeights {
    struct Range {
        const PreparedClip *first, *last;
        const PreparedClip* begin() const { return first; }
        const PreparedClip* end() const { return last; }
    } list;
};

struct PendingPPtr {
    const ClipData* clip;
    int32_t index;
};

// Indexed by bound slot, including AnimatorFloat, so parameter writes stay interleaved
// with other writes and script barriers exactly as in a synchronous evaluation.
struct OutputSlotWrite {
    float out[4]{};
    uint32_t stamp = 0;
    int32_t out_obj = 0;
    const ClipData* pptr_clip = nullptr;  // worker: unresolved PPtr index in out_obj
    Object* resolved_obj = nullptr;       // commit_job: pre-resolved target at job.flush
};

struct WorkerScratch {
    EvalScratch eval;
    ClipData::StreamedCursor reference_cursor;
    std::vector<SlotBlend> blends;
    std::vector<PendingPPtr> references;
    uint32_t stamp = 0;
};

struct HumanOutput {
    HumanPose pose;
    HumanJoints joints;
};

struct FrameJob {
    uint64_t order;
    std::shared_ptr<AnimatorRuntime> runtime;
    const RuntimeAnimatorController* controller;
    const HumanRig* rig;
    int32_t avatar;
    uint64_t avatar_sig = 0;
    uint64_t flush, retire, assets, mutation, params, overrides, names, ids, state_ver, canvas_gen, tgen, ui_tgen;
    uint32_t binding, hierarchy, cached_stamp, write_stamp = 0;
    uint32_t slot_write_first = 0;
    size_t slot_count = 0;
    float speed, dt, time_scale;
    int32_t culling_mode, update_mode;
    bool apply_root_motion, fire_events;
    uint32_t dirty_slot_count = 0;
    uint32_t worker_skipped_slots = 0;
    uint16_t worker_clean_domains = 0;
    float worker_write_eps = -1.0f;
    bool has_dirty_slots = false;
    bool has_pptr_writes = false;
    size_t first_layer, end_layer, first_clip;
    bool sync_fallback, single;
    bool cull_visual_hint = false;
    bool cull_completely_hint = false;
    bool defer_human_hint = false;
    bool cull_hint_all_quiet = false;
    uint32_t cull_hint_qtgen = 0;
    uint64_t cull_hint_frustum_epoch = 0;
    uint64_t cull_hint_tgen = 0;
    uint64_t cull_hint_ui_tgen = 0;
    uint64_t cull_hint_retire = 0;
    uint64_t cull_hint_flush = 0;
    uint64_t cull_hint_id_epoch = 0;
    uint64_t cull_hint_cam_gen = 0;
    uint64_t cull_hint_mc_epoch = 0;
    uint64_t cull_hint_mf_cgen = 0;
    uint64_t cull_hint_sb_epoch = 0;
    uint64_t cull_hint_canvas_gen = 0;
    uint64_t cull_hint_active_ep = 0;
    uint64_t cull_hint_sprite_ep = 0;
    uint64_t cull_hint_rprop_ep = 0;
    uint64_t cull_hint_ffield_ep = 0;
    uint32_t sample_cost = 0;
    float base_wd, single_t;
    bool time_invariant;
    uint8_t pptr_kind;
    Vector3 root_delta, human_delta;
    Quaternion root_rot;
    std::vector<PendingEvent> events;
    std::unique_ptr<HumanOutput> human;

    // A speculative step must be invisible to earlier scripts, including state queries,
    // Play, trigger consumption and nested Animator.Update. Swap back before dispatch.
    std::vector<MachineRuntime> machines;
    std::vector<uint8_t> bools;
    uint64_t stepped_params;
    void swap_state(AnimatorRuntime& rt) {
        machines.swap(rt.machines);
        bools.swap(rt.bval);
        // Trigger consumption can stamp blend lengths and leaves with the next
        // version. After rollback a callback could reuse it for different floats.
        if (stepped_params != rt.param_version) {
            for (auto& layer : rt.layer_len_cache)
                for (auto& entry : layer.slot) entry.param_version = 0;
            std::swap(stepped_params, rt.param_version);
        }
    }
};

struct FrameArena {
    bool busy = false;  // Nested updates from a callback use the serial evaluator.
    // First callback in the last normal and fixed passes, retained across clear().
    uint64_t first_callback[2]{UINT64_MAX, UINT64_MAX};
    std::vector<FrameJob> jobs;
    std::vector<size_t> eligible;
    std::vector<PreparedClip> all_contribs;
    std::vector<PreparedLayer> all_layers;
    std::vector<OutputSlotWrite> all_slot_writes;
    std::vector<uint32_t> all_dirty_slots;
    WorkerScratch ws[FrameWorkers::max_workers + 1];
    uint32_t write_stamp = 0;
    size_t used = 0, total_slot_writes = 0, max_slots = 0, max_curves = 0, max_streamed = 0, max_refs = 0;

    void clear() {
        for (size_t i = 0; i < used; ++i) {
            auto& job = jobs[i];
            job.runtime.reset();
            job.controller = nullptr;
            job.rig = nullptr;
            job.events.clear();
            job.slot_write_first = 0;
            job.slot_count = 0;
            job.dirty_slot_count = 0;
            job.worker_skipped_slots = 0;
            job.worker_clean_domains = 0;
            job.worker_write_eps = -1.0f;
            job.has_dirty_slots = false;
            job.has_pptr_writes = false;
            job.cull_visual_hint = false;
            job.cull_completely_hint = false;
            job.cull_hint_all_quiet = false;
            job.cull_hint_frustum_epoch = 0;
        }
        for (auto& w : ws) {
            w.references.clear();
            w.reference_cursor.reset();
        }
        used = total_slot_writes = max_slots = max_curves = max_streamed = max_refs = 0;
        eligible.clear();
        all_contribs.clear();
        all_layers.clear();
        busy = false;
    }
};

constexpr size_t kMinParallelJobs = 2;
int parallel_anim_override = -1;
size_t last_parallel_jobs = 0;
size_t last_parallel_commits = 0;
uint64_t g_dirty_slot_commits = 0;
uint64_t g_dirty_slot_bails = 0;
// Counts capacity reallocations on tracked FrameArena / FrameJob persistent buffers
// (frame.jobs, all_slot_writes, all_dirty_slots, job.machines, job.machines[].dropped, job.bools).
uint64_t g_frame_arena_reallocs = 0;

void copy_machines_reuse(std::vector<MachineRuntime>& dst, const std::vector<MachineRuntime>& src) {
    const size_t n = src.size();
    const size_t prev_cap = dst.capacity();
    if (dst.size() != n) dst.resize(n);
    if (dst.capacity() != prev_cap) ++g_frame_arena_reallocs;
    for (size_t i = 0; i < n; ++i) {
        const size_t prev_dcap = dst[i].dropped.capacity();
        dst[i].copy_from(src[i]);
        if (dst[i].dropped.capacity() != prev_dcap) ++g_frame_arena_reallocs;
    }
}

uint16_t compute_clean_domains(const AnimatorRuntime& rt, uint64_t cur_retire_ep) noexcept {
    if (!rt.written_valid || rt.written_retire_epoch != cur_retire_ep || rt.skippable_domain_mask == 0) return 0;
    uint16_t clean_domains = 0;
    uint16_t mask = rt.skippable_domain_mask;
    while (mask) {
        const unsigned bit = unsigned(__builtin_ctz(mask));
        mask &= uint16_t(mask - 1u);
        if (anim_write_epoch(AnimWriteDomain(bit)) == rt.written_epochs[bit])
            clean_domains |= uint16_t(1u << bit);
    }
    return clean_domains;
}

bool can_reuse_cached_slots(const AnimatorRuntime& rt, bool cull_visual) noexcept {
    if (rt.slots_out_synced) return true;
    if (cull_visual || !skip_unchanged_enabled() || rt.has_script_non_skippable) return false;
    const uint64_t cur_retire_ep = anim_retire_epoch();
    return rt.skippable_domain_mask != 0 &&
           compute_clean_domains(rt, cur_retire_ep) == rt.skippable_domain_mask;
}

// Resolve cache entries on the main thread. The maps are node-based, so later
// insertions cannot move entries already referenced by the frame.
void prepare_clip(FrameArena& frame, AnimatorRuntime* rt, const Contribution& c, const Layer* mask) {
    auto& pc = frame.all_contribs.emplace_back();
    static_cast<Contribution&>(pc) = c;
    c.clip->ensure_curves();
    const ClipData& d = *c.data;
    if (!d.meta_ready) d.ensure_meta();
    if (c.events_only || d.bindings.empty()) return;
    if (mask) pc.mask = &masked_clip_entry(rt->data, *mask, c.clip->data);
    frame.max_curves = std::max(frame.max_curves, size_t(d.streamed_count + d.dense_count) + 3);
}

void reserve_cursor(ClipData::StreamedCursor& cursor, size_t n) {
    cursor.offsets.reserve(n);
    cursor.coeffs.reserve(n * 5);
    cursor.chunks.reserve(n / ClipData::StreamedCursor::kChunkSize + 2);
}

void prepare_buffers(FrameArena& frame, FrameJob& job, AnimatorRuntime& rt) {
    const size_t end = frame.all_contribs.size();
    size_t cursors = rt.clip_cursors.size();
    for (size_t i = job.first_clip; i < end; ++i) {
        auto& c = frame.all_contribs[i];
        if (c.events_only || c.data->bindings.empty()) continue;
        if (!lookup_clip_slots(nullptr, &rt, c.clip, *c.data, c.clip_index, c.compiled, c.direct)) {
            job.sync_fallback = true;
            return;
        }
        if (!c.mask) c.fast = lookup_fast_clip_map(&rt, c.clip, *c.data, c.compiled, c.direct);
        if (!c.data->streamed_count) continue;
        if (c.clip_index >= 4096u) {
            job.sync_fallback = true;
            return;
        }
        cursors = std::max(cursors, size_t(c.clip_index) + 1);
    }
    // Resolve pointers only after the last possible resize.
    rt.clip_cursors.resize(cursors);
    size_t refs = 0;
    for (size_t i = job.first_clip; i < end; ++i) {
        auto& c = frame.all_contribs[i];
        if (c.events_only || c.data->bindings.empty()) continue;
        refs += c.data->pptr_count;
        const size_t n = c.data->streamed_count;
        if (!n) continue;
        auto& cursor = rt.clip_cursors[c.clip_index];
        c.cursor = &cursor;
        reserve_cursor(cursor, n);
        frame.max_streamed = std::max(frame.max_streamed, n);
    }
    frame.max_refs = std::max(frame.max_refs, refs);
    frame.max_slots = std::max(frame.max_slots, rt.slots.size());
    job.write_stamp = frame.write_stamp;
    job.slot_write_first = uint32_t(frame.total_slot_writes);
    job.slot_count = rt.slots.size();
    frame.total_slot_writes += job.slot_count;
    if (job.rig && !job.human) job.human = std::make_unique<HumanOutput>();
}

// Both paths use the same arithmetic. The worker specialization has no scene
// lookups, writes or lazy cache construction, even for additive reference poses.
template<bool Worker>
struct PoseSampler {
    Animator* a;
    AnimatorRuntime* rt;
    EvalScratch& scratch;
    uint64_t flush_epoch;
    FrameJob* job;
    OutputSlotWrite* job_writes;
    WorkerScratch* ws;
    uint32_t out_stamp;
    bool track_hold;

    uint32_t& stamp(Slot& s) {
        if constexpr (Worker) return job_writes[&s - rt->slots.data()].stamp;
        else return s.out_stamp;
    }

    ClipData::StreamedCursor* stream(const Contribution& c) {
        if constexpr (Worker) {
            return static_cast<const PreparedClip&>(c).cursor;
        } else {
            if (!c.data->streamed_count || c.clip_index >= 4096u) return nullptr;
            if (rt->clip_cursors.size() <= c.clip_index) rt->clip_cursors.resize(size_t(c.clip_index) + 1);
            return &rt->clip_cursors[c.clip_index];
        }
    }

    // In scratch, a positive handle indexes the deferred reference list. Zero
    // selects the slot default. Discrete blending copies the winning handle.
    Object* reference(const ClipData& d, int32_t index, int32_t* obj) {
        if constexpr (Worker) {
            ws->references.push_back({&d, index});
            *obj = int32_t(ws->references.size());
            return nullptr;
        } else {
            return d.resolve_pptr_fast(index, flush_epoch, obj);
        }
    }

    template<class Output>
    void write_reference(Output& sb, const ClipData& d, int32_t index) {
        if constexpr (std::is_same_v<Output, OutputSlotWrite>) {
            sb.pptr_clip = &d;
            sb.out_obj = index;
            job->has_pptr_writes = true;
        } else {
            sb.out_obj_ptr = reference(d, index, &sb.out_obj);
            sb.out_obj_flush_epoch = sb.out_obj_ptr ? flush_epoch : 0;
        }
    }

    void sample_reference(const ClipData& d, float* values, const MaskClipEntry* mask) {
        // Keep playback cursors at the sampled time. Only serial code can use the shared cache.
        auto* ref_cursor = Worker ? &ws->reference_cursor : nullptr;
        if (mask) d.sample_subset_dynamic(0, values, mask->active_curves, ref_cursor);
        else d.sample_dynamic(0, values, ref_cursor);
    }

    void maps(const Contribution& c, const std::vector<int32_t>*& compiled,
              const std::vector<int32_t>*& direct) {
        if constexpr (Worker) {
            const auto& pc = static_cast<const PreparedClip&>(c);
            compiled = pc.compiled;
            direct = pc.direct;
        } else {
            lookup_clip_slots(a, rt, c.clip, *c.data, c.clip_index, compiled, direct);
        }
    }

    const AnimatorRuntime::FastClipMap* fast_map(const Contribution& c, const std::vector<int32_t>* compiled,
                                                  const std::vector<int32_t>* direct) {
        if constexpr (Worker) return static_cast<const PreparedClip&>(c).fast;
        else return lookup_fast_clip_map(rt, c.clip, *c.data, compiled, direct);
    }

    const MaskClipEntry* mask_for(const Contribution& c, const Layer& layer, bool masked) {
        if constexpr (Worker) return static_cast<const PreparedClip&>(c).mask;
        else return masked && c.clip && c.clip->data ? &masked_clip_entry(rt->data, layer, c.clip->data) : nullptr;
    }

    void single(const Contribution& c, float t, uint8_t& pptr_kind, bool& time_invariant) {
        const ClipData& d = *c.data;
        const size_t nlayers = rt->data->layers.size();
        auto& values = scratch.values;
        const std::vector<int32_t>* compiled_map = nullptr;
        const std::vector<int32_t>* direct_slots = nullptr;
        maps(c, compiled_map, direct_slots);
        if (!Worker && !d.meta_ready) d.ensure_meta();
        const uint32_t const_base = d.streamed_count + d.dense_count;
        const float* const const_data = d.constants.data();
        const float phase = d.loop_phase(t);
        const Vector4* const loop_deltas =
            (phase != 0.0f && d.loop_deltas.size() >= d.bindings.size()) ? d.loop_deltas.data() : nullptr;
        const auto* fcm = !track_hold ? fast_map(c, compiled_map, direct_slots) : nullptr;
        const bool need_dynamic = const_base > 0 && (!fcm || fcm->has_dynamic || fcm->has_root);
        const float* vals = nullptr;
        if (!need_dynamic) {
            vals = const_data;
        } else {
            values.resize(size_t(const_base) + 3u);
            d.sample_dynamic(t, values.data(), stream(c));
            vals = values.data();
        }
        const bool unit_const_q = d.all_const_quats_unit;
        const size_t nbind =
            std::min(d.bindings.size(), compiled_map ? compiled_map->size() : direct_slots->size());
        const int32_t* unique_slots = compiled_map ? rt->compiled_unique_slots.data() : nullptr;
        const int32_t* map_data = compiled_map ? compiled_map->data() : direct_slots->data();
        Slot* slot_data = rt->slots.data();
        auto* blend_data = [&] {
            if constexpr (Worker) return job_writes;
            else return rt->slot_blends.data();
        }();
        auto eval_single_binding = [&](size_t bi) {
            const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
            if (si < 0) return;
            Slot& s = slot_data[size_t(si)];
            if (s.kind == Kind::Root) return;
            auto& sb = blend_data[size_t(si)];
            const Binding& b = d.bindings[bi];
            const uint32_t fc = b.first_curve;
            const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (vals + fc);
            if (b.is_pptr) {
                if (s.kind == Kind::Sprite) {
                    if (pptr_kind < AnimatorRuntime::kSinglePptrSprite)
                        pptr_kind = AnimatorRuntime::kSinglePptrSprite;
                } else {
                    pptr_kind = AnimatorRuntime::kSinglePptrAny;
                }
                sb.out[0] = sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                write_reference(sb, d, round_pptr_index(src[0]));
            } else {
                sb.out_obj = 0;
                if constexpr (Worker) sb.pptr_clip = nullptr;
                else {
                    sb.out_obj_ptr = nullptr;
                    sb.out_obj_flush_epoch = 0;
                }
                if (s.human_rotation()) {
                    if (!d.read_human_rotation(bi, vals, phase, sb.out)) return;
                } else if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                    d.read_euler(bi, b.custom_type, src, sb.out, nlayers > 1);
                } else {
                    sb.out[0] = src[0];
                    if (b.curves == 3) {
                        sb.out[1] = src[1];
                        sb.out[2] = src[2];
                        sb.out[3] = 0.0f;
                    } else if (b.curves == 4) {
                        sb.out[1] = src[1];
                        sb.out[2] = src[2];
                        sb.out[3] = src[3];
                        if (s.kind == Kind::Rotation) {
                            if (!(unit_const_q && fc >= const_base)) normalize_quat_inline(sb.out);
#if !RADICAL_ANIM_NEON
                            if (nlayers > 1) normalize_quat_inline(sb.out);
#endif
                        }
                    } else {
                        sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                    }
                }
            }
            if (phase && !s.discrete && !s.human_rotation()) d.apply_loop_pose(bi, phase, sb.out);
            if constexpr (!Worker) {
                if (track_hold) set_hold(s, sb, sb.out, sb.out_obj);
            }
            stamp(s) = out_stamp;
        };
        if (fcm) {
            const bool has_ld_active = loop_deltas != nullptr && fcm->has_any_loop_delta;
            const AnimatorRuntime::FastBind* fb;
            size_t nfb;
            if (fcm->all_unique_slots) {
                const auto* cb = fcm->const_binds.data();
                const size_t ncb = fcm->const_binds.size();
                for (size_t k = 0; k < ncb; ++k) {
                    const auto& e = cb[k];
                    auto& sb = blend_data[size_t(e.slot_idx)];
                    std::memcpy(sb.out, e.single_val, sizeof sb.out);
                    sb.out_obj = 0;
                    if constexpr (Worker) sb.pptr_clip = nullptr;
                    stamp(slot_data[size_t(e.slot_idx)]) = out_stamp;
                }
                fb = fcm->dyn_binds.data();
                nfb = fcm->dyn_binds.size();
            } else {
                fb = fcm->binds.data();
                nfb = fcm->binds.size();
            }
            for (size_t k = 0; k < nfb; ++k) {
                const auto& e = fb[k];
                const float* const src = e.is_const() ? (const_data + e.src_off) : (vals + e.src_off);
                auto& sb = blend_data[size_t(e.slot_idx)];
                switch (e.mode) {
                    case AnimatorRuntime::FastBind::kRotEuler: {
                        d.read_euler(e.bind_idx, e.euler_order(), src, sb.out, nlayers > 1);
                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                            const Vector4& ld = loop_deltas[e.bind_idx];
                            const Quaternion r = unity_math::qnormalize(
                                Quaternion{sb.out[0], sb.out[1], sb.out[2], sb.out[3]} *
                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                            sb.out[0] = r.x, sb.out[1] = r.y, sb.out[2] = r.z, sb.out[3] = r.w;
                        }
                        sb.out_obj = 0;
                        if constexpr (Worker) sb.pptr_clip = nullptr;
                        stamp(slot_data[size_t(e.slot_idx)]) = out_stamp;
                        break;
                    }
                    case AnimatorRuntime::FastBind::kRotQuat:
                        sb.out[0] = src[0], sb.out[1] = src[1], sb.out[2] = src[2], sb.out[3] = src[3];
                        normalize_quat_inline(sb.out);
#if !RADICAL_ANIM_NEON
                        if (nlayers > 1) normalize_quat_inline(sb.out);
#endif
                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                            const Vector4& ld = loop_deltas[e.bind_idx];
                            const Quaternion r = unity_math::qnormalize(
                                Quaternion{sb.out[0], sb.out[1], sb.out[2], sb.out[3]} *
                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                            sb.out[0] = r.x, sb.out[1] = r.y, sb.out[2] = r.z, sb.out[3] = r.w;
                        }
                        sb.out_obj = 0;
                        if constexpr (Worker) sb.pptr_clip = nullptr;
                        stamp(slot_data[size_t(e.slot_idx)]) = out_stamp;
                        break;
                    case AnimatorRuntime::FastBind::kRotQuatUnitConst:
                        sb.out[0] = src[0], sb.out[1] = src[1], sb.out[2] = src[2], sb.out[3] = src[3];
#if !RADICAL_ANIM_NEON
                        if (nlayers > 1) normalize_quat_inline(sb.out);
#endif
                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                            const Vector4& ld = loop_deltas[e.bind_idx];
                            const Quaternion r = unity_math::qnormalize(
                                Quaternion{sb.out[0], sb.out[1], sb.out[2], sb.out[3]} *
                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                            sb.out[0] = r.x, sb.out[1] = r.y, sb.out[2] = r.z, sb.out[3] = r.w;
                        }
                        sb.out_obj = 0;
                        if constexpr (Worker) sb.pptr_clip = nullptr;
                        stamp(slot_data[size_t(e.slot_idx)]) = out_stamp;
                        break;
                    case AnimatorRuntime::FastBind::kPosOrScale:
                        sb.out[0] = src[0], sb.out[1] = src[1], sb.out[2] = src[2], sb.out[3] = 0.0f;
                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                            const Vector4& ld = loop_deltas[e.bind_idx];
                            sb.out[0] += phase * ld.x;
                            sb.out[1] += phase * ld.y;
                            sb.out[2] += phase * ld.z;
                        }
                        sb.out_obj = 0;
                        if constexpr (Worker) sb.pptr_clip = nullptr;
                        stamp(slot_data[size_t(e.slot_idx)]) = out_stamp;
                        break;
                    case AnimatorRuntime::FastBind::kFloat1:
                        sb.out[0] = src[0], sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                            sb.out[0] += phase * loop_deltas[e.bind_idx].x;
                        }
                        sb.out_obj = 0;
                        if constexpr (Worker) sb.pptr_clip = nullptr;
                        stamp(slot_data[size_t(e.slot_idx)]) = out_stamp;
                        break;
                    default:
                        eval_single_binding(size_t(e.bind_idx));
                        break;
                }
            }
        } else {
            for (size_t bi = 0; bi < nbind; bi++) eval_single_binding(bi);
        }
        time_invariant = !need_dynamic && d.loop_deltas.empty();
    }

    template<class Motions>
    void layer(const Motions& motions, size_t l, float lw, float base_wd, bool has_mask,
               const HumanRig* human, Vector3& root_delta, Vector3& human_delta,
               Quaternion& root_rot, uint8_t& multi_pptr_kind, bool direct_job_out = false) {
        auto& values = scratch.values;
        auto& ref_values = scratch.ref_values;
        auto& touched = scratch.touched;
        const bool is_base_layer = (l == 0);
        const bool additive = l > 0 && rt->data->layers[l].blending == kLayerAdditive;
        const bool full_override = is_base_layer || (lw >= 1.0f && !additive);
        const auto& mask = rt->data->layers[l].skeleton_mask;
        // Generic clips can carry MotionT/MotionQ channels without a humanoid
        // Avatar. Their translation is already in model units.
        // A late clip override may introduce motion before maps() binds its slots.
        if (rt->root_motion && human_active(rt->data->layers[l], 0)) {
            Vector3 translation{};
            Quaternion rotation{0,0,0,1};
            bool has_motion = false;
            for (const Contribution& c : motions.list) {
                if (c.events_only || !c.data) continue;
                if (!Worker && c.clip) c.clip->ensure_curves();
                if (!Worker && !c.data->meta_ready) c.data->ensure_meta();
                bool contributes = false;
                for (int curve : c.data->motion_curves) contributes |= curve >= 0;
                if (!contributes) continue;
                has_motion = true;
                human_motion(c, c.weight, human ? human->avatar->data.scale : 1.f, translation, rotation);
            }
            if (has_motion) {
                const float w = is_base_layer ? 1.f : lw;
                const float below = additive ? 1.f : 1.f - w;
                human_delta = {below * human_delta.x + w * translation.x, below * human_delta.y + w * translation.y,
                               below * human_delta.z + w * translation.z};
                auto& q = root_rot;
                q = additive ? q * unity_math::slerp_unclamped({0,0,0,1}, rotation, w)
                             : unity_math::slerp_unclamped(q, rotation, w);
            }
        }
        const bool has_root = rt->root_motion;
        Slot* slot_data = rt->slots.data();
        SlotBlend* blend_data = Worker ? ws->blends.data() : rt->slot_blends.data();

        // Count active pose-contributing clips in this layer to unlock the zero-accumulation
        // direct-to-sb.out fast path for any single-clip full-override layer (base or masked upper).
        const Contribution* single_c = nullptr;
        uint32_t pose_clip_count = 0;
        for (const Contribution& c : motions.list) {
            if (c.events_only || !c.data || c.data->bindings.empty()) continue;
            single_c = &c;
            ++pose_clip_count;
        }
        if (pose_clip_count == 0) return;

        if (pose_clip_count == 1 && single_c->weight == 1.0f &&
            ((single_c->state == 0 && motions.state_weight[0] == 1.0f && motions.state_weight[1] == 0.0f) ||
             (single_c->state == 1 && motions.state_weight[1] == 1.0f && motions.state_weight[0] == 0.0f))) {
            const Contribution& c = *single_c;
            if (!Worker && c.clip) c.clip->ensure_curves();
            const ClipData& d = *c.data;
            if (!Worker && !d.meta_ready) d.ensure_meta();
            if (!d.has_duplicate_slot_keys) {
                const MaskClipEntry* mask_entry = mask_for(c, rt->data->layers[l], has_mask);
                const std::vector<uint32_t>* active_mask_binds = mask_entry ? &mask_entry->active_bindings : nullptr;
                if (active_mask_binds && active_mask_binds->empty()) return;
                const std::vector<int32_t>* compiled_map = nullptr;
                const std::vector<int32_t>* direct_slots = nullptr;
                maps(c, compiled_map, direct_slots);
                slot_data = rt->slots.data();
                blend_data = Worker ? ws->blends.data() : rt->slot_blends.data();
                const uint32_t const_base = d.streamed_count + d.dense_count;
                const float* const const_data = d.constants.data();
                const float t = clip_time(c, c.nt);
                const float phase = d.loop_phase(t);
                const size_t nbind =
                    std::min(d.bindings.size(), compiled_map ? compiled_map->size() : direct_slots->size());
                const Vector4* const loop_deltas =
                    (phase != 0.0f && d.loop_deltas.size() >= nbind) ? d.loop_deltas.data() : nullptr;
                const auto* direct_fcm =
                    (full_override && !active_mask_binds && !track_hold)
                        ? fast_map(c, compiled_map, direct_slots)
                        : nullptr;
                const bool need_dynamic =
                    const_base > 0 && (!direct_fcm || direct_fcm->has_dynamic || (has_root && direct_fcm->has_root));
                ClipData::StreamedCursor* cursor = nullptr;
                const float* vals = nullptr;
                if (!need_dynamic) {
                    vals = const_data;
                } else {
                    values.resize(size_t(const_base) + 3u);
                    cursor = stream(c);
                    if (mask_entry) d.sample_subset_dynamic(t, values.data(), mask_entry->active_curves, cursor);
                    else d.sample_dynamic(t, values.data(), cursor);
                    vals = values.data();
                }
                const float* rvals = nullptr;
                if (additive) {
                    if (const_base == 0) {
                        rvals = const_data;
                    } else {
                        ref_values.resize(size_t(const_base) + 3u);
                        sample_reference(d, ref_values.data(), mask_entry);
                        rvals = ref_values.data();
                    }
                }
                const bool unit_const_q = d.all_const_quats_unit;
                const int32_t* const unique_slots = compiled_map ? rt->compiled_unique_slots.data() : nullptr;
                const int32_t* const map_data = compiled_map ? compiled_map->data() : direct_slots->data();
                const Binding* const bind_data = d.bindings.data();

                if (full_override) {
                    const bool direct_out = Worker && direct_job_out;
                    OutputSlotWrite* const jw_data = direct_out ? job_writes : nullptr;
                    auto write_direct = [&](size_t bi) {
                        const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                        if (si < 0) return;
                        Slot& s = slot_data[size_t(si)];
                        const Binding& b = bind_data[bi];
                        const Kind kind = s.kind;
                        if (has_root && kind == Kind::Root) {
                            const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                            const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                            root_delta.x += p1.x - p0.x;
                            root_delta.y += p1.y - p0.y;
                            root_delta.z += p1.z - p0.z;
                            return;
                        }
                        SlotBlend& sb = blend_data[size_t(si)];
                        const uint32_t fc = b.first_curve;
                        const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (vals + fc);
                        if (!b.is_pptr) {
                            if (s.rotation()) {
                                float qv[4];
                                if (s.human_rotation()) {
                                    if (!d.read_human_rotation(bi, vals, phase, qv)) return;
                                } else if (b.type_id == 4 && b.attribute == kTransformEuler) {
                                    d.read_euler(bi, b.custom_type, src, qv, true);
                                } else {
                                    qv[0] = src[0], qv[1] = src[1], qv[2] = src[2], qv[3] = src[3];
                                    if (!(unit_const_q && fc >= const_base)) normalize_quat_inline(qv);
#if !RADICAL_ANIM_NEON
                                    // Match general multi-layer blending (normalizes once in value_of and once in layer_value).
                                    const float n2 = qv[0] * qv[0] + qv[1] * qv[1] + qv[2] * qv[2] + qv[3] * qv[3];
                                    if (n2 != 1.0f) normalize_quat_inline(qv);
#endif
                                }
                                if (loop_deltas && !s.human_rotation()) {
                                    const Vector4& ld = loop_deltas[bi];
                                    if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                        const Quaternion r = unity_math::qnormalize(
                                            Quaternion{qv[0], qv[1], qv[2], qv[3]} *
                                            Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                        qv[0] = r.x, qv[1] = r.y, qv[2] = r.z, qv[3] = r.w;
                                    }
                                }
                                sb.out[0] = qv[0], sb.out[1] = qv[1], sb.out[2] = qv[2], sb.out[3] = qv[3];
                            } else if (kind == Kind::Position || kind == Kind::Scale) {
                                float v0 = src[0], v1 = src[1], v2 = src[2];
                                if (loop_deltas) {
                                    const Vector4& ld = loop_deltas[bi];
                                    if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                        v0 += phase * ld.x;
                                        v1 += phase * ld.y;
                                        v2 += phase * ld.z;
                                    }
                                }
                                sb.out[0] = v0, sb.out[1] = v1, sb.out[2] = v2, sb.out[3] = 0.0f;
                            } else if (b.curves == 1) {
                                float v0 = src[0];
                                if (loop_deltas && !s.discrete) {
                                    const Vector4& ld = loop_deltas[bi];
                                    if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) v0 += phase * ld.x;
                                }
                                sb.out[0] = v0, sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                            } else {
                                sb.out[0] = sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                                for (int k = 0; k < b.curves && k < 4; k++) sb.out[k] = src[k];
                                if (phase && !s.discrete && !s.human_rotation()) d.apply_loop_pose(bi, phase, sb.out);
                            }
                            sb.out_obj = 0;
                            sb.out_obj_ptr = nullptr;
                            sb.out_obj_flush_epoch = 0;
                        } else {
                            if (kind == Kind::Sprite) {
                                if (multi_pptr_kind < AnimatorRuntime::kSinglePptrSprite)
                                    multi_pptr_kind = AnimatorRuntime::kSinglePptrSprite;
                            } else {
                                multi_pptr_kind = AnimatorRuntime::kSinglePptrAny;
                            }
                            sb.out[0] = sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                            write_reference(sb, d, round_pptr_index(src[0]));
                        }
                        if constexpr (Worker) {
                            if (direct_out) {
                                auto& ow = jw_data[size_t(si)];
                                std::memcpy(ow.out, sb.out, sizeof ow.out);
                                if (s.discrete && sb.out_obj) {
                                    const auto& ref = ws->references[size_t(sb.out_obj - 1)];
                                    ow.pptr_clip = ref.clip;
                                    ow.out_obj = ref.index;
                                    job->has_pptr_writes = true;
                                } else {
                                    ow.pptr_clip = nullptr;
                                    ow.out_obj = s.discrete ? s.def_obj : 0;
                                }
                                ow.stamp = out_stamp;
                                return;
                            }
                        }
                        if (!Worker && is_base_layer && track_hold) set_hold(s, sb, sb.out, sb.out_obj);
                        stamp(s) = out_stamp;
                    };
                    if (active_mask_binds) {
                        for (uint32_t bi : *active_mask_binds) {
                            if (bi >= nbind) break;
                            write_direct(size_t(bi));
                        }
                    } else if (const auto* fcm = direct_fcm; fcm) {
                        if (has_root && fcm->has_root) {
                            for (uint32_t rfc : fcm->root_first_curves) {
                                const Vector3 p0 = root_at(c, rfc, c.prev_nt);
                                const Vector3 p1 = root_at(c, rfc, c.nt);
                                root_delta.x += p1.x - p0.x;
                                root_delta.y += p1.y - p0.y;
                                root_delta.z += p1.z - p0.z;
                            }
                        }
                        const bool has_ld_active = loop_deltas != nullptr && fcm->has_any_loop_delta;
                        auto run_direct_fcm = [&](auto* out_arr, auto set_meta) {
                            const AnimatorRuntime::FastBind* fb;
                            size_t nfb;
                            if (fcm->all_unique_slots) {
                                const auto* cb = fcm->const_binds.data();
                                const size_t ncb = fcm->const_binds.size();
                                for (size_t k = 0; k < ncb; ++k) {
                                    const auto& e = cb[k];
                                    auto& dst = out_arr[size_t(e.slot_idx)];
                                    std::memcpy(dst.out, e.layer_val, sizeof dst.out);
                                    set_meta(dst, size_t(e.slot_idx));
                                }
                                fb = fcm->dyn_binds.data();
                                nfb = fcm->dyn_binds.size();
                            } else {
                                fb = fcm->binds.data();
                                nfb = fcm->binds.size();
                            }
                            for (size_t k = 0; k < nfb; ++k) {
                                const auto& e = fb[k];
                                const float* const src = e.is_const() ? (const_data + e.src_off) : (vals + e.src_off);
                                auto& dst = out_arr[size_t(e.slot_idx)];
                                switch (e.mode) {
                                    case AnimatorRuntime::FastBind::kRotEuler: {
                                        d.read_euler(e.bind_idx, e.euler_order(), src, dst.out, true);
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            const Quaternion r = unity_math::qnormalize(
                                                Quaternion{dst.out[0], dst.out[1], dst.out[2], dst.out[3]} *
                                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                            dst.out[0] = r.x, dst.out[1] = r.y, dst.out[2] = r.z, dst.out[3] = r.w;
                                        }
                                        set_meta(dst, size_t(e.slot_idx));
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kRotQuat: {
                                        dst.out[0] = src[0], dst.out[1] = src[1], dst.out[2] = src[2], dst.out[3] = src[3];
                                        normalize_quat_inline(dst.out);
#if !RADICAL_ANIM_NEON
                                        const float n2 = dst.out[0] * dst.out[0] + dst.out[1] * dst.out[1] +
                                                         dst.out[2] * dst.out[2] + dst.out[3] * dst.out[3];
                                        if (n2 != 1.0f) normalize_quat_inline(dst.out);
#endif
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            const Quaternion r = unity_math::qnormalize(
                                                Quaternion{dst.out[0], dst.out[1], dst.out[2], dst.out[3]} *
                                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                            dst.out[0] = r.x, dst.out[1] = r.y, dst.out[2] = r.z, dst.out[3] = r.w;
                                        }
                                        set_meta(dst, size_t(e.slot_idx));
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kRotQuatUnitConst: {
                                        dst.out[0] = src[0], dst.out[1] = src[1], dst.out[2] = src[2], dst.out[3] = src[3];
#if !RADICAL_ANIM_NEON
                                        const float n2 = dst.out[0] * dst.out[0] + dst.out[1] * dst.out[1] +
                                                         dst.out[2] * dst.out[2] + dst.out[3] * dst.out[3];
                                        if (n2 != 1.0f) normalize_quat_inline(dst.out);
#endif
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            const Quaternion r = unity_math::qnormalize(
                                                Quaternion{dst.out[0], dst.out[1], dst.out[2], dst.out[3]} *
                                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                            dst.out[0] = r.x, dst.out[1] = r.y, dst.out[2] = r.z, dst.out[3] = r.w;
                                        }
                                        set_meta(dst, size_t(e.slot_idx));
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kPosOrScale:
                                        dst.out[0] = src[0], dst.out[1] = src[1], dst.out[2] = src[2], dst.out[3] = 0.0f;
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            dst.out[0] += phase * ld.x;
                                            dst.out[1] += phase * ld.y;
                                            dst.out[2] += phase * ld.z;
                                        }
                                        set_meta(dst, size_t(e.slot_idx));
                                        break;
                                    case AnimatorRuntime::FastBind::kFloat1:
                                        dst.out[0] = src[0], dst.out[1] = dst.out[2] = dst.out[3] = 0.0f;
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            dst.out[0] += phase * loop_deltas[e.bind_idx].x;
                                        }
                                        set_meta(dst, size_t(e.slot_idx));
                                        break;
                                    default:
                                        write_direct(size_t(e.bind_idx));
                                        break;
                                }
                            }
                        };
                        if constexpr (Worker) {
                            if (direct_out) {
                                run_direct_fcm(jw_data, [&](OutputSlotWrite& dst, size_t) {
                                    dst.out_obj = 0;
                                    dst.pptr_clip = nullptr;
                                    dst.stamp = out_stamp;
                                });
                            } else {
                                run_direct_fcm(blend_data, [&](SlotBlend& dst, size_t si) {
                                    dst.out_obj = 0;
                                    stamp(slot_data[si]) = out_stamp;
                                });
                            }
                        } else {
                            run_direct_fcm(blend_data, [&](SlotBlend& dst, size_t si) {
                                dst.out_obj = 0;
                                stamp(slot_data[si]) = out_stamp;
                            });
                        }
                    } else {
                        for (size_t bi = 0; bi < nbind; bi++) write_direct(bi);
                    }
                    return;
                }

                // Single-clip partial-weight override or additive upper layer: compose directly onto sb.out
                // without touched[] / sb.acc / sb.ref_acc / second pass, and skip constant zero-delta curves in additive.
                auto load_base = [&](Slot& s, SlotBlend& sb, float base[4], int32_t& base_obj, Object*& base_obj_ptr) {
                    if (stamp(s) == out_stamp) {
                        base[0] = sb.out[0], base[1] = sb.out[1], base[2] = sb.out[2], base[3] = sb.out[3];
                        base_obj = sb.out_obj;
                        base_obj_ptr = (sb.out_obj_flush_epoch == flush_epoch) ? sb.out_obj_ptr : nullptr;
                    } else if (!Worker && (track_hold || base_wd < 1.0f)) {
                        rest_value(s, sb, base_wd, base, &base_obj, nullptr, flush_epoch);
                        base_obj_ptr = nullptr;
                    } else {
                        base[0] = s.def[0], base[1] = s.def[1], base[2] = s.def[2], base[3] = s.def[3];
                        base_obj = Worker ? 0 : s.def_obj;
                        base_obj_ptr = nullptr;
                    }
                };
                if (!additive) {
                    const float one_minus_lw = 1.0f - lw;
                    auto write_partial_override = [&](size_t bi) {
                        const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                        if (si < 0) return;
                        Slot& s = slot_data[size_t(si)];
                        const Binding& b = bind_data[bi];
                        const Kind kind = s.kind;
                        if (has_root && kind == Kind::Root) {
                            const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                            const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                            root_delta.x += (p1.x - p0.x) * lw;
                            root_delta.y += (p1.y - p0.y) * lw;
                            root_delta.z += (p1.z - p0.z) * lw;
                            return;
                        }
                        SlotBlend& sb = blend_data[size_t(si)];
                        const uint32_t fc = b.first_curve;
                        const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (vals + fc);
                        float base[4];
                        int32_t base_obj = 0;
                        Object* base_obj_ptr = nullptr;
                        load_base(s, sb, base, base_obj, base_obj_ptr);
                        if (b.is_pptr) {
                            if (kind == Kind::Sprite) {
                                if (multi_pptr_kind < AnimatorRuntime::kSinglePptrSprite)
                                    multi_pptr_kind = AnimatorRuntime::kSinglePptrSprite;
                            } else {
                                multi_pptr_kind = AnimatorRuntime::kSinglePptrAny;
                            }
                            if (lw >= 0.5f) {
                                sb.out[0] = sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                                write_reference(sb, d, round_pptr_index(src[0]));
                            } else {
                                sb.out[0] = base[0], sb.out[1] = base[1], sb.out[2] = base[2], sb.out[3] = base[3];
                                sb.out_obj = base_obj;
                                sb.out_obj_ptr = base_obj_ptr;
                                sb.out_obj_flush_epoch = base_obj_ptr ? flush_epoch : 0;
                            }
                            stamp(s) = out_stamp;
                            return;
                        }
                        if (s.rotation()) {
                            float qv[4];
                            if (s.human_rotation()) {
                                if (!d.read_human_rotation(bi, vals, phase, qv)) return;
                            } else if (b.type_id == 4 && b.attribute == kTransformEuler) {
                                d.read_euler(bi, b.custom_type, src, qv);
                            } else {
                                qv[0] = src[0], qv[1] = src[1], qv[2] = src[2], qv[3] = src[3];
                                if (!(unit_const_q && fc >= const_base)) normalize_quat_inline(qv);
                            }
                            if (loop_deltas && !s.human_rotation()) {
                                const Vector4& ld = loop_deltas[bi];
                                if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                    const Quaternion r = unity_math::qnormalize(
                                        Quaternion{qv[0], qv[1], qv[2], qv[3]} *
                                        Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                    qv[0] = r.x, qv[1] = r.y, qv[2] = r.z, qv[3] = r.w;
                                }
                            }
                            const float dot = base[0] * qv[0] + base[1] * qv[1] + base[2] * qv[2] + base[3] * qv[3];
                            const float slw = (dot < 0.0f) ? -lw : lw;
                            sb.out[0] = base[0] * one_minus_lw + slw * qv[0];
                            sb.out[1] = base[1] * one_minus_lw + slw * qv[1];
                            sb.out[2] = base[2] * one_minus_lw + slw * qv[2];
                            sb.out[3] = base[3] * one_minus_lw + slw * qv[3];
                            normalize_quat_inline(sb.out);
                            sb.out_obj = 0;
                            sb.out_obj_ptr = nullptr;
                            sb.out_obj_flush_epoch = 0;
                        } else if (kind == Kind::Position || kind == Kind::Scale) {
                            float v0 = src[0], v1 = src[1], v2 = src[2];
                            if (loop_deltas) {
                                const Vector4& ld = loop_deltas[bi];
                                if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                    v0 += phase * ld.x;
                                    v1 += phase * ld.y;
                                    v2 += phase * ld.z;
                                }
                            }
                            sb.out[0] = base[0] + (v0 - base[0]) * lw;
                            sb.out[1] = base[1] + (v1 - base[1]) * lw;
                            sb.out[2] = base[2] + (v2 - base[2]) * lw;
                            sb.out[3] = 0.0f;
                            sb.out_obj = 0;
                            sb.out_obj_ptr = nullptr;
                            sb.out_obj_flush_epoch = 0;
                        } else {
                            float lv[4] = {0, 0, 0, 0};
                            for (int k = 0; k < b.curves && k < 4; k++) lv[k] = src[k];
                            if (phase && !s.discrete) d.apply_loop_pose(bi, phase, lv);
                            for (int k = 0; k < 4; k++) sb.out[k] = base[k] + (lv[k] - base[k]) * lw;
                            if (s.discrete && lw < 0.5f) {
                                sb.out_obj = base_obj;
                                sb.out_obj_ptr = base_obj_ptr;
                                sb.out_obj_flush_epoch = base_obj_ptr ? flush_epoch : 0;
                            } else {
                                sb.out_obj = 0;
                                sb.out_obj_ptr = nullptr;
                                sb.out_obj_flush_epoch = 0;
                            }
                        }
                        stamp(s) = out_stamp;
                    };
                    if (active_mask_binds) {
                        for (uint32_t bi : *active_mask_binds) {
                            if (bi >= nbind) break;
                            write_partial_override(size_t(bi));
                        }
                    } else {
                        for (size_t bi = 0; bi < nbind; bi++) write_partial_override(bi);
                    }
                    return;
                }

                // Single-clip additive upper layer.
                auto write_single_additive = [&](size_t bi) {
                    const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                    if (si < 0) return;
                    Slot& s = slot_data[size_t(si)];
                    const Binding& b = bind_data[bi];
                    const Kind kind = s.kind;
                    if (kind == Kind::Root) {
                        const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                        const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                        root_delta.x += (p1.x - p0.x) * lw;
                        root_delta.y += (p1.y - p0.y) * lw;
                        root_delta.z += (p1.z - p0.z) * lw;
                        return;
                    }
                    const uint32_t fc = b.first_curve;
                    // Constant curve without loop-pose offset has identical value and ref pose: delta is 0.
                    if (fc >= const_base && phase == 0.0f && !b.is_pptr && !s.discrete && kind != Kind::Human) return;
                    SlotBlend& sb = blend_data[size_t(si)];
                    const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (vals + fc);
                    const float* const rsrc = (fc >= const_base) ? (const_data + (fc - const_base)) : (rvals + fc);
                    float base[4];
                    int32_t base_obj = 0;
                    Object* base_obj_ptr = nullptr;
                    load_base(s, sb, base, base_obj, base_obj_ptr);
                    if (b.is_pptr || s.discrete) {
                        if (b.is_pptr) {
                            if (kind == Kind::Sprite) {
                                if (multi_pptr_kind < AnimatorRuntime::kSinglePptrSprite)
                                    multi_pptr_kind = AnimatorRuntime::kSinglePptrSprite;
                            } else {
                                multi_pptr_kind = AnimatorRuntime::kSinglePptrAny;
                            }
                        }
                        sb.out[0] = base[0], sb.out[1] = base[1], sb.out[2] = base[2], sb.out[3] = base[3];
                        if (lw >= 0.5f) {
                            if (b.is_pptr) {
                                write_reference(sb, d, round_pptr_index(src[0]));
                            } else {
                                sb.out_obj = 0;
                                sb.out_obj_ptr = nullptr;
                                sb.out_obj_flush_epoch = 0;
                            }
                        } else {
                            sb.out_obj = base_obj;
                            sb.out_obj_ptr = base_obj_ptr;
                            sb.out_obj_flush_epoch = base_obj_ptr ? flush_epoch : 0;
                        }
                        stamp(s) = out_stamp;
                        return;
                    }
                    if (s.rotation()) {
                        float v[4], ref[4];
                        if (s.human_rotation()) {
                            if (!d.read_human_rotation(bi, vals, phase, v)) return;
                            d.read_human_rotation(bi, rvals, 0, ref);
                        } else if (b.type_id == 4 && b.attribute == kTransformEuler) {
                            d.read_euler(bi, b.custom_type, src, v);
                            d.read_euler(bi, b.custom_type, rsrc, ref);
                        } else {
                            v[0] = src[0], v[1] = src[1], v[2] = src[2], v[3] = src[3];
                            ref[0] = rsrc[0], ref[1] = rsrc[1], ref[2] = rsrc[2], ref[3] = rsrc[3];
                            if (!(unit_const_q && fc >= const_base)) {
                                normalize_quat_inline(v);
                                normalize_quat_inline(ref);
                            }
                        }
                        if (phase && !s.human_rotation()) d.apply_loop_pose(bi, phase, v);
                        if (b.type_id == 4 && b.attribute == kTransformEuler)
                            add_euler_delta(sb.out, base, v, ref, lw);
                        else
                            add_relative_rotation(sb.out, base, v, ref, lw, s.human_rotation());
                    } else if (kind == Kind::Position || kind == Kind::Scale) {
                        float v0 = src[0], v1 = src[1], v2 = src[2];
                        if (loop_deltas) {
                            const Vector4& ld = loop_deltas[bi];
                            if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                v0 += phase * ld.x;
                                v1 += phase * ld.y;
                                v2 += phase * ld.z;
                            }
                        }
                        sb.out[0] = base[0] + (v0 - rsrc[0]) * lw;
                        sb.out[1] = base[1] + (v1 - rsrc[1]) * lw;
                        sb.out[2] = base[2] + (v2 - rsrc[2]) * lw;
                        sb.out[3] = 0.0f;
                    } else {
                        float v[4] = {0, 0, 0, 0}, ref[4] = {0, 0, 0, 0};
                        for (int k = 0; k < b.curves && k < 4; k++) {
                            v[k] = src[k];
                            ref[k] = rsrc[k];
                        }
                        if (phase) d.apply_loop_pose(bi, phase, v);
                        for (int k = 0; k < 4; k++) sb.out[k] = base[k] + (v[k] - ref[k]) * lw;
                    }
                    sb.out_obj = 0;
                    sb.out_obj_ptr = nullptr;
                    sb.out_obj_flush_epoch = 0;
                    stamp(s) = out_stamp;
                };
                if (active_mask_binds) {
                    for (uint32_t bi : *active_mask_binds) {
                        if (bi >= nbind) break;
                        write_single_additive(size_t(bi));
                    }
                } else {
                    for (size_t bi = 0; bi < nbind; bi++) write_single_additive(bi);
                }
                return;
            }
        }

        const uint32_t layer_stamp = Worker ? ++ws->stamp : ++rt->stamp;
        touched.clear();
        uint32_t active_clips_in_layer = 0;
        for (const Contribution& c : motions.list) {
            if (c.events_only) continue;
            const ClipData& d = *c.data;
            if (d.bindings.empty()) continue;
            if (!Worker && c.clip) c.clip->ensure_curves();
            const std::vector<int32_t>* compiled_map = nullptr;
            const std::vector<int32_t>* direct_slots = nullptr;
            maps(c, compiled_map, direct_slots);
            slot_data = rt->slots.data();
            blend_data = Worker ? ws->blends.data() : rt->slot_blends.data();
            if (!Worker && !d.meta_ready) d.ensure_meta();
            ++active_clips_in_layer;
            const MaskClipEntry* mask_entry = mask_for(c, rt->data->layers[l], has_mask);
            const std::vector<uint32_t>* active_mask_binds = mask_entry ? &mask_entry->active_bindings : nullptr;
            if (active_mask_binds && active_mask_binds->empty()) continue;
            const uint32_t const_base = d.streamed_count + d.dense_count;
            const float* const const_data = d.constants.data();
            const float t = clip_time(c, c.nt);
            ClipData::StreamedCursor* cursor = nullptr;
            const float* vals = nullptr;
            if (const_base == 0) {
                vals = const_data;
            } else {
                values.resize(size_t(const_base) + 3u);
                cursor = stream(c);
                if (mask_entry) {
                    d.sample_subset_dynamic(t, values.data(), mask_entry->active_curves, cursor);
                } else {
                    d.sample_dynamic(t, values.data(), cursor);
                }
                vals = values.data();
            }
            const bool unit_const_q = d.all_const_quats_unit;
            const float phase = d.loop_phase(t);
            // An additive layer adds each clip's difference from its reference pose, its first frame (Unity's default
            // additive reference pose).
            const float* rvals = nullptr;
            if (additive) {
                if (const_base == 0) {
                    rvals = const_data;
                } else {
                    ref_values.resize(size_t(const_base) + 3u);
                    sample_reference(d, ref_values.data(), mask_entry);
                    rvals = ref_values.data();
                }
            }
            const size_t nbind =
                std::min(d.bindings.size(), compiled_map ? compiled_map->size() : direct_slots->size());
            const int32_t* const unique_slots = compiled_map ? rt->compiled_unique_slots.data() : nullptr;
            const int32_t* const map_data = compiled_map ? compiled_map->data() : direct_slots->data();
            const Binding* const bind_data = d.bindings.data();
            const float cw = c.weight;
            const uint8_t cstate = c.state;

            if (!additive) {
                // Hot path: standard non-additive blend/transition (both unmasked and AvatarMask-filtered).
                const Vector4* const loop_deltas =
                    (phase != 0.0f && d.loop_deltas.size() >= nbind) ? d.loop_deltas.data() : nullptr;
                auto process_non_additive = [&](size_t bi) {
                    const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                    if (si < 0) return;
                    const Slot& s = slot_data[size_t(si)];
                    const Binding& b = bind_data[bi];
                    const Kind kind = s.kind;
                    if (has_root && kind == Kind::Root) {
                        const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                        const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                        const float w = cw * (l == 0 ? 1.0f : lw);
                        root_delta.x += (p1.x - p0.x) * w;
                        root_delta.y += (p1.y - p0.y) * w;
                        root_delta.z += (p1.z - p0.z) * w;
                        return;
                    }
                    SlotBlend& sb = blend_data[size_t(si)];
                    const uint32_t fc = b.first_curve;
                    const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (vals + fc);
                    if (!b.is_pptr && !s.discrete) {
                        if (s.rotation()) {
                            float qv[4];
                            if (s.human_rotation()) {
                                if (!d.read_human_rotation(bi, vals, phase, qv)) return;
                            } else if (b.type_id == 4 && b.attribute == kTransformEuler) {
                                d.read_euler(bi, b.custom_type, src, qv);
                            } else {
                                qv[0] = src[0], qv[1] = src[1], qv[2] = src[2], qv[3] = src[3];
                                if (!(unit_const_q && fc >= const_base)) normalize_quat_inline(qv);
                            }
                            if (loop_deltas && !s.human_rotation()) {
                                const Vector4& ld = loop_deltas[bi];
                                if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                    const Quaternion r = unity_math::qnormalize(
                                        Quaternion{qv[0], qv[1], qv[2], qv[3]} *
                                        Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                    qv[0] = r.x, qv[1] = r.y, qv[2] = r.z, qv[3] = r.w;
                                }
                            }
                            const float v0 = qv[0], v1 = qv[1], v2 = qv[2], v3 = qv[3];
                            if (sb.layer_stamp != layer_stamp) {
                                touched.push_back(si);
                                sb.layer_stamp = layer_stamp;
                                sb.acc[0] = cw * v0;
                                sb.acc[1] = cw * v1;
                                sb.acc[2] = cw * v2;
                                sb.acc[3] = cw * v3;
                                sb.w = cw;
                                sb.w_state[0] = (cstate == 0) ? cw : 0.0f;
                                sb.w_state[1] = (cstate == 1) ? cw : 0.0f;
                            } else {
                                const float dot = sb.acc[0] * v0 + sb.acc[1] * v1 + sb.acc[2] * v2 + sb.acc[3] * v3;
                                const float sw = (dot < 0.0f) ? -cw : cw;
                                sb.acc[0] += sw * v0;
                                sb.acc[1] += sw * v1;
                                sb.acc[2] += sw * v2;
                                sb.acc[3] += sw * v3;
                                sb.w += cw;
                                if (cstate < 2) sb.w_state[cstate] += cw;
                            }
                            return;
                        }
                        if (kind == Kind::Position || kind == Kind::Scale) {
                            float v0 = src[0], v1 = src[1], v2 = src[2];
                            if (loop_deltas) {
                                const Vector4& ld = loop_deltas[bi];
                                if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) {
                                    v0 += phase * ld.x;
                                    v1 += phase * ld.y;
                                    v2 += phase * ld.z;
                                }
                            }
                            if (sb.layer_stamp != layer_stamp) {
                                touched.push_back(si);
                                sb.layer_stamp = layer_stamp;
                                sb.acc[0] = cw * v0;
                                sb.acc[1] = cw * v1;
                                sb.acc[2] = cw * v2;
                                sb.acc[3] = 0.0f;
                                sb.w = cw;
                                sb.w_state[0] = (cstate == 0) ? cw : 0.0f;
                                sb.w_state[1] = (cstate == 1) ? cw : 0.0f;
                            } else {
                                sb.acc[0] += cw * v0;
                                sb.acc[1] += cw * v1;
                                sb.acc[2] += cw * v2;
                                sb.w += cw;
                                if (cstate < 2) sb.w_state[cstate] += cw;
                            }
                            return;
                        }
                        if (b.curves == 1) {
                            float v0 = src[0];
                            if (loop_deltas) {
                                const Vector4& ld = loop_deltas[bi];
                                if (ld.x != 0.0f || ld.y != 0.0f || ld.z != 0.0f) v0 += phase * ld.x;
                            }
                            if (sb.layer_stamp != layer_stamp) {
                                touched.push_back(si);
                                sb.layer_stamp = layer_stamp;
                                sb.acc[0] = cw * v0;
                                sb.acc[1] = sb.acc[2] = sb.acc[3] = 0.0f;
                                sb.w = cw;
                                sb.w_state[0] = (cstate == 0) ? cw : 0.0f;
                                sb.w_state[1] = (cstate == 1) ? cw : 0.0f;
                            } else {
                                sb.acc[0] += cw * v0;
                                sb.w += cw;
                                if (cstate < 2) sb.w_state[cstate] += cw;
                            }
                            return;
                        }
                    }
                    float v[4] = {0, 0, 0, 0};
                    int32_t obj = 0;
                    Object* pobj = nullptr;
                    if (b.is_pptr) {
                        if (s.kind == Kind::Sprite) {
                            if (multi_pptr_kind < AnimatorRuntime::kSinglePptrSprite)
                                multi_pptr_kind = AnimatorRuntime::kSinglePptrSprite;
                        } else {
                            multi_pptr_kind = AnimatorRuntime::kSinglePptrAny;
                        }
                        pobj = reference(d, round_pptr_index(src[0]), &obj);
                    } else {
                        for (int k = 0; k < b.curves && k < 4; k++) v[k] = src[k];
                        if (phase && !s.discrete) d.apply_loop_pose(bi, phase, v);
                    }
                    if (sb.layer_stamp != layer_stamp) touched.push_back(si);
                    accumulate(s, sb, layer_stamp, v, nullptr, cw, b.is_pptr, obj, cstate, pobj);
                };
                if (active_mask_binds) {
                    for (uint32_t bi : *active_mask_binds) {
                        if (bi >= nbind) break;
                        process_non_additive(size_t(bi));
                    }
                } else if (const auto* fcm = fast_map(c, compiled_map, direct_slots); fcm) {
                    if (has_root && fcm->has_root) {
                        const float rw = cw * (l == 0 ? 1.0f : lw);
                        for (uint32_t rfc : fcm->root_first_curves) {
                            const Vector3 p0 = root_at(c, rfc, c.prev_nt);
                            const Vector3 p1 = root_at(c, rfc, c.nt);
                            root_delta.x += (p1.x - p0.x) * rw;
                            root_delta.y += (p1.y - p0.y) * rw;
                            root_delta.z += (p1.z - p0.z) * rw;
                        }
                    }
                    const float ws0 = (cstate == 0) ? cw : 0.0f;
                    const float ws1 = (cstate == 1) ? cw : 0.0f;
                    const bool has_ld_active = loop_deltas != nullptr && fcm->has_any_loop_delta;
                    // Retain unsplit binding order on serial partial-override layers with Write Defaults off,
                    // where rest_value() can invoke a non-pure registered getter that mutates another Transform.
                    if (fcm->all_unique_slots && (Worker || full_override || base_wd >= 1.0f)) {
                        const auto* cr = fcm->const_rot_binds.data();
                        const size_t ncr = fcm->const_rot_binds.size();
                        const auto* cv = fcm->const_vec3_binds.data();
                        const size_t ncv = fcm->const_vec3_binds.size();
                        const auto* cf = fcm->const_f1_binds.data();
                        const size_t ncf = fcm->const_f1_binds.size();
                        const auto* db = fcm->dyn_binds.data();
                        const size_t ndb = fcm->dyn_binds.size();
                        if (active_clips_in_layer == 1) {
                            touched.reserve(fcm->binds.size());
                            for (size_t k = 0; k < ncr; ++k) {
                                const auto& e = cr[k];
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                touched.push_back(e.slot_idx);
                                sb.layer_stamp = layer_stamp;
                                sb.acc[0] = cw * e.val[0];
                                sb.acc[1] = cw * e.val[1];
                                sb.acc[2] = cw * e.val[2];
                                sb.acc[3] = cw * e.val[3];
                                sb.w = cw;
                                sb.w_state[0] = ws0;
                                sb.w_state[1] = ws1;
                            }
                            for (size_t k = 0; k < ncv; ++k) {
                                const auto& e = cv[k];
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                touched.push_back(e.slot_idx);
                                sb.layer_stamp = layer_stamp;
                                sb.acc[0] = cw * e.val[0];
                                sb.acc[1] = cw * e.val[1];
                                sb.acc[2] = cw * e.val[2];
                                sb.acc[3] = 0.0f;
                                sb.w = cw;
                                sb.w_state[0] = ws0;
                                sb.w_state[1] = ws1;
                            }
                            for (size_t k = 0; k < ncf; ++k) {
                                const auto& e = cf[k];
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                touched.push_back(e.slot_idx);
                                sb.layer_stamp = layer_stamp;
                                sb.acc[0] = cw * e.val;
                                sb.acc[1] = sb.acc[2] = sb.acc[3] = 0.0f;
                                sb.w = cw;
                                sb.w_state[0] = ws0;
                                sb.w_state[1] = ws1;
                            }
                            for (size_t k = 0; k < ndb; ++k) {
                                const auto& e = db[k];
                                const float* const src = e.is_const() ? (const_data + e.src_off) : (vals + e.src_off);
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                switch (e.mode) {
                                    case AnimatorRuntime::FastBind::kRotEuler:
                                    case AnimatorRuntime::FastBind::kRotQuat:
                                    case AnimatorRuntime::FastBind::kRotQuatUnitConst: {
                                        float qv[4];
                                        if (e.mode == AnimatorRuntime::FastBind::kRotEuler) {
                                            d.read_euler(e.bind_idx, e.euler_order(), src, qv);
                                        } else {
                                            qv[0] = src[0], qv[1] = src[1], qv[2] = src[2], qv[3] = src[3];
                                            if (e.mode == AnimatorRuntime::FastBind::kRotQuat)
                                                normalize_quat_inline(qv);
                                        }
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            const Quaternion r = unity_math::qnormalize(
                                                Quaternion{qv[0], qv[1], qv[2], qv[3]} *
                                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                            qv[0] = r.x, qv[1] = r.y, qv[2] = r.z, qv[3] = r.w;
                                        }
                                        touched.push_back(e.slot_idx);
                                        sb.layer_stamp = layer_stamp;
                                        sb.acc[0] = cw * qv[0];
                                        sb.acc[1] = cw * qv[1];
                                        sb.acc[2] = cw * qv[2];
                                        sb.acc[3] = cw * qv[3];
                                        sb.w = cw;
                                        sb.w_state[0] = ws0;
                                        sb.w_state[1] = ws1;
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kPosOrScale: {
                                        float v0 = src[0], v1 = src[1], v2 = src[2];
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            v0 += phase * ld.x;
                                            v1 += phase * ld.y;
                                            v2 += phase * ld.z;
                                        }
                                        touched.push_back(e.slot_idx);
                                        sb.layer_stamp = layer_stamp;
                                        sb.acc[0] = cw * v0;
                                        sb.acc[1] = cw * v1;
                                        sb.acc[2] = cw * v2;
                                        sb.acc[3] = 0.0f;
                                        sb.w = cw;
                                        sb.w_state[0] = ws0;
                                        sb.w_state[1] = ws1;
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kFloat1: {
                                        float v0 = src[0];
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            v0 += phase * loop_deltas[e.bind_idx].x;
                                        }
                                        touched.push_back(e.slot_idx);
                                        sb.layer_stamp = layer_stamp;
                                        sb.acc[0] = cw * v0;
                                        sb.acc[1] = sb.acc[2] = sb.acc[3] = 0.0f;
                                        sb.w = cw;
                                        sb.w_state[0] = ws0;
                                        sb.w_state[1] = ws1;
                                        break;
                                    }
                                    default:
                                        process_non_additive(size_t(e.bind_idx));
                                        break;
                                }
                            }
                        } else {
                            for (size_t k = 0; k < ncr; ++k) {
                                const auto& e = cr[k];
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                const float v0 = e.val[0], v1 = e.val[1], v2 = e.val[2], v3 = e.val[3];
                                if (__builtin_expect(sb.layer_stamp == layer_stamp, 1)) {
                                    const float dot =
                                        sb.acc[0] * v0 + sb.acc[1] * v1 + sb.acc[2] * v2 + sb.acc[3] * v3;
                                    const float sw = (dot < 0.0f) ? -cw : cw;
                                    sb.acc[0] += sw * v0;
                                    sb.acc[1] += sw * v1;
                                    sb.acc[2] += sw * v2;
                                    sb.acc[3] += sw * v3;
                                    sb.w += cw;
                                    if (cstate < 2) sb.w_state[cstate] += cw;
                                } else {
                                    touched.push_back(e.slot_idx);
                                    sb.layer_stamp = layer_stamp;
                                    sb.acc[0] = cw * v0;
                                    sb.acc[1] = cw * v1;
                                    sb.acc[2] = cw * v2;
                                    sb.acc[3] = cw * v3;
                                    sb.w = cw;
                                    sb.w_state[0] = ws0;
                                    sb.w_state[1] = ws1;
                                }
                            }
                            for (size_t k = 0; k < ncv; ++k) {
                                const auto& e = cv[k];
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                if (__builtin_expect(sb.layer_stamp == layer_stamp, 1)) {
                                    sb.acc[0] += cw * e.val[0];
                                    sb.acc[1] += cw * e.val[1];
                                    sb.acc[2] += cw * e.val[2];
                                    sb.w += cw;
                                    if (cstate < 2) sb.w_state[cstate] += cw;
                                } else {
                                    touched.push_back(e.slot_idx);
                                    sb.layer_stamp = layer_stamp;
                                    sb.acc[0] = cw * e.val[0];
                                    sb.acc[1] = cw * e.val[1];
                                    sb.acc[2] = cw * e.val[2];
                                    sb.acc[3] = 0.0f;
                                    sb.w = cw;
                                    sb.w_state[0] = ws0;
                                    sb.w_state[1] = ws1;
                                }
                            }
                            for (size_t k = 0; k < ncf; ++k) {
                                const auto& e = cf[k];
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                if (__builtin_expect(sb.layer_stamp == layer_stamp, 1)) {
                                    sb.acc[0] += cw * e.val;
                                    sb.w += cw;
                                    if (cstate < 2) sb.w_state[cstate] += cw;
                                } else {
                                    touched.push_back(e.slot_idx);
                                    sb.layer_stamp = layer_stamp;
                                    sb.acc[0] = cw * e.val;
                                    sb.acc[1] = sb.acc[2] = sb.acc[3] = 0.0f;
                                    sb.w = cw;
                                    sb.w_state[0] = ws0;
                                    sb.w_state[1] = ws1;
                                }
                            }
                            for (size_t k = 0; k < ndb; ++k) {
                                const auto& e = db[k];
                                const float* const src = e.is_const() ? (const_data + e.src_off) : (vals + e.src_off);
                                SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                                switch (e.mode) {
                                    case AnimatorRuntime::FastBind::kRotEuler:
                                    case AnimatorRuntime::FastBind::kRotQuat:
                                    case AnimatorRuntime::FastBind::kRotQuatUnitConst: {
                                        float qv[4];
                                        if (e.mode == AnimatorRuntime::FastBind::kRotEuler) {
                                            d.read_euler(e.bind_idx, e.euler_order(), src, qv);
                                        } else {
                                            qv[0] = src[0], qv[1] = src[1], qv[2] = src[2], qv[3] = src[3];
                                            if (e.mode == AnimatorRuntime::FastBind::kRotQuat)
                                                normalize_quat_inline(qv);
                                        }
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            const Quaternion r = unity_math::qnormalize(
                                                Quaternion{qv[0], qv[1], qv[2], qv[3]} *
                                                Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                            qv[0] = r.x, qv[1] = r.y, qv[2] = r.z, qv[3] = r.w;
                                        }
                                        const float v0 = qv[0], v1 = qv[1], v2 = qv[2], v3 = qv[3];
                                        if (__builtin_expect(sb.layer_stamp == layer_stamp, 1)) {
                                            const float dot =
                                                sb.acc[0] * v0 + sb.acc[1] * v1 + sb.acc[2] * v2 + sb.acc[3] * v3;
                                            const float sw = (dot < 0.0f) ? -cw : cw;
                                            sb.acc[0] += sw * v0;
                                            sb.acc[1] += sw * v1;
                                            sb.acc[2] += sw * v2;
                                            sb.acc[3] += sw * v3;
                                            sb.w += cw;
                                            if (cstate < 2) sb.w_state[cstate] += cw;
                                        } else {
                                            touched.push_back(e.slot_idx);
                                            sb.layer_stamp = layer_stamp;
                                            sb.acc[0] = cw * v0;
                                            sb.acc[1] = cw * v1;
                                            sb.acc[2] = cw * v2;
                                            sb.acc[3] = cw * v3;
                                            sb.w = cw;
                                            sb.w_state[0] = ws0;
                                            sb.w_state[1] = ws1;
                                        }
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kPosOrScale: {
                                        float v0 = src[0], v1 = src[1], v2 = src[2];
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            const Vector4& ld = loop_deltas[e.bind_idx];
                                            v0 += phase * ld.x;
                                            v1 += phase * ld.y;
                                            v2 += phase * ld.z;
                                        }
                                        if (__builtin_expect(sb.layer_stamp == layer_stamp, 1)) {
                                            sb.acc[0] += cw * v0;
                                            sb.acc[1] += cw * v1;
                                            sb.acc[2] += cw * v2;
                                            sb.w += cw;
                                            if (cstate < 2) sb.w_state[cstate] += cw;
                                        } else {
                                            touched.push_back(e.slot_idx);
                                            sb.layer_stamp = layer_stamp;
                                            sb.acc[0] = cw * v0;
                                            sb.acc[1] = cw * v1;
                                            sb.acc[2] = cw * v2;
                                            sb.acc[3] = 0.0f;
                                            sb.w = cw;
                                            sb.w_state[0] = ws0;
                                            sb.w_state[1] = ws1;
                                        }
                                        break;
                                    }
                                    case AnimatorRuntime::FastBind::kFloat1: {
                                        float v0 = src[0];
                                        if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                            v0 += phase * loop_deltas[e.bind_idx].x;
                                        }
                                        if (__builtin_expect(sb.layer_stamp == layer_stamp, 1)) {
                                            sb.acc[0] += cw * v0;
                                            sb.w += cw;
                                            if (cstate < 2) sb.w_state[cstate] += cw;
                                        } else {
                                            touched.push_back(e.slot_idx);
                                            sb.layer_stamp = layer_stamp;
                                            sb.acc[0] = cw * v0;
                                            sb.acc[1] = sb.acc[2] = sb.acc[3] = 0.0f;
                                            sb.w = cw;
                                            sb.w_state[0] = ws0;
                                            sb.w_state[1] = ws1;
                                        }
                                        break;
                                    }
                                    default:
                                        process_non_additive(size_t(e.bind_idx));
                                        break;
                                }
                            }
                        }
                    } else {
                        const auto* fb = fcm->binds.data();
                        const size_t nfb = fcm->binds.size();
                        for (size_t k = 0; k < nfb; ++k) {
                            const auto& e = fb[k];
                            const float* const src = e.is_const() ? (const_data + e.src_off) : (vals + e.src_off);
                            SlotBlend& sb = blend_data[size_t(e.slot_idx)];
                            switch (e.mode) {
                                case AnimatorRuntime::FastBind::kRotEuler:
                                case AnimatorRuntime::FastBind::kRotQuat:
                                case AnimatorRuntime::FastBind::kRotQuatUnitConst: {
                                    float qv[4];
                                    if (e.mode == AnimatorRuntime::FastBind::kRotEuler) {
                                        d.read_euler(e.bind_idx, e.euler_order(), src, qv);
                                    } else {
                                        qv[0] = src[0], qv[1] = src[1], qv[2] = src[2], qv[3] = src[3];
                                        if (e.mode == AnimatorRuntime::FastBind::kRotQuat) normalize_quat_inline(qv);
                                    }
                                    if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                        const Vector4& ld = loop_deltas[e.bind_idx];
                                        const Quaternion r = unity_math::qnormalize(
                                            Quaternion{qv[0], qv[1], qv[2], qv[3]} *
                                            Quaternion{phase * ld.x, phase * ld.y, phase * ld.z, ld.w});
                                        qv[0] = r.x, qv[1] = r.y, qv[2] = r.z, qv[3] = r.w;
                                    }
                                    const float v0 = qv[0], v1 = qv[1], v2 = qv[2], v3 = qv[3];
                                    if (sb.layer_stamp != layer_stamp) {
                                        touched.push_back(e.slot_idx);
                                        sb.layer_stamp = layer_stamp;
                                        sb.acc[0] = cw * v0;
                                        sb.acc[1] = cw * v1;
                                        sb.acc[2] = cw * v2;
                                        sb.acc[3] = cw * v3;
                                        sb.w = cw;
                                        sb.w_state[0] = ws0;
                                        sb.w_state[1] = ws1;
                                    } else {
                                        const float dot = sb.acc[0] * v0 + sb.acc[1] * v1 + sb.acc[2] * v2 + sb.acc[3] * v3;
                                        const float sw = (dot < 0.0f) ? -cw : cw;
                                        sb.acc[0] += sw * v0;
                                        sb.acc[1] += sw * v1;
                                        sb.acc[2] += sw * v2;
                                        sb.acc[3] += sw * v3;
                                        sb.w += cw;
                                        if (cstate < 2) sb.w_state[cstate] += cw;
                                    }
                                    break;
                                }
                                case AnimatorRuntime::FastBind::kPosOrScale: {
                                    float v0 = src[0], v1 = src[1], v2 = src[2];
                                    if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                        const Vector4& ld = loop_deltas[e.bind_idx];
                                        v0 += phase * ld.x;
                                        v1 += phase * ld.y;
                                        v2 += phase * ld.z;
                                    }
                                    if (sb.layer_stamp != layer_stamp) {
                                        touched.push_back(e.slot_idx);
                                        sb.layer_stamp = layer_stamp;
                                        sb.acc[0] = cw * v0;
                                        sb.acc[1] = cw * v1;
                                        sb.acc[2] = cw * v2;
                                        sb.acc[3] = 0.0f;
                                        sb.w = cw;
                                        sb.w_state[0] = ws0;
                                        sb.w_state[1] = ws1;
                                    } else {
                                        sb.acc[0] += cw * v0;
                                        sb.acc[1] += cw * v1;
                                        sb.acc[2] += cw * v2;
                                        sb.w += cw;
                                        if (cstate < 2) sb.w_state[cstate] += cw;
                                    }
                                    break;
                                }
                                case AnimatorRuntime::FastBind::kFloat1: {
                                    float v0 = src[0];
                                    if (__builtin_expect(has_ld_active && e.has_loop_delta(), 0)) {
                                        v0 += phase * loop_deltas[e.bind_idx].x;
                                    }
                                    if (sb.layer_stamp != layer_stamp) {
                                        touched.push_back(e.slot_idx);
                                        sb.layer_stamp = layer_stamp;
                                        sb.acc[0] = cw * v0;
                                        sb.acc[1] = sb.acc[2] = sb.acc[3] = 0.0f;
                                        sb.w = cw;
                                        sb.w_state[0] = ws0;
                                        sb.w_state[1] = ws1;
                                    } else {
                                        sb.acc[0] += cw * v0;
                                        sb.w += cw;
                                        if (cstate < 2) sb.w_state[cstate] += cw;
                                    }
                                    break;
                                }
                                default:
                                    process_non_additive(size_t(e.bind_idx));
                                    break;
                            }
                        }
                    }
                } else {
                    for (size_t bi = 0; bi < nbind; bi++) process_non_additive(bi);
                }
                continue;
            }

            auto process_additive = [&](size_t bi) {
                const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                if (si < 0) return;
                const Slot& s = slot_data[size_t(si)];
                const Binding& b = bind_data[bi];
                if (mask && !active_mask_binds && b.type_id == 4 &&
                    !std::binary_search(mask->begin(), mask->end(), b.path))
                    return;
                if (s.kind == Kind::Root) {
                    const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                    const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                    const float w = cw * (l == 0 ? 1.0f : lw);
                    root_delta.x += (p1.x - p0.x) * w;
                    root_delta.y += (p1.y - p0.y) * w;
                    root_delta.z += (p1.z - p0.z) * w;
                    return;
                }
                float v[4] = {0, 0, 0, 0}, ref[4] = {0, 0, 0, 0};
                int32_t obj = 0;
                Object* pobj = nullptr;
                const uint32_t fc = b.first_curve;
                auto value_of = [&](const float* base_ptr, float* out) {
                    const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (base_ptr + fc);
                    if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                        d.read_euler(bi, b.custom_type, src, out);
                    } else {
                        for (int k = 0; k < b.curves && k < 4; k++) out[k] = src[k];
                        if (s.kind == Kind::Rotation && !(unit_const_q && fc >= const_base))
                            normalize_quat_inline(out);
                    }
                };
                if (b.is_pptr) {
                    if (s.kind == Kind::Sprite) {
                        if (multi_pptr_kind < AnimatorRuntime::kSinglePptrSprite)
                            multi_pptr_kind = AnimatorRuntime::kSinglePptrSprite;
                    } else {
                        multi_pptr_kind = AnimatorRuntime::kSinglePptrAny;
                    }
                    const float* const src = (fc >= const_base) ? (const_data + (fc - const_base)) : (vals + fc);
                    pobj = reference(d, round_pptr_index(src[0]), &obj);
                } else {
                    if (s.human_rotation()) {
                        if (!d.read_human_rotation(bi, vals, phase, v)) return;
                        d.read_human_rotation(bi, rvals, 0, ref);
                    } else {
                        value_of(vals, v);
                        if (phase && !s.discrete) d.apply_loop_pose(bi, phase, v);
                        if (additive) value_of(rvals, ref);
                    }
                }
                SlotBlend& sb = blend_data[size_t(si)];
                if (sb.layer_stamp != layer_stamp) {
                    touched.push_back(si);
                    sb.additive_euler = false;
                }
                if (b.type_id == 4 && b.attribute == kTransformEuler) sb.additive_euler = true;
                accumulate(s, sb, layer_stamp, v, additive && !b.is_pptr ? ref : nullptr, cw, b.is_pptr, obj,
                           cstate, pobj);
            };
            if (active_mask_binds) {
                for (uint32_t bi : *active_mask_binds) {
                    if (bi >= nbind) break;
                    process_additive(size_t(bi));
                }
            } else {
                for (size_t bi = 0; bi < nbind; bi++) process_additive(bi);
            }
        }
        // This layer's values over the layers below.
        for (int32_t si : touched) {
            Slot& s = slot_data[size_t(si)];
            SlotBlend& sb = blend_data[size_t(si)];
            // The weight the layer's states leave to the default: what each state that writes defaults doesn't
            // animate of this property. A state that doesn't write defaults leaves its part to the others.
            float wd_rest = 0.0f;
            if (motions.state_wd[0]) wd_rest += std::max(0.0f, motions.state_weight[0] - sb.w_state[0]);
            if (motions.state_wd[1]) wd_rest += std::max(0.0f, motions.state_weight[1] - sb.w_state[1]);
            // The layer's value from an accumulation: the weighted values, plus the default for wd_rest.
            auto layer_value = [&](const float* acc, float* out) {
                const float total = sb.w + wd_rest;
                if (s.rotation()) {
                    if (total > 0.0f) {
                        if (wd_rest > 0.0f) {
                            const float dot =
                                acc[0] * s.def[0] + acc[1] * s.def[1] + acc[2] * s.def[2] + acc[3] * s.def[3];
                            const float sw = (dot < 0.0f) ? -wd_rest : wd_rest;
                            out[0] = acc[0] + sw * s.def[0];
                            out[1] = acc[1] + sw * s.def[1];
                            out[2] = acc[2] + sw * s.def[2];
                            out[3] = acc[3] + sw * s.def[3];
                        } else {
                            out[0] = acc[0], out[1] = acc[1], out[2] = acc[2], out[3] = acc[3];
                        }
#if !RADICAL_ANIM_NEON
                        if (total != 1.0f) {
                            out[0] /= total, out[1] /= total, out[2] /= total, out[3] /= total;
                        }
#endif
                        normalize_quat_inline(out);
                    } else {
                        out[0] = s.def[0], out[1] = s.def[1], out[2] = s.def[2], out[3] = s.def[3];
                        normalize_quat_inline(out);
                    }
                    return;
                }
                if (total > 0.0f) {
#if RADICAL_ANIM_NEON
                    if (wd_rest > 0.0f) {
                        const float inv_t = 1.0f / total;
                        for (int i = 0; i < s.width; i++) out[i] = (acc[i] + wd_rest * s.def[i]) * inv_t;
                    } else if (total == 1.0f) {
                        for (int i = 0; i < s.width; i++) out[i] = acc[i];
                    } else {
                        const float inv_t = 1.0f / total;
                        for (int i = 0; i < s.width; i++) out[i] = acc[i] * inv_t;
                    }
#else
                    if (wd_rest > 0.0f) {
                        for (int i = 0; i < s.width; i++) out[i] = (acc[i] + wd_rest * s.def[i]) / total;
                    } else if (total == 1.0f) {
                        for (int i = 0; i < s.width; i++) out[i] = acc[i];
                    } else {
                        for (int i = 0; i < s.width; i++) out[i] = acc[i] / total;
                    }
#endif
                    for (int i = s.width; i < 4; i++) out[i] = 0.0f;
                } else {
                    std::memcpy(out, s.def, sizeof s.def);
                }
            };
            if (full_override && !s.discrete) {
                if constexpr (Worker) {
                    if (direct_job_out) {
                        auto& ow = job_writes[size_t(si)];
                        layer_value(sb.acc, ow.out);
                        ow.pptr_clip = nullptr;
                        ow.out_obj = 0;
                        ow.stamp = out_stamp;
                        continue;
                    }
                }
                // Direct write to sb.out (base layer or full-weight override layer): avoids temporary lv/res copies.
                layer_value(sb.acc, sb.out);
                sb.out_obj = sb.obj;
                if (!Worker) {
                    sb.out_obj_ptr = sb.obj_ptr;
                    sb.out_obj_flush_epoch = sb.obj_ptr ? flush_epoch : 0;
                    if (is_base_layer && track_hold) set_hold(s, sb, sb.out, sb.out_obj);
                }
                stamp(s) = out_stamp;
                continue;
            }
            if constexpr (Worker) {
                if (direct_job_out && full_override) {
                    auto& ow = job_writes[size_t(si)];
                    int32_t lobj = sb.obj;
                    if (wd_rest > sb.w) {
                        std::memcpy(ow.out, s.def, sizeof ow.out);
                        lobj = 0;
                    } else {
                        std::memcpy(ow.out, sb.acc, sizeof ow.out);
                    }
                    if (lobj) {
                        const auto& ref = ws->references[size_t(lobj - 1)];
                        ow.pptr_clip = ref.clip;
                        ow.out_obj = ref.index;
                        job->has_pptr_writes = true;
                    } else {
                        ow.pptr_clip = nullptr;
                        ow.out_obj = s.def_obj;
                    }
                    ow.stamp = out_stamp;
                    continue;
                }
            }
            float lv[4], ref[4];
            int32_t lobj = sb.obj;
            Object* lobj_ptr = sb.obj_ptr;
            if (s.discrete) {
                std::memcpy(lv, sb.acc, sizeof lv);
                if (wd_rest > sb.w) {
                    std::memcpy(lv, s.def, sizeof lv);
                    lobj = Worker ? 0 : s.def_obj;
                    lobj_ptr = nullptr;
                }
                std::memcpy(ref, lv, sizeof ref);
            } else {
                layer_value(sb.acc, lv);
                if (additive) layer_value(sb.ref_acc, ref);
            }
            const bool below = stamp(s) == out_stamp;
            float base[4];
            int32_t base_obj;
            Object* base_obj_ptr = nullptr;
            if (below) {
                std::memcpy(base, sb.out, sizeof base);
                base_obj = sb.out_obj;
                base_obj_ptr = (sb.out_obj_flush_epoch == flush_epoch) ? sb.out_obj_ptr : nullptr;
            } else if (!Worker && !is_base_layer && (track_hold || base_wd < 1.0f)) {
                rest_value(s, sb, base_wd, base, &base_obj, nullptr, flush_epoch);  // what the base layer leaves there
            } else {
                std::memcpy(base, s.def, sizeof base);
                base_obj = Worker ? 0 : s.def_obj;
            }
            if (!Worker && is_base_layer && track_hold) set_hold(s, sb, lv, lobj);
            float res[4];
            int32_t res_obj = lobj;
            Object* res_obj_ptr = lobj_ptr;
            if (full_override) {
                std::memcpy(res, lv, sizeof res);
            } else if (additive) {
                if (s.discrete) {
                    std::memcpy(res, base, sizeof res);
                    if (lw >= 0.5f) {
                        res_obj = lobj;
                        res_obj_ptr = lobj_ptr;
                    } else {
                        res_obj = base_obj;
                        res_obj_ptr = base_obj_ptr;
                    }
                } else if (s.rotation()) {
                    if (sb.additive_euler) add_euler_delta(res, base, lv, ref, lw);
                    else add_relative_rotation(res, base, lv, ref, lw, s.human_rotation());
                } else {
                    for (int i = 0; i < 4; i++) res[i] = base[i] + (lv[i] - ref[i]) * lw;
                }
            } else {
                if (s.rotation()) {
                    const float dot = base[0] * lv[0] + base[1] * lv[1] + base[2] * lv[2] + base[3] * lv[3];
                    const float sign = dot < 0 ? -1.0f : 1.0f;
                    for (int i = 0; i < 4; i++) res[i] = base[i] * (1 - lw) + sign * lv[i] * lw;
                    normalize_quat_inline(res);
                } else {
                    for (int i = 0; i < 4; i++) res[i] = base[i] + (lv[i] - base[i]) * lw;
                }
                if (s.discrete) {
                    if (lw >= 0.5f) {
                        res_obj = lobj;
                        res_obj_ptr = lobj_ptr;
                    } else {
                        res_obj = base_obj;
                        res_obj_ptr = base_obj_ptr;
                    }
                }
            }
            std::memcpy(sb.out, res, sizeof res);
            sb.out_obj = res_obj;
            sb.out_obj_ptr = res_obj_ptr;
            sb.out_obj_flush_epoch = res_obj_ptr ? flush_epoch : 0;
            stamp(s) = out_stamp;
        }
    }
};


void cache_single(AnimatorRuntime* rt, const AnimationClip* clip, const ClipData& d, float t, float base_wd,
                  uint32_t out_stamp, uint8_t pptr_kind, bool time_invariant) {
    rt->last_single_clip = clip;
    rt->last_single_data = &d;
    rt->last_single_data_version = clip->data_version;
    rt->last_single_t = t;
    rt->last_single_wd = base_wd;
    rt->last_single_out_stamp = out_stamp;
    rt->last_single_pptr_kind = pptr_kind;
    rt->last_single_time_invariant = time_invariant;
    if (pptr_kind == AnimatorRuntime::kSinglePptrSprite) {
        rt->last_single_pptr_epoch = sprite_retire_epoch();
    } else if (pptr_kind == AnimatorRuntime::kSinglePptrAny) {
        rt->last_single_pptr_epoch = object_retire_epoch();
    } else {
        rt->last_single_pptr_epoch = 0;
    }
}

void cache_multi(AnimatorRuntime* rt, const RuntimeAnimatorController* ctrl_ptr, uint64_t cur_ov_ver,
                 uint64_t asset_epoch, float base_wd, uint32_t out_stamp, uint8_t multi_pptr_kind,
                 bool has_active_upper_layer) {
    const bool track_hold = rt->data->needs_hold_tracking;
    auto& mp = rt->multi_pose;
    if (track_hold && has_active_upper_layer && base_wd < 1.0f) {
        mp.valid = false;
    } else {
        mp.valid = true;
        mp.out_stamp = out_stamp;
        mp.end_stamp = rt->stamp;
        mp.base_wd = base_wd;
        mp.pptr_kind = multi_pptr_kind;
        if (multi_pptr_kind == AnimatorRuntime::kSinglePptrSprite) {
            mp.pptr_epoch = sprite_retire_epoch();
        } else if (multi_pptr_kind == AnimatorRuntime::kSinglePptrAny) {
            mp.pptr_epoch = object_retire_epoch();
        } else {
            mp.pptr_epoch = 0;
        }
        mp.param_version = rt->param_version;
        mp.asset_epoch = asset_epoch;
        mp.override_version = cur_ov_ver;
        mp.controller = ctrl_ptr;
        mp.base_controller = ctrl_ptr ? ctrl_ptr->base_controller : nullptr;
        mp.plan = rt->compiled_plan.get();
        const size_t nm = rt->machines.size();
        mp.machines.resize(nm);
        for (size_t mi = 0; mi < nm; ++mi) {
            const MachineRuntime& m = rt->machines[mi];
            mp.machines[mi] = {m.cur.state, m.next.state, m.cur.time, m.next.time, m.progress, m.in_transition};
        }
        mp.layer_weights.assign(rt->layer_weights.begin(), rt->layer_weights.end());
    }
}

// Capture eligibility on the real commit only. A transition may take several
// zero steps (including instantaneous transitions), and a curve can write a
// parameter that drives the *next* step. Neither is a fixed pose yet.
bool settled_pose(const Animator& a, const AnimatorRuntime& rt, const HumanRig* human) {
    if (!rt.written_valid || rt.root_motion || rt.has_on_animator_move || a.apply_root_motion ||
        !rt.bound || rt.revalidate || rt.pending_timeline_release || !rt.compiled_plan ||
        // Override clips can leave material slots bound outside the base plan.
        rt.compiled_plan->has_material_bindings ||
        (rt.skippable_domain_mask & (1u << uint8_t(AnimWriteDomain::Material))) != 0 ||
        (rt.data->needs_hold_tracking && rt.written_base_wd < 1)) return false;
    for (const auto& m : rt.machines)
        if (m.in_transition || m.entry_pending || m.cur.hold_entry || !m.dropped.empty() ||
            m.cur.time != m.cur.prev) return false;
    for (size_t i = 0; i < rt.bval.size(); ++i)
        if (rt.bval[i] && rt.data->parameters[i].type == kParamTrigger) return false;
    // These slots are local to the Animator. All other unversioned writes
    // (including managed setters and aliased fields) must run every step.
    for (int32_t i : rt.non_skippable_slots) {
        const auto kind = rt.slots[size_t(i)].kind;
        if (kind != Kind::AnimatorFloat && !(kind == Kind::Human && human)) return false;
    }
    for (auto* c : a.game_object->components) {
        if (!c || c->class_id != ClassID::MonoBehaviour) continue;
        auto* klass = c->managed_class.load();
        if (klass && (cached_on_animator_move(klass) || cached_on_animator_ik(klass))) return false;
    }
    if (human) {
        if (human->dirty || (human->has_pose && human->applied_avatar_sig != human_avatar_solve_sig(*human)))
            return false;
        for (const auto& layer : rt.data->layers)
            if (layer.ik_pass) return false;
    }
    return true;
}

#ifdef RADICAL_PHYSICS3D
physics3d::Rigidbody* root_motion_body(Transform* t, float dt) {
    if (!(dt > 0) || !t->game_object->has_activity_observer(GameObject::kObserverRigidbody)) return nullptr;
    for (auto* c : t->game_object->components) {
        auto* rb = fast_object_cast<physics3d::Rigidbody>(c);
        if (!rb || rb->destroyed || rb->destroying) continue;
        return rb->dynamics.kinematic || rb->dynamics.use_gravity ? nullptr : rb;
    }
    return nullptr;
}
#endif

void apply_root_rotation(Transform* t, const Quaternion& delta, float dt) {
    const Quaternion target = t->rotation() * delta;
#ifdef RADICAL_PHYSICS3D
    if (auto* rb = root_motion_body(t, dt)) {
        // As with velocity, the last evaluation supplies the next physics step.
        // A render frame without a simulation step must not add another turn.
        rb->move_rotation = target;
        rb->set_sleeping(false);
        return;
    }
#else
    (void)dt;
#endif
    t->set_rotation(target);
}

void apply_root_translation(Transform* t, const Vector3& delta, float dt, bool planar_motion) {
#ifdef RADICAL_PHYSICS3D
    // With a dynamic body, root translation drives the next simulation step.
    // Preserve the physical velocity along the animator's up axis, even when
    // the character's parent is rotated. Keep gravity blending on the old path.
    if (auto* rb = planar_motion ? root_motion_body(t, dt) : nullptr) {
        const auto up = t->transform_direction({0, 1, 0});
        const float norm2 = up.x * up.x + up.y * up.y + up.z * up.z;
        if (norm2 > 0) {
            auto& v = rb->velocity.linear;
            const Vector3 speed{delta.x / dt, delta.y / dt, delta.z / dt};
            const float adjust = ((v.x - speed.x) * up.x + (v.y - speed.y) * up.y + (v.z - speed.z) * up.z) / norm2;
            const Vector3 target{speed.x + up.x * adjust, speed.y + up.y * adjust, speed.z + up.z * adjust};
            if (v.x != target.x || v.y != target.y || v.z != target.z) {
                v = target;
                rb->set_sleeping(false);
            }
            return;
        }
    }
#else
    (void)dt;
    (void)planar_motion;
#endif
    const Vector3 p = t->position();
    const Vector3 next{p.x + delta.x, p.y + delta.y, p.z + delta.z};
    // Reprojecting an unchanged world position through the parent introduces
    // round-off that accumulates every frame, even while the clock is paused.
    if (next.x != p.x || next.y != p.y || next.z != p.z) t->set_position(next);
}

// The sole scene-writing path, including all callbacks, re-entrancy and destruction checks.
bool commit_pose(Animator* a, AnimatorRuntime* rt, EvalScratch& scratch, float dt, float time_scale, bool unscaled,
                 uint64_t flush_epoch, bool cull_visual, HumanRig* human, Vector3 root_delta, Vector3 human_delta,
                 uint32_t out_stamp, float base_wd, bool same_pose, const std::vector<PendingEvent>& events,
                 uint64_t initial_params, const HumanOutput* sampled = nullptr,
                 const OutputSlotWrite* sampled_writes = nullptr, uint32_t sampled_ws_stamp = 0,
                 bool sampled_has_pptr = false, const uint32_t* dirty_slots = nullptr,
                 uint32_t dirty_slot_count = 0, uint32_t worker_skipped_slots = 0,
                 uint16_t dirty_clean_domains = 0, float dirty_write_eps = -1.0f) {
    rt->paused.valid = false;
    const bool track_hold = rt->data->needs_hold_tracking;
    const size_t nlayers = rt->data->layers.size();
    bool ran_scripts = false;
    const int32_t id = a->instance_id;
    auto still_ours = [&]() { return find_object(id) == a && a->runtime.get() == rt; };
    // Root motion.
    rt->delta_position = {0, 0, 0};
    rt->velocity = {0, 0, 0};
    if (rt->root_motion && a->game_object) {
        if (Transform* t = a->game_object->transform()) {
            const Vector3 wd = t->transform_vector({root_delta.x + human_delta.x, root_delta.y + human_delta.y,
                                                     root_delta.z + human_delta.z});
            rt->delta_position = wd;
            const float ts = unscaled ? 1.0f : time_scale;
            if (dt > 0.0f) rt->velocity = {wd.x / dt * ts, wd.y / dt * ts, wd.z / dt * ts};
        }
    }

    // The scene. Properties no layer animated get what the base layer's states leave them (rest_value).
    Transform* const anim_root = a->game_object ? a->game_object->transform() : nullptr;
    uint16_t anim_depth = 0;
    bool anim_depth_valid = false;
    auto get_anim_depth = [&]() -> uint16_t {
        if (!anim_depth_valid) {
            anim_depth = transform_depth(anim_root);
            anim_depth_valid = true;
        }
        return anim_depth;
    };
    if (!cull_visual || rt->has_unculled_slots) {
        std::vector<int32_t>& applied_scripts = scratch.applied_scripts;
        applied_scripts.clear();
        Object* last_wrap_obj = nullptr;
        Il2CppObject* last_wrap = nullptr;
        const size_t nslots = rt->slots.size();
        Slot* slot_data = rt->slots.data();
        SlotBlend* blend_data = rt->slot_blends.data();
        auto resolved_pre_obj = [&](size_t si, bool animated, int32_t obj) -> Object* {
            if (!animated || obj == 0) return nullptr;
            const SlotBlend& sb = blend_data[si];
            if (sb.out_obj_ptr && sb.out_obj_flush_epoch == flush_epoch && !sb.out_obj_ptr->destroyed &&
                !sb.out_obj_ptr->destroying && sb.out_obj_ptr->instance_id == obj) {
                return sb.out_obj_ptr;
            }
            return nullptr;
        };

        const bool skip_on = skip_unchanged_enabled();
        const float write_eps = skip_on ? anim_write_eps() : 0.0f;
        const uint64_t cur_retire_ep = anim_retire_epoch();
        uint64_t cur_cull_retire = cull_retire_epoch();
        uint16_t clean_domains = skip_on ? compute_clean_domains(*rt, cur_retire_ep) : 0;
        const bool all_skippable_clean =
            skip_on && rt->written_valid && rt->skippable_domain_mask != 0 &&
            rt->written_retire_epoch == cur_retire_ep && clean_domains == rt->skippable_domain_mask;
        const bool whole_skip =
            !cull_visual && same_pose && all_skippable_clean && !rt->has_script_non_skippable &&
            rt->written_out_stamp == out_stamp && rt->written_base_wd == base_wd;

        if (whole_skip) {
            // Whole-Animator O(1) skip: same single-clip pose and no skippable domain epoch or retire epoch moved
            // since our last clean write pass. Execute only non-skippable slots (e.g. managed script fields).
            g_skip_stats.whole_skipped_animators++;
            g_skip_stats.whole_skipped_slots += nslots - rt->non_skippable_slots.size();
            size_t local_written = 0;
            for (int32_t si_i32 : rt->non_skippable_slots) {
                const size_t si = size_t(si_i32);
                Slot& s = slot_data[si];
                const bool animated = s.out_stamp == out_stamp;
                if (!animated && base_wd <= 0.0f) continue;
                Object* o = slot_target_fast(s, cur_cull_retire);
                if (!o) continue;
                if (s.kind <= Kind::Scale && __builtin_expect(o->anim_shared, 0)) {
                    rt->written_valid = false;
                    auto* tr = static_cast<Transform*>(o);
                    if (!allow_controller_transform_write(tr, s.kind, get_anim_depth(), tr == anim_root)) continue;
                }
                const float* v = nullptr;
                int32_t obj = 0;
                if (animated) {
                    SlotBlend& sb = blend_data[si];
                    v = sb.out;
                    obj = sb.out_obj;
                    if (track_hold) {
                        std::memcpy(sb.wrote, v, sizeof sb.wrote);
                        sb.wrote_obj = obj;
                        sb.has_wrote = true;
                        s.wrote_is_def = false;
                    }
                } else {
                    v = s.def;
                    obj = s.def_obj;
                    if (track_hold && !s.wrote_is_def) {
                        SlotBlend& sb = blend_data[si];
                        set_hold(s, sb, s.def, s.def_obj);
                        std::memcpy(sb.wrote, s.def, sizeof sb.wrote);
                        sb.wrote_obj = s.def_obj;
                        sb.has_wrote = true;
                        s.wrote_is_def = true;
                    }
                }
                const Kind kind = s.kind;
                const int32_t target = s.target;
                Il2CppObject* pre_wrap = nullptr;
                if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) {
                    if (o == last_wrap_obj) {
                        pre_wrap = last_wrap;
                    } else {
                        pre_wrap = managed::bound_wrapper(o);
                        last_wrap_obj = o;
                        last_wrap = pre_wrap;
                    }
                }
                local_written++;
                const bool changed = write_slot(s, o, v, obj, pre_wrap, true, resolved_pre_obj(si, animated, obj), animated);
                if (changed) {
                    if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) applied_scripts.push_back(target);
                    else if (kind == Kind::MaterialRef) rt->written_valid = false;
                }
            }
            g_skip_stats.slot_written += local_written;
        } else {
            // Bulk-copying the worker HumanPose before the slot loop is only observable-identical to serial
            // when no bound slot can invoke a mid-loop callback (e.g. Active/BehaviourEnabled/RendererEnabled
            // or non-pure Registered calling Animator.WriteDefaultValues()).
            const bool bulk_human_pose =
                sampled != nullptr && human != nullptr && !cull_visual &&
                (!track_hold || base_wd >= 1.0f) &&
                !rt->has_callback_capable_slot && !rt->has_script_non_skippable;
            const bool skip_human_slots = (!track_hold || base_wd >= 1.0f) && (!human || bulk_human_pose);
            if (bulk_human_pose) {
                *static_cast<HumanPose*>(human) = sampled->pose;
            } else if (sampled && human) {
                human->begin_pose();
            }
            const uint64_t sampled_flush_epoch = flush_epoch;
            bool write_ran_scripts = false;
            bool saw_shared_transform = false;
            bool saw_material_ref_change = false;
            size_t local_skipped = 0;
            size_t local_written = 0;
            Transform* pending_dirty_tr = nullptr;
            TransformWriteBatch writes(nslots);
            auto flush_pending_tr = [&]() {
                if (pending_dirty_tr) {
                    writes.mark(pending_dirty_tr);
                    pending_dirty_tr = nullptr;
                }
            };
            bool using_dirty =
                sampled_writes != nullptr && dirty_slots != nullptr && skip_on && !cull_visual && !track_hold &&
                base_wd >= 1.0f && dirty_write_eps == write_eps && dirty_clean_domains != 0 &&
                (clean_domains & dirty_clean_domains) == dirty_clean_domains;
            const bool started_dirty = using_dirty;
            uint32_t dirty_pos = 0;
            size_t linear_pos = 0;
            auto bail_dirty_to_linear = [&](size_t last_si) {
                if (!using_dirty) return;
                ++g_dirty_slot_bails;
                // Count exact worker-skipped slots strictly before last_si so skip stats stay exact,
                // then scan remaining slots [last_si + 1, nslots) linearly under the updated clean_domains.
                // Kind::Human slots are included in dirty_slots (to sync out_stamp/sb.out), so only
                // Kind::Root is excluded from both total_active_before and visited_before.
                size_t total_active_before = 0;
                for (size_t k = 0; k < last_si; ++k) {
                    if (slot_data[k].kind != Kind::Root) ++total_active_before;
                }
                const size_t visited_before = dirty_pos > 0 ? size_t(dirty_pos - 1u) : 0u;
                if (total_active_before > visited_before) local_skipped += total_active_before - visited_before;
                using_dirty = false;
                linear_pos = last_si + 1;
            };
            for (;;) {
                size_t si;
                if (using_dirty) {
                    if (dirty_pos >= dirty_slot_count) break;
                    si = dirty_slots[dirty_pos++];
                } else {
                    if (linear_pos >= nslots) break;
                    si = linear_pos++;
                }
                Slot& s = slot_data[si];
                if (s.kind == Kind::Root) continue;
                bool animated;
                if (sampled_writes) {
                    const OutputSlotWrite& ow = sampled_writes[si];
                    animated = (ow.stamp == sampled_ws_stamp);
                    if (animated) {
                        s.out_stamp = out_stamp;
                        SlotBlend& sb = blend_data[si];
                        std::memcpy(sb.out, ow.out, sizeof sb.out);
                        if (__builtin_expect(s.discrete, 0)) {
                            sb.out_obj = ow.out_obj;
                            Object* pre = sampled_has_pptr ? ow.resolved_obj : nullptr;
                            sb.out_obj_ptr = pre;
                            sb.out_obj_flush_epoch = pre ? sampled_flush_epoch : 0;
                        } else {
                            sb.out_obj = 0;
                        }
                        if (track_hold) set_hold(s, sb, sb.out, sb.out_obj);
                    }
                } else {
                    animated = (s.out_stamp == out_stamp);
                }
                if (s.kind == Kind::Human && skip_human_slots) continue;
                if (cull_visual && s.culled_offscreen) {
                    s.wrote_valid = false;
                    s.last_write_was_def = false;
                    continue;
                }
                if (!animated && base_wd <= 0.0f) {
                    if (s.wrote_valid && s.write_domain < kAnimWriteDomainCount &&
                        !(clean_domains & uint16_t(1u << s.write_domain))) {
                        s.wrote_valid = false;
                        s.last_write_was_def = false;
                    }
                    continue;
                }
                const uint8_t dom = s.write_domain;
                const bool dom_clean = dom < kAnimWriteDomainCount && ((clean_domains & uint16_t(1u << dom)) != 0);

                // Per-slot fast path 1: unanimated WriteDefaults slot that already wrote s.def in a clean pass.
                // Skips touching SlotBlend and dereferencing Object* o.
                if (!animated && base_wd >= 1.0f && dom_clean && s.wrote_valid && s.last_write_was_def &&
                    (!track_hold || s.wrote_is_def)) {
                    local_skipped++;
                    continue;
                }

                float v_buf[4];
                const float* v = nullptr;
                int32_t obj = 0;
                bool proven_tr_changed = false;
                if (animated) {
                    SlotBlend& sb = blend_data[si];
                    v = sb.out;
                    obj = sb.out_obj;
                    // Per-slot fast path 2: animated slot whose sampled value equals our last written value
                    // (within write_eps for bone Transform TRS) and whose write domain is clean since our last write.
                    if (dom_clean && s.wrote_valid) {
                        const bool same = s.last_write_was_def
                                              ? slot_value_matches(s, s.def, s.def_obj, v, obj, write_eps)
                                              : slot_value_matches(s, sb.last_v, sb.last_obj, v, obj, write_eps);
                        if (same) {
                            if (track_hold) {
                                std::memcpy(sb.wrote, v, sizeof sb.wrote);
                                sb.wrote_obj = obj;
                                sb.has_wrote = true;
                                s.wrote_is_def = false;
                            }
                            local_skipped++;
                            continue;
                        }
                        // Clean write domain guarantees the Transform still holds our recorded last value on
                        // non-humanoid Animators without mid-pass script writes (humanoid apply_human() writes
                        // mapped joints after the slot loop without bumping the Transform write epoch).
                        proven_tr_changed = (s.kind <= Kind::Scale && !human && !write_ran_scripts);
                    }
                }

                Object* o = slot_target_fast(s, cur_cull_retire);
                if (!o) {
                    s.wrote_valid = false;
                    s.last_write_was_def = false;
                    continue;
                }
                const bool shared_tx = (s.kind <= Kind::Scale) && __builtin_expect(o->anim_shared, 0);
                if (shared_tx) {
                    saw_shared_transform = true;
                    s.wrote_valid = false;
                    s.last_write_was_def = false;
                    proven_tr_changed = false;
                    auto* tr = static_cast<Transform*>(o);
                    if (!allow_controller_transform_write(tr, s.kind, get_anim_depth(), tr == anim_root)) continue;
                }
                if (animated) {
                    if (track_hold) {
                        SlotBlend& sb = blend_data[si];
                        std::memcpy(sb.wrote, v, sizeof sb.wrote);
                        sb.wrote_obj = obj;
                        sb.has_wrote = true;
                        s.wrote_is_def = false;
                    }
                } else if (base_wd >= 1.0f) {
                    v = s.def;
                    obj = s.def_obj;
                    if (track_hold && !s.wrote_is_def) {
                        SlotBlend& sb = blend_data[si];
                        set_hold(s, sb, s.def, s.def_obj);
                        std::memcpy(sb.wrote, s.def, sizeof sb.wrote);
                        sb.wrote_obj = s.def_obj;
                        sb.has_wrote = true;
                        s.wrote_is_def = true;
                    }
                } else {
                    if (pending_dirty_tr && (s.kind > Kind::Scale || o != pending_dirty_tr)) flush_pending_tr();
                    SlotBlend& sb = blend_data[si];
                    if (s.kind > Kind::Scale) writes.barrier();
                    rest_value(s, sb, base_wd, v_buf, &obj, o, flush_epoch);
                    v = v_buf;
                    std::memcpy(sb.wrote, v, sizeof sb.wrote);
                    sb.wrote_obj = obj;
                    sb.has_wrote = true;
                    s.wrote_is_def = false;
                }
                const Kind kind = s.kind;
                // Hot inline path for Transform TRS slots (dominant in skeletal 3D animation):
                // avoids cross-TU write_slot() call, resolved_pre_obj(), and script-callback checks.
                // Adjacent P/R/S slots for the same bone (grouped at bind time) coalesce into a single
                // mark_transform_changed_from_animator() call per dirty bone per frame.
                if (kind <= Kind::Scale && o->class_id == ClassID::Transform) {
                    auto* tr = static_cast<Transform*>(o);
                    if (pending_dirty_tr && pending_dirty_tr != tr) flush_pending_tr();
                    if (proven_tr_changed) {
                        if (kind == Kind::Rotation) {
                            tr->local_rotation = {v[0], v[1], v[2], v[3]};
                            SlotBlend& sb = blend_data[si];
                            sb.last_v[0] = v[0];
                            sb.last_v[1] = v[1];
                            sb.last_v[2] = v[2];
                            sb.last_v[3] = v[3];
                        } else if (kind == Kind::Position) {
                            tr->local_position = {v[0], v[1], v[2]};
                            SlotBlend& sb = blend_data[si];
                            sb.last_v[0] = v[0];
                            sb.last_v[1] = v[1];
                            sb.last_v[2] = v[2];
                        } else {
                            tr->local_scale = {v[0], v[1], v[2]};
                            SlotBlend& sb = blend_data[si];
                            sb.last_v[0] = v[0];
                            sb.last_v[1] = v[1];
                            sb.last_v[2] = v[2];
                        }
                        pending_dirty_tr = tr;
                        local_written++;
                        s.last_write_was_def = false;
                        continue;
                    }
                    bool wrote_tr = false;
                    if (kind == Kind::Rotation) {
                        const float cur[4] = {tr->local_rotation.x, tr->local_rotation.y, tr->local_rotation.z,
                                              tr->local_rotation.w};
                        const bool same = skip_on ? quat_within(cur, v, write_eps)
                                                  : (cur[0] == v[0] && cur[1] == v[1] && cur[2] == v[2] && cur[3] == v[3]);
                        if (!same) {
                            tr->local_rotation = {v[0], v[1], v[2], v[3]};
                            pending_dirty_tr = tr;
                            wrote_tr = true;
                        }
                    } else if (kind == Kind::Position) {
                        const float cur[3] = {tr->local_position.x, tr->local_position.y, tr->local_position.z};
                        const bool same = skip_on ? vec3_within(cur, v, write_eps)
                                                  : (cur[0] == v[0] && cur[1] == v[1] && cur[2] == v[2]);
                        if (!same) {
                            tr->local_position = {v[0], v[1], v[2]};
                            pending_dirty_tr = tr;
                            wrote_tr = true;
                        }
                    } else {
                        const float cur[3] = {tr->local_scale.x, tr->local_scale.y, tr->local_scale.z};
                        const bool same = skip_on ? vec3_within(cur, v, write_eps)
                                                  : (cur[0] == v[0] && cur[1] == v[1] && cur[2] == v[2]);
                        if (!same) {
                            tr->local_scale = {v[0], v[1], v[2]};
                            pending_dirty_tr = tr;
                            wrote_tr = true;
                        }
                    }
                    if (!skip_on || wrote_tr) local_written++;
                    else local_skipped++;
                    if (!shared_tx && dom < kAnimWriteDomainCount) {
                        s.wrote_valid = true;
                        if (!animated && base_wd >= 1.0f && (wrote_tr || write_eps <= 0.0f)) {
                            s.last_write_was_def = true;
                        } else {
                            s.last_write_was_def = false;
                            SlotBlend& sb = blend_data[si];
                            // Record the actual Transform value (not the skipped eval) so sub-epsilon
                            // frames accumulate cleanly without drift until crossing write_eps.
                            if (kind == Kind::Rotation) {
                                sb.last_v[0] = tr->local_rotation.x;
                                sb.last_v[1] = tr->local_rotation.y;
                                sb.last_v[2] = tr->local_rotation.z;
                                sb.last_v[3] = tr->local_rotation.w;
                            } else if (kind == Kind::Position) {
                                sb.last_v[0] = tr->local_position.x;
                                sb.last_v[1] = tr->local_position.y;
                                sb.last_v[2] = tr->local_position.z;
                            } else {
                                sb.last_v[0] = tr->local_scale.x;
                                sb.last_v[1] = tr->local_scale.y;
                                sb.last_v[2] = tr->local_scale.z;
                            }
                        }
                    }
                    continue;
                }
                flush_pending_tr();
                writes.barrier();  // a non-TRS setter may observe the generation or run scripts
                local_written++;
                const Property* prop = s.prop;
                const int32_t target = s.target;
                Il2CppObject* pre_wrap = nullptr;
                if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) {
                    if (o == last_wrap_obj) {
                        pre_wrap = last_wrap;
                    } else {
                        pre_wrap = managed::bound_wrapper(o);
                        last_wrap_obj = o;
                        last_wrap = pre_wrap;
                    }
                }
                Object* pre_obj = (kind == Kind::Sprite || kind == Kind::MaterialRef || kind == Kind::ManagedObject)
                                      ? resolved_pre_obj(si, animated, obj)
                                      : nullptr;
                const bool changed = write_slot(s, o, v, obj, pre_wrap, true, pre_obj, animated);
                if (!shared_tx && dom < kAnimWriteDomainCount) {
                    s.wrote_valid = true;
                    if (!animated && base_wd >= 1.0f) {
                        s.last_write_was_def = true;
                    } else {
                        s.last_write_was_def = false;
                        SlotBlend& sb = blend_data[si];
                        if (kind == Kind::Sprite) {
                            sb.last_obj = obj;
                        } else {
                            sb.last_v[0] = v[0];
                            if (s.width > 1) {
                                sb.last_v[1] = v[1];
                                sb.last_v[2] = v[2];
                                if (s.width > 3) sb.last_v[3] = v[3];
                            }
                        }
                    }
                }
                // Non-pure registered getters/setters may invoke arbitrary callbacks even when the value compares equal.
                if (kind == Kind::Registered && (!prop || !prop->pure)) {
                    write_ran_scripts = true;
                    ran_scripts = true;
                    clean_domains = 0;
                    rt->written_valid = false;
                    if (!still_ours()) return true;
                    bail_dirty_to_linear(si);
                    flush_epoch = graveyard_flush_epoch();
                    cur_cull_retire = cull_retire_epoch();
                    last_wrap_obj = nullptr;
                    last_wrap = nullptr;
                }
                if (changed) {
                    if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) applied_scripts.push_back(target);
                    if (kind == Kind::MaterialRef) {
                        // Swapping a Renderer's material mid-evaluation invalidates earlier Kind::Material slots
                        // that observed the old material's defaults without creating an MPB override.
                        saw_material_ref_change = true;
                        clean_domains &= ~uint16_t(1u << uint8_t(AnimWriteDomain::Material));
                        rt->written_valid = false;
                        if (using_dirty && (clean_domains & dirty_clean_domains) != dirty_clean_domains)
                            bail_dirty_to_linear(si);
                    }
                    // Active, BehaviourEnabled, RendererEnabled (OnBecameInvisible), and non-pure Registered writes
                    // may invoke scripts that mutate scene properties or retire animation assets mid-pass.
                    if (slot_may_run_scripts(kind, prop) || kind == Kind::RendererEnabled) {
                        write_ran_scripts = true;
                        ran_scripts = true;
                        clean_domains = 0;
                        rt->written_valid = false;
                        if (!still_ours()) return true;
                        bail_dirty_to_linear(si);
                        flush_epoch = graveyard_flush_epoch();
                        cur_cull_retire = cull_retire_epoch();
                        last_wrap_obj = nullptr;
                        last_wrap = nullptr;
                    }
                }
            }
            flush_pending_tr();
            if (using_dirty) {
                local_skipped += worker_skipped_slots;
                ++g_dirty_slot_commits;
                rt->slots_out_synced = (worker_skipped_slots == 0);
            } else {
                rt->slots_out_synced = !started_dirty;
            }
            g_skip_stats.slot_skipped += local_skipped;
            g_skip_stats.slot_written += local_written;
            if (skip_on && !cull_visual && !write_ran_scripts && !saw_shared_transform && !saw_material_ref_change) {
                const uint64_t end_retire_ep = anim_retire_epoch();
                if (end_retire_ep == cur_retire_ep) {
                    uint16_t mask = rt->skippable_domain_mask;
                    while (mask) {
                        const unsigned bit = unsigned(__builtin_ctz(mask));
                        mask &= uint16_t(mask - 1u);
                        rt->written_epochs[bit] = anim_write_epoch(AnimWriteDomain(bit));
                    }
                    rt->written_retire_epoch = end_retire_ep;
                    rt->written_out_stamp = out_stamp;
                    rt->written_base_wd = base_wd;
                    rt->written_valid = true;
                } else {
                    rt->written_valid = false;
                }
            } else {
                rt->written_valid = false;
            }
        }
        // Scripts whose fields were animated hear OnDidApplyAnimationProperties (uGUI's Graphic redraws).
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
                    ran_scripts = true;
                    managed::invoke(m, w, nullptr, "OnDidApplyAnimationProperties");
                    if (!still_ours()) return true;
                }
            }
        }
    } else if (cull_visual) {
        rt->written_valid = false;
    }

    if (!cull_visual && human && human_rig(a) == human && human->has_pose) {
        const bool skip = skip_unchanged_enabled();
        if (!skip || human->dirty || human->write_epoch != anim_write_epoch(AnimWriteDomain::Transform) ||
            human->applied_avatar_sig != human_avatar_solve_sig(*human))
            apply_human(a, *human, skip ? anim_write_eps() : 0.f, sampled && !ran_scripts ? &sampled->joints : nullptr);
    }

    // OnAnimatorMove, or the motion applied to the Transform.
    if (rt->root_motion && a->game_object) {
        if (rt->has_on_animator_move) {
            auto& scripts = scratch.receivers;
            scripts.clear();
            for (Component* c : a->game_object->components)
                if (c && c->class_id == ClassID::MonoBehaviour) scripts.push_back(c->instance_id);
            for (int32_t sid : scripts) {
                Object* obj = find_object(sid);
                auto* mb = (obj && obj->class_id == ClassID::MonoBehaviour) ? static_cast<MonoBehaviour*>(obj) : nullptr;
                if (!mb || !mb->enabled || !mb->managed_class.load()) continue;
                const MethodInfo* m = cached_on_animator_move(mb->managed_class.load());
                Il2CppObject* w = m ? managed::bound_wrapper(mb) : nullptr;
                if (w) {
                    ran_scripts = true;
                    managed::invoke(m, w, nullptr, "OnAnimatorMove");
                    if (!still_ours()) return true;
                }
            }
        } else if (a->apply_root_motion) {
            if (Transform* t = a->game_object->transform()) {
                if (!t->anim_shared || allow_controller_transform_write(t, Kind::Position, get_anim_depth(), true)) {
                    // A controller with root translation still drives zero planar speed on
                    // idle frames. Allow roundoff in the local axis after motion extraction.
                    const float horizontal = std::max(std::fabs(root_delta.x + human_delta.x),
                                                      std::fabs(root_delta.z + human_delta.z));
                    const bool planar = rt->has_root_translation &&
                                        std::fabs(root_delta.y + human_delta.y) <= 32 * FLT_EPSILON * horizontal;
                    apply_root_translation(t, rt->delta_position, dt, planar);
                }
                const auto& dq = rt->delta_rotation;
                const bool has_rot = dq.x != 0 || dq.y != 0 || dq.z != 0;
                bool clear_pending_rot = false;
#ifdef RADICAL_PHYSICS3D
                if (!has_rot) {
                    if (auto* rb = root_motion_body(t, dt)) clear_pending_rot = rb->move_rotation.has_value();
                }
#endif
                if ((has_rot || clear_pending_rot) &&
                    (!t->anim_shared || allow_controller_transform_write(t, Kind::Rotation, get_anim_depth(), true))) {
                    apply_root_rotation(t, dq, dt);
                }
            }
        }
    }

    if (!cull_visual && human && human_rig(a) == human) {
        // Callbacks can replace the avatar, destroy bones or retire the Animator itself.
        for (size_t layer = 0; layer < nlayers; ++layer) {
            if (!rt->data->layers[layer].ik_pass || (layer && rt->layer_weights[layer] <= 0)) continue;
            begin_ik(a, *human);
            auto& receivers = scratch.receivers;
            receivers.clear();
            for (Component* c : a->game_object->components)
                if (c && c->class_id == ClassID::MonoBehaviour) receivers.push_back(c->instance_id);
            for (int32_t sid : receivers) {
                auto* mb = fast_object_cast<MonoBehaviour>(find_object(sid));
                if (!mb || !mb->enabled || mb->destroying) continue;
                auto* m = cached_on_animator_ik(mb->managed_class.load());
                Il2CppObject* w = m ? managed::bound_wrapper(mb) : nullptr;
                if (!w) continue;
                int32_t index = int32_t(layer);
                void* args[] = {&index};
                ran_scripts = true;
                const bool previous = human->in_ik;
                human->in_ik = true;
                managed::invoke(m, w, il2cpp::il2cpp_method_get_param_count(m) ? args : nullptr, "OnAnimatorIK");
                human->in_ik = previous;
                if (!still_ours() || human_rig(a) != human) return true;
            }
            solve_ik(*human);
        }
    }

    if (!ran_scripts && !cull_visual && events.empty() && dt * a->speed == 0 &&
        initial_params == rt->param_version && settled_pose(*a, *rt, human)) {
        rt->paused = {rt->param_version, anim_asset_retire_epoch(), clip_data_mutation_epoch(),
                      instance_id_change_epoch(), object_retire_epoch(), override_chain_version(a->controller),
                      managed_class_epoch(), human ? human_avatar_solve_sig(*human) : 0, true};
    }

    for (MachineRuntime& m : rt->machines) {
        m.cur.fresh = false;
        m.next.fresh = false;
        m.dropped.clear();
    }

    // Animation events, after the pose is written. Each receiver is looked up again: a handler may destroy the next.
    if (!events.empty()) {
        ran_scripts = true;
        dispatch_events(events);
    }
    return ran_scripts;
}

// Borrow only mappings that human_rig would reuse without validating or registering joints.
bool rig_ready(const Animator* a, uint64_t /*flush_epoch*/) {
    const auto* rig = a->human.get();
    if (!rig) {
        const auto* av = live_avatar(a);
        return !av || !av->data.is_human();
    }
    const auto* root = a->game_object->transform();
    // Every mapped bone is anim_bound (retiring any bone advances anim_retire_epoch), and live_avatar()
    // validates the Avatar pointer directly. Unrelated graveyard flushes leave the rig ready for workers.
    return rig->id_epoch == instance_id_change_epoch() &&
           rig->retire_epoch == anim_retire_epoch() && rig->avatar == live_avatar(a) &&
           rig->root_id == root->instance_id && rig->hierarchy == root->subtree_structure_version &&
           rig->names == compact_name_any_write_epoch();
}

enum class SkinVisibility { None, Hidden, Visible };

SkinVisibility offscreen_skin_visibility(const AnimatorRuntime& rt) {
    const auto& ids = rt.bind_cache_ref ? rt.bind_cache_ref->renderers : rt.renderers;
    SkinVisibility state = SkinVisibility::None;
    for (int32_t id : ids) {
        auto* skin = fast_object_cast<render::SkinnedMeshRenderer>(find_object(id));
        if (!skin || skin->destroying || !skin->enabled || skin->force_rendering_off ||
            !skin->update_when_offscreen || !skin->game_object || !skin->game_object->active_in_hierarchy())
            continue;
        // The first read starts visibility tracking. Its fallback for an
        // unstamped frame is not evidence that a camera saw this skin.
        if (render::renderer_is_visible(skin) && skin->seen_frame) return SkinVisibility::Visible;
        state = SkinVisibility::Hidden;
    }
    return state;
}

// A camera can move in LateUpdate and expose a previously culled rig.
// Keep the sampled channels until the first camera that draws its skin.
struct PendingHumanPose {
    int32_t id;
    std::weak_ptr<AnimatorRuntime> runtime;
    std::weak_ptr<HumanRig> rig;
    uint32_t stamp, out_stamp;
    float base_wd;
};
std::vector<PendingHumanPose> pending_human_poses;
int32_t pending_pose_frame = -1;

// Gather leaves a hit as a serial fallback. Recheck at the Animator's turn:
// earlier callbacks or Timeline writes may have invalidated the snapshot.
// Only the bounded set of write domains is inspected on a hit.
bool paused_pose_clean(Animator* a, AnimatorRuntime& rt, CullingCache* culling,
                       uint64_t flush_epoch, uint64_t asset_epoch) {
    const auto& p = rt.paused;
    if (!p.valid || !rt.bound || rt.revalidate || rt.prebound_only || rt.pending_timeline_release ||
        !rt.written_valid || !skip_unchanged_enabled() || rt.root_motion || rt.has_on_animator_move ||
        a->apply_root_motion || p.params != rt.param_version || p.assets != asset_epoch ||
        p.mutation != clip_data_mutation_epoch() || p.ids != instance_id_change_epoch() ||
        p.objects != object_retire_epoch() || p.classes != managed_class_epoch() ||
        rt.written_retire_epoch != anim_retire_epoch() || p.overrides != override_chain_version(a->controller) ||
        a->avatar_id != rt.bound_avatar_id) return false;
    const auto* root = a->game_object->transform();
    if (!root || root->instance_id != rt.bound_root_id || root->subtree_structure_version != rt.bound_root_version)
        return false;
    if (!a->controller->data && !compiled_plan_fast_valid(a->controller, rt.compiled_plan.get(),
                                                         rt.data.get(), asset_epoch, p.mutation)) return false;
    if (a->avatar_id && !rig_ready(a, flush_epoch)) return false;
    if (a->human) {
        const uint64_t sig = human_avatar_solve_sig(*a->human);
        if (a->human->dirty || a->human->write_epoch != anim_write_epoch(AnimWriteDomain::Transform) ||
            p.avatar_sig != sig || (a->human->has_pose && a->human->applied_avatar_sig != sig))
            return false;
    } else if (p.avatar_sig != 0) {
        return false;
    }
    for (uint16_t mask = rt.skippable_domain_mask; mask; mask &= uint16_t(mask - 1u)) {
        const unsigned bit = unsigned(__builtin_ctz(mask));
        if (anim_write_epoch(AnimWriteDomain(bit)) != rt.written_epochs[bit]) return false;
    }
    return !a->culling_mode || animator_visible(rt, culling, flush_epoch);
}

// One step of one Animator: the state machines, then the scene. `dt` is already the Animator's own time step.
// Returns true if any managed script or registered property setter may have executed (so callers invalidate caches).
//
// Lifetime: scripts run from here (OnEnable and OnDisable through the writes, OnDidApplyAnimationProperties,
// OnAnimatorMove, events) may destroy the Animator, replace its controller or runtime, or call into it again.
// `hold` keeps the runtime alive for the whole step, slots are walked by index, and after every managed call the
// step goes on only while the Animator is alive (find_object: a destroyed one is retired, its memory kept until the
// frame's flush, core/object.h) and still has this runtime. A nested Update() of the same runtime is ignored.
bool evaluate(Animator* a, float dt, float time_scale, bool unscaled, CullingCache* culling = nullptr,
              bool runtime_validated = false, uint64_t flush_epoch = 0, uint64_t asset_epoch = 0,
              FrameArena* frame = nullptr, FrameJob* job = nullptr, const FrameJob* cull_hint = nullptr) {
    if (flush_epoch == 0) flush_epoch = graveyard_flush_epoch();
    if (asset_epoch == 0) asset_epoch = anim_asset_retire_epoch();
    if (!runtime_validated && !runtime_fast(a, asset_epoch, job != nullptr)) return false;
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (!rt || rt->evaluating) return false;
    const float step = dt * a->speed;
    if (step == 0 && paused_pose_clean(a, *rt, culling, flush_epoch, asset_epoch)) {
        if (!job) {
            ++g_skip_stats.paused_animators;
            ++g_skip_stats.whole_skipped_animators;
            g_skip_stats.whole_skipped_slots += rt->slots.size();
        }
        return false;
    }
    if (!job) rt->paused.valid = false;
    // Revalidation, releasing curve control and mapping bones all change state
    // visible to earlier callbacks. Leave them to this Animator's serial turn.
    if (job && (!rt->bound || rt->revalidate || (a->avatar_id && !rig_ready(a, flush_epoch)))) return false;

    auto record_cull_hint_epochs = [&](FrameJob& j, bool all_quiet) {
        j.runtime = hold;
        j.controller = a->controller;
        j.rig = a->human.get();
        j.avatar = a->avatar_id;
        j.state_ver = rt->state_version;
        j.culling_mode = a->culling_mode;
        j.cull_hint_all_quiet = all_quiet;
        j.cull_hint_frustum_epoch = culling ? culling->frustum_epoch : 0;
        j.cull_hint_qtgen = quiet_transform_generation();
        j.cull_hint_tgen = transform_change_generation();
        j.cull_hint_ui_tgen = ui_transform_change_generation();
        j.cull_hint_retire = cull_retire_epoch();
        j.cull_hint_flush = flush_epoch;
        j.cull_hint_id_epoch = instance_id_change_epoch();
        j.cull_hint_cam_gen = class_generation(ClassID::Camera);
        j.cull_hint_mc_epoch = mesh_cull_epoch();
        j.cull_hint_mf_cgen = class_generation(ClassID::MeshFilter);
        j.cull_hint_sb_epoch = render::detail::g_sprite_bounds_epoch.load(std::memory_order_relaxed);
        j.cull_hint_canvas_gen = canvas_drive_generation();
        j.cull_hint_active_ep = anim_write_epoch(AnimWriteDomain::Active);
        j.cull_hint_sprite_ep = anim_write_epoch(AnimWriteDomain::Sprite);
        j.cull_hint_rprop_ep = anim_write_epoch(AnimWriteDomain::RenderProp);
        j.cull_hint_ffield_ep = anim_write_epoch(AnimWriteDomain::FloatField);
    };

    // Fast path for non-override, already-bound CullCompletely Animators: avoid EvaluatingScope,
    // parameter_plan, and ensure_bound overhead when off-screen, and record cull_completely_hint
    // during gather_frame() so update_mode() does not re-run animator_visible() on the same frame.
    bool already_visible = false;
    if (a->culling_mode == 2 && rt->bound && !rt->revalidate && !rt->pending_timeline_release &&
        !(rt->compiled_plan && (rt->compiled_plan->is_override || a->controller != rt->compiled_plan->owner))) {
        bool all_quiet = false;
        if (!animator_visible(*rt, culling, flush_epoch, job ? &all_quiet : nullptr)) {
            if (job) {
                record_cull_hint_epochs(*job, all_quiet);
                job->cull_completely_hint = true;
            } else {
                ++rt->state_version;
                rt->prebound_only = false;
                if (a->avatar_id) {
                    if (HumanRig* human = human_rig(a)) human->begin_pose();
                }
                rt->delta_rotation = {0, 0, 0, 1};
            }
            return false;
        }
        already_visible = true;
    }

    if (rt->compiled_plan && (rt->compiled_plan->is_override || a->controller != rt->compiled_plan->owner)) {
        const auto* plan = parameter_plan(a, *rt, !job);
        if (job && !plan) return false;
    }
    EvaluatingScope scope(rt);
    bool ran_scripts = false;
    const uint64_t initial_params = rt->param_version;
    if (!job) {
        ++rt->state_version;
        ensure_bound(a, *rt, scope.scratch->previous_slots, flush_epoch, asset_epoch);
        rt->prebound_only = false;
    }
    HumanRig* human = a->avatar_id ? (job ? a->human.get() : human_rig(a)) : nullptr;
    const auto keep_rig = a->human;  // A callback may replace the Avatar mid-evaluation.
    if (!job) {
        if (human) human->begin_pose();
        rt->delta_rotation = {0, 0, 0, 1};
    }

    bool cull_visual = false, defer_human = false, cull_all_quiet = false;
    if (cull_hint && cull_hint->cull_visual_hint) {
        cull_visual = true;
        defer_human = cull_hint->defer_human_hint;
    } else if (!already_visible && a->culling_mode != 0 &&
               !animator_visible(*rt, culling, flush_epoch, job ? &cull_all_quiet : nullptr)) {
        if (a->culling_mode == 2) return false;  // CullCompletely: nothing moves
        const auto skin = human ? offscreen_skin_visibility(*rt) : SkinVisibility::None;
        cull_visual = skin != SkinVisibility::Visible;
        defer_human = skin == SkinVisibility::Hidden;
    }

    const size_t nlayers = rt->data->layers.size();
    const auto upper_layer_active = [&] {
        for (size_t l = 1; l < nlayers; ++l)
            if (rt->layer_weights[l] > 0.0f) return true;
        return false;
    };

    if (job) {
        // Offscreen state and live holds depend on earlier scene writes. Leave those
        // jobs untouched for the normal serial turn in the commit loop.
        if (cull_visual) {
            record_cull_hint_epochs(*job, cull_all_quiet);
            job->cull_visual_hint = true;
            job->defer_human_hint = defer_human;
            return false;
        }
        if (rt->data->needs_hold_tracking && upper_layer_active()) return false;
        job->runtime = hold;
        job->controller = a->controller;
        job->rig = human;
        job->avatar = a->avatar_id;
        job->avatar_sig = human ? human_avatar_solve_sig(*human) : 0;
        job->flush = flush_epoch;
        job->retire = anim_retire_epoch();
        job->assets = asset_epoch;
        job->mutation = clip_data_mutation_epoch();
        job->params = rt->param_version;
        job->overrides = override_chain_version(a->controller);
        job->names = compact_name_any_write_epoch();
        job->ids = instance_id_change_epoch();
        job->state_ver = rt->state_version;
        job->canvas_gen = canvas_drive_generation();
        job->tgen = transform_change_generation();
        job->ui_tgen = ui_transform_change_generation();
        job->speed = a->speed;
        job->dt = dt;
        job->time_scale = time_scale;
        job->culling_mode = a->culling_mode;
        job->update_mode = a->update_mode;
        job->apply_root_motion = a->apply_root_motion;
        job->fire_events = a->fire_events;
        job->binding = rt->stamp;
        job->cached_stamp = 0;
        job->hierarchy = a->game_object->transform()->subtree_structure_version;
        job->first_layer = frame->all_layers.size();
        job->first_clip = frame->all_contribs.size();
        copy_machines_reuse(job->machines, rt->machines);
        {
            const size_t prev_bcap = job->bools.capacity();
            job->bools.assign(rt->bval.begin(), rt->bval.end());
            if (job->bools.capacity() != prev_bcap) ++g_frame_arena_reallocs;
        }
        job->stepped_params = rt->param_version;
        job->pptr_kind = AnimatorRuntime::kSinglePptrNone;
        job->root_delta = job->human_delta = {};
        job->root_rot = {0, 0, 0, 1};
    }
    const int32_t owner = a->instance_id;
    std::vector<uint8_t>& stepped = scope.scratch->stepped;
    stepped.assign(rt->machines.size(), 0);
    bool speculative_abort = false;
    for (size_t l = 0; l < nlayers; l++) {
        const uint32_t m = rt->data->layers[l].state_machine;
        if (m >= stepped.size() || stepped[m]) continue;
        stepped[m] = 1;
        step_machine(a, *rt, int32_t(l), step, ran_scripts, asset_epoch, &scope.scratch->leaves,
                     job ? &speculative_abort : nullptr);
        if (speculative_abort) {
            // Submachine entry has a StateMachineBehaviour binding: roll back and run serially.
            rt->fired_triggers.clear();
            job->swap_state(*rt);
            return false;
        }
        if (ran_scripts) {
            if (find_object(owner) != a || a->runtime.get() != rt) {
                rt->fired_triggers.clear();
                return true;
            }
            flush_epoch = graveyard_flush_epoch();
            asset_epoch = anim_asset_retire_epoch();
        }
    }
    // Entry callbacks can change the layer weights before this frame is sampled.
    const bool has_active_upper_layer = upper_layer_active();
    // Every layer has seen this step's triggers: those a transition took are reset now.
    flush_triggers(*rt);

    // CullUpdateTransforms fast path: when off-screen with no non-culled slots (parameters,
    // Active/Enabled, Collider2D, scripts, etc.), no effective root motion (no bound Kind::Root
    // slots and no OnAnimatorMove while the bound plan covers all controller clips), and no
    // hold-tracking (all layer-0 states WriteDefaults), skip curve sampling and layer blending
    // while still collecting and dispatching AnimationEvents.
    const bool plan_covers_clips = compiled_plan_fast_valid(
        a->controller, rt->compiled_plan.get(), rt->data.get(), asset_epoch, clip_data_mutation_epoch());
    const bool needs_root_motion =
        rt->root_motion && (rt->has_root_slots || rt->has_on_animator_move || !plan_covers_clips);
    if (cull_visual && !defer_human && !rt->has_unculled_slots && !needs_root_motion && !rt->data->needs_hold_tracking) {
        std::vector<PendingEvent>& events = scope.scratch->events;
        events.clear();
        if (a->fire_events) {
            LayerMotions& motions = scope.scratch->motions;
            for (size_t l = 0; l < nlayers; l++) {
                float lw = rt->layer_weights[l];
                if (l > 0 && lw <= 0.0f) continue;
                gather(a, *rt, int32_t(l), motions, scope.scratch->leaves, lw, asset_epoch);
                for (const Contribution& c : motions.list) collect_events(a, c, events);
            }
        }
        invalidate_single_cache(*rt);
        rt->multi_pose.valid = false;
        rt->written_valid = false;
        rt->delta_position = {0, 0, 0};
        rt->velocity = {0, 0, 0};
        for (MachineRuntime& m : rt->machines) {
            m.cur.fresh = false;
            m.next.fresh = false;
            m.dropped.clear();
        }
        if (!events.empty()) {
            ran_scripts = true;
            dispatch_events(events);
        }
        return ran_scripts;
    }

    // Motions of every layer, blended into the slots.
    // Stamps mark which pass last touched a slot: one for the frame's result, one per layer pass, never reused.
    const bool track_hold = rt->data->needs_hold_tracking;
    uint32_t out_stamp = 0;
    LayerMotions& motions = scope.scratch->motions;
    std::vector<PendingEvent>& events = job ? job->events : scope.scratch->events;
    events.clear();
    Vector3 root_delta{0, 0, 0}, human_delta{};
    float base_wd = 1;  // the base layer's write-defaults weight

    // Fast path: layer-0-only composing (nlayers == 1 or upper layers at weight <= 0), non-transitioning,
    // single-leaf state without root motion. Bypasses gather()/LayerMotions and skips ClipData::sample() +
    // binding loop when (clip, t, wd) matches the previous evaluation.
    bool used_single_fast_path = false;
    bool same_pose = false;
    // A masked base layer needs the same per-binding selection as upper layers.
    auto masked = [human](const Layer& layer) {
        return layer.skeleton_mask || (human && (layer.body_mask[0] != ~0u || layer.body_mask[1] != ~0u ||
                                                (layer.body_mask[2] & 0x7ffffu) != 0x7ffffu));
    };
    const bool single_unmasked = nlayers >= 1 && !has_active_upper_layer && !masked(rt->data->layers[0]);
    if (single_unmasked && !needs_root_motion) {
        const StateMachine* sm = machine_of(*rt, 0);
        const MachineRuntime* mr = machine_rt(*rt, 0);
        if (sm && mr && !mr->in_transition) {
            const State* cur_st = state_at(*sm, mr->cur.state);
            const uint32_t motion_set = rt->data->layers[0].motion_set;
            const BlendTree* tree = cur_st ? cur_st->tree(motion_set) : nullptr;
            if (!tree || tree->nodes.empty() || tree->nodes[0].children.empty()) {
                AnimationClip* pre_clip = nullptr;
                const ClipData* pre_clip_d = nullptr;
                bool dup_slots = false;
                if (tree && !tree->nodes.empty()) {
                    pre_clip = resolve_clip_fast(a->controller, rt, tree->nodes[0].clip_index, asset_epoch);
                    pre_clip_d = pre_clip ? pre_clip->ensure_bindings().get() : nullptr;
                    if (pre_clip_d && !pre_clip_d->bindings.empty()) {
                        if (!pre_clip_d->meta_ready) pre_clip_d->ensure_meta();
                        dup_slots = pre_clip_d->has_duplicate_slot_keys;
                    }
                }
                if (!dup_slots) {
                used_single_fast_path = true;
                base_wd = (cur_st ? cur_st->write_defaults : true) ? 1.0f : 0.0f;
                if (a->fire_events && !mr->dropped.empty()) {
                    for (const Playing& dp : mr->dropped) {
                        const State* dst = state_at(*sm, dp.state);
                        const BlendTree* dtree = dst ? dst->tree(motion_set) : nullptr;
                        if (!dtree || dtree->nodes.empty()) continue;
                        const float doff = state_cycle_offset(*rt, *dst);
                        const float ddir = state_clip_dir(*dst);
                        if (dtree->nodes[0].children.empty()) {
                            const BlendNode& dl = dtree->nodes[0];
                            AnimationClip* dc =
                                resolve_clip_fast(a->controller, rt, dl.clip_index, asset_epoch);
                            if (dc) {
                                const auto& dcd = dc->ensure_bindings();
                                if (dcd && !dcd->events.empty()) {
                                    const Contribution dcon{dc, dcd.get(), 0.0f, ddir * dp.prev, ddir * dp.time,
                                                            dp.fresh, dc->loop_time, dc->length,
                                                            doff + dl.cycle_offset, 2, true};
                                    collect_events(a, dcon, events);
                                }
                            }
                        } else {
                            scope.scratch->leaves.clear();
                            collect_leaves(*rt, *dtree, 0, 1.0f, 0, scope.scratch->leaves);
                            for (const Leaf& dl : scope.scratch->leaves) {
                                AnimationClip* dc =
                                    resolve_clip_fast(a->controller, rt, dl.clip_index, asset_epoch);
                                if (dc && dl.weight > 0.0f) {
                                    const auto& dcd = dc->ensure_bindings();
                                    if (dcd && !dcd->events.empty()) {
                                        const Contribution dcon{dc, dcd.get(), 0.0f, dl.sample_time(ddir * dp.prev),
                                                                dl.sample_time(ddir * dp.time), dp.fresh, dc->loop_time,
                                                                dc->length, doff + dl.cycle_offset, 2, true};
                                        collect_events(a, dcon, events);
                                    }
                                }
                            }
                        }
                    }
                }
                AnimationClip* clip = nullptr;
                uint32_t clip_index = 0xffffffffu;
                float leaf_cycle_offset = 0.0f;
                if (tree && !tree->nodes.empty()) {
                    const BlendNode& leaf = tree->nodes[0];
                    clip_index = leaf.clip_index;
                    leaf_cycle_offset = leaf.cycle_offset;
                    clip = resolve_clip_fast(a->controller, rt, clip_index, asset_epoch);
                }
                const ClipData* clip_d = clip ? clip->ensure_bindings().get() : nullptr;
                if (clip && clip_d && !clip_d->bindings.empty()) {
                    const ClipData& d = *clip_d;
                    const float offset = state_cycle_offset(*rt, *cur_st);
                    const float dir = state_clip_dir(*cur_st);
                    const float prev_nt = dir * mr->cur.prev;
                    const float nt = dir * mr->cur.time;
                    const float total_offset = offset + leaf_cycle_offset;
                    if (a->fire_events && !d.events.empty()) {
                        const Contribution con{clip, &d, 1.0f, prev_nt, nt, mr->cur.fresh, clip->loop_time,
                                               clip->length, total_offset, 0, false};
                        collect_events(a, con, events);
                    }
                    const float t = clip->loop_time ? frac(nt + total_offset) * clip->length
                                                    : std::clamp(nt + total_offset, 0.0f, 1.0f) * clip->length;
                    bool cache_hit = false;
                    if (can_reuse_cached_slots(*rt, cull_visual) &&
                        rt->last_single_clip == clip && rt->last_single_data == &d &&
                        rt->last_single_data_version == clip->data_version &&
                        (rt->last_single_t == t || rt->last_single_time_invariant) &&
                        rt->last_single_wd == base_wd && rt->last_single_out_stamp == rt->stamp) {
                        if (rt->last_single_pptr_kind == AnimatorRuntime::kSinglePptrNone) {
                            cache_hit = true;
                        } else if (rt->last_single_pptr_kind == AnimatorRuntime::kSinglePptrSprite) {
                            cache_hit = (rt->last_single_pptr_epoch == sprite_retire_epoch());
                        } else {
                            cache_hit = (rt->last_single_pptr_epoch == object_retire_epoch());
                        }
                    }
                    if (cache_hit) {
                        out_stamp = rt->last_single_out_stamp;
                        same_pose = true;
                    } else if (job) {
                        job->single_t = t;
                        const Contribution c{clip, &d, 1, prev_nt, nt, mr->cur.fresh, clip->loop_time,
                                             clip->length, total_offset, 0, false, clip_index};
                        prepare_clip(*frame, rt, c, nullptr);
                    } else {
                        clip->ensure_curves();
                        out_stamp = ++rt->stamp;
                        const Contribution c{clip, &d, 1, prev_nt, nt, mr->cur.fresh, clip->loop_time,
                                             clip->length, total_offset, 0, false, clip_index};
                        PoseSampler<false> sampler{a, rt, *scope.scratch, flush_epoch, nullptr, nullptr, nullptr,
                                                   out_stamp, track_hold};
                        uint8_t pptr_kind = AnimatorRuntime::kSinglePptrNone;
                        bool time_invariant;
                        sampler.single(c, t, pptr_kind, time_invariant);
                        cache_single(rt, clip, d, t, base_wd, out_stamp, pptr_kind, time_invariant);
                    }
                } else {
                    if (clip && clip_d && a->fire_events && !clip_d->events.empty()) {
                        const float offset = state_cycle_offset(*rt, *cur_st);
                        const float dir = state_clip_dir(*cur_st);
                        const Contribution con{clip, clip_d, 1.0f, dir * mr->cur.prev, dir * mr->cur.time,
                                               mr->cur.fresh, clip->loop_time, clip->length, offset + leaf_cycle_offset,
                                               0, false};
                        collect_events(a, con, events);
                    }
                    if (!job) {
                        out_stamp = ++rt->stamp;
                        invalidate_single_cache(*rt);
                    }
                }
                }
            }
        }
    }

    // Inline zero-overhead multi-layer stationary pose check: hits on dt == 0 / frozen poses
    // in O(nlayers) without pre-gathering layers or touching any global hash map on moving frames.
    uint8_t multi_pptr_kind = AnimatorRuntime::kSinglePptrNone;
    bool skip_multi_eval = false;
    const RuntimeAnimatorController* const ctrl_ptr = a->controller;
    const uint64_t cur_ov_ver = override_chain_version(ctrl_ptr);

    if (!used_single_fast_path) {
        auto& mp = rt->multi_pose;
        const bool allow_multi_snap_hit =
            can_reuse_cached_slots(*rt, cull_visual) && !(track_hold && has_active_upper_layer && mp.base_wd < 1.0f);
        if (allow_multi_snap_hit && mp.valid && mp.end_stamp == rt->stamp && mp.out_stamp != 0 &&
            mp.param_version == rt->param_version && mp.asset_epoch == asset_epoch &&
            mp.controller == ctrl_ptr && mp.base_controller == (ctrl_ptr ? ctrl_ptr->base_controller : nullptr) &&
            mp.override_version == cur_ov_ver && mp.plan == rt->compiled_plan.get() &&
            mp.machines.size() == rt->machines.size() && mp.layer_weights.size() == nlayers) {
            bool hit = true;
            if (mp.pptr_kind == AnimatorRuntime::kSinglePptrSprite) {
                hit = (mp.pptr_epoch == sprite_retire_epoch());
            } else if (mp.pptr_kind == AnimatorRuntime::kSinglePptrAny) {
                hit = (mp.pptr_epoch == object_retire_epoch());
            }
            if (hit) {
                for (size_t mi = 0, nm = rt->machines.size(); mi < nm; ++mi) {
                    const MachineRuntime& m = rt->machines[mi];
                    const auto& ms = mp.machines[mi];
                    if (m.cur.time != ms.cur_time || m.cur.time != m.cur.prev || m.cur.state != ms.cur_state ||
                        m.cur.fresh || !m.dropped.empty() || m.in_transition != ms.in_transition ||
                        (m.in_transition &&
                         (m.next.state != ms.next_state || m.next.time != ms.next_time ||
                          m.next.time != m.next.prev || m.next.fresh || m.progress != ms.progress))) {
                        hit = false;
                        break;
                    }
                }
            }
            if (hit) {
                for (size_t l = 1; l < nlayers; ++l) {
                    if (rt->layer_weights[l] != mp.layer_weights[l]) {
                        hit = false;
                        break;
                    }
                }
            }
            if (hit) {
                out_stamp = mp.out_stamp;
                base_wd = mp.base_wd;
                same_pose = true;
                skip_multi_eval = true;
            }
        }
        if (!job && !skip_multi_eval) {
            out_stamp = ++rt->stamp;
            invalidate_single_cache(*rt);
        }
    }

    for (size_t l = 0; !used_single_fast_path && !skip_multi_eval && l < nlayers; l++) {
        float lw = rt->layer_weights[l];
        const bool composes = l == 0 || lw > 0.0f;  // a layer at weight 0 changes nothing
        if (!composes) continue;
        gather(a, *rt, int32_t(l), motions, scope.scratch->leaves, lw, asset_epoch);
        if (l == 0) base_wd = motions.wd_weight;
        if (l > 0 && lw <= 0.0f) {
            if (a->fire_events) {
                for (const Contribution& c : motions.list) collect_events(a, c, events);
            }
            continue;
        }
        if (a->fire_events) {
            for (const Contribution& c : motions.list) collect_events(a, c, events);
        }
        const bool has_mask = masked(rt->data->layers[l]);
        if (job) {
            const size_t first = frame->all_contribs.size();
            for (const auto& c : motions.list)
                prepare_clip(*frame, rt, c, has_mask ? &rt->data->layers[l] : nullptr);
            if (first != frame->all_contribs.size())
                frame->all_layers.push_back({motions, l, first, frame->all_contribs.size(), lw});
        } else {
            PoseSampler<false> sampler{a, rt, *scope.scratch, flush_epoch, nullptr, nullptr, nullptr, out_stamp, track_hold};
            sampler.layer(motions, l, lw, base_wd, has_mask, human, root_delta, human_delta,
                          rt->delta_rotation, multi_pptr_kind);
        }
    }

    if (job) {
        job->swap_state(*rt);
        job->single = used_single_fast_path;
        job->base_wd = base_wd;
        job->end_layer = frame->all_layers.size();
        if (same_pose) {
            job->cached_stamp = out_stamp;
            job->sync_fallback = false;
            return false;
        }
        if (frame->all_contribs.size() == job->first_clip ||
            (has_active_upper_layer && base_wd < 1) || (human && base_wd > 0 && base_wd < 1)) return false;
        job->sync_fallback = false;
        prepare_buffers(*frame, *job, *rt);
        return false;
    }
    if (!used_single_fast_path && !skip_multi_eval)
        cache_multi(rt, ctrl_ptr, cur_ov_ver, asset_epoch, base_wd, out_stamp, multi_pptr_kind, has_active_upper_layer);
    if (defer_human) {
        if (pending_pose_frame != player::state.frame_count) {
            pending_human_poses.clear();
            pending_pose_frame = player::state.frame_count;
        }
        pending_human_poses.push_back({a->instance_id, hold, keep_rig, rt->stamp, out_stamp, base_wd});
    }
    return commit_pose(a, rt, *scope.scratch, dt, time_scale, unscaled, flush_epoch, cull_visual, human,
                       root_delta, human_delta, out_stamp, base_wd, same_pose, events, initial_params) || ran_scripts;
}

// ---- animation events: SendMessage to the GameObject's scripts ----

enum class ParamKind : uint8_t { None, Float, Int, String, Object, Event, Unsupported };

struct Receiver {
    const MethodInfo* method = nullptr;
    ParamKind kind = ParamKind::None;
};

ParamKind param_kind(const MethodInfo* m) {
    if (il2cpp::il2cpp_method_get_param_count(m) == 0) return ParamKind::None;
    const Il2CppType* t = il2cpp::il2cpp_method_get_param(m, 0);
    switch (il2cpp::il2cpp_type_get_type(t)) {
        case IL2CPP_TYPE_R4: return ParamKind::Float;
        case IL2CPP_TYPE_I4: return ParamKind::Int;
        case IL2CPP_TYPE_STRING: return ParamKind::String;
        case IL2CPP_TYPE_VALUETYPE: {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(t);
            return k && il2cpp::il2cpp_class_is_enum(k) ? ParamKind::Int : ParamKind::Unsupported;
        }
        case IL2CPP_TYPE_CLASS:
        case IL2CPP_TYPE_OBJECT: {
            Il2CppClass* k = il2cpp::il2cpp_class_from_type(t);
            if (!k) return ParamKind::Unsupported;
            if (std::strcmp(il2cpp::il2cpp_class_get_name(k), "AnimationEvent") == 0) return ParamKind::Event;
            return ParamKind::Object;
        }
        default: return ParamKind::Unsupported;
    }
}

const Receiver& receiver_of(Il2CppClass* klass, const std::string& name) {
    static std::unordered_map<Il2CppClass*, std::unordered_map<std::string, Receiver>> cache;
    auto& per = cache[klass];
    auto it = per.find(name);
    if (it != per.end()) return it->second;
    Receiver r;
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour && !r.method;
         k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (!il2cpp::il2cpp_method_is_instance(m) || il2cpp::il2cpp_method_get_param_count(m) > 1 ||
                name != il2cpp::il2cpp_method_get_name(m) || managed::takes_byref(m))
                continue;
            const ParamKind pk = param_kind(m);
            if (pk == ParamKind::Unsupported) continue;
            r.method = m;
            r.kind = pk;
            break;
        }
    }
    return per.emplace(name, r).first->second;
}

Object* resolve_event_object(const ClipData& d, const Event& e) {
    if (e.object_instance_id != 0) {
        Object* o = find_object(e.object_instance_id);
        return (o && !o->destroying) ? o : nullptr;
    }
    return d.resolve(e.object_file_id, e.object_path_id);
}

Il2CppObject* make_event_object(const ClipData& d, const Event& e, const AnimationClip* clip, int32_t legacy_id,
                                const std::string& legacy_state_name) {
    Il2CppClass* k = managed::find_class("UnityEngine", "AnimationEvent");
    if (!k) return nullptr;
    Il2CppObject* o = il2cpp::il2cpp_object_new(k);
    if (!o) return nullptr;
    if (const MethodInfo* ctor = il2cpp::il2cpp_class_get_method_from_name(k, ".ctor", 0))
        managed::invoke(ctor, o, nullptr, "AnimationEvent..ctor");
    auto set = [&](const char* field, const void* value, bool ref) {
        FieldInfo* f = il2cpp::il2cpp_class_get_field_from_name(k, field);
        if (!f) return;
        uint8_t* p = reinterpret_cast<uint8_t*>(o) + il2cpp::il2cpp_field_get_offset(f);
        if (ref) managed::store_ref(o, p, static_cast<Il2CppObject*>(const_cast<void*>(value)));
        else std::memcpy(p, value, 4);
    };
    set("m_Time", &e.time, false);
    set("m_FunctionName", il2cpp::il2cpp_string_new(e.function.c_str()), true);
    set("m_StringParameter", il2cpp::il2cpp_string_new(e.string_param.c_str()), true);
    Object* obj = resolve_event_object(d, e);
    set("m_ObjectReferenceParameter", obj ? managed::wrapper_of(obj) : nullptr, true);
    set("m_FloatParameter", &e.float_param, false);
    set("m_IntParameter", &e.int_param, false);
    set("m_MessageOptions", &e.message_options, false);
    const int32_t source = legacy_id ? 1 : 2;  // AnimationEventSource.Legacy / Animator
    if (legacy_id) {
        if (auto* a = fast_object_cast<Animation>(find_object(legacy_id))) {
            AnimationState* sender = !legacy_state_name.empty() ? a->state(legacy_state_name) : nullptr;
            if (!sender && clip) {
                for (const auto& state : a->states)
                    if (state->clip_id == clip->instance_id) { sender = state.get(); break; }
            }
            if (sender) set("m_StateSender", sender->wrapper(), true);
        }
    }
    set("m_Source", &source, false);
    return o;
}

void send_event(GameObject* go, const ClipData& d, const Event& e, const AnimationClip* clip, int32_t legacy_id,
                const std::string& legacy_state_name) {
    if (e.function.empty()) return;
    std::vector<int32_t> scripts;
    for (Component* c : go->components)
        if (c && c->class_id == ClassID::MonoBehaviour) scripts.push_back(c->instance_id);
    bool received = false;
    for (int32_t sid : scripts) {
        auto* mb = fast_object_cast<MonoBehaviour>(find_object(sid));
        if (!mb || mb->destroying || !mb->managed_class.load()) continue;
        const Receiver& r = receiver_of(mb->managed_class.load(), e.function);
        if (!r.method) continue;
        Il2CppObject* w = managed::bound_wrapper(mb);
        if (!w) continue;
        received = true;
        float f = e.float_param;
        int32_t i = e.int_param;
        void* args[1] = {nullptr};
        switch (r.kind) {
            case ParamKind::None: break;
            case ParamKind::Float: args[0] = &f; break;
            case ParamKind::Int: args[0] = &i; break;
            case ParamKind::String: args[0] = il2cpp::il2cpp_string_new(e.string_param.c_str()); break;
            case ParamKind::Object: {
                Object* o = resolve_event_object(d, e);
                args[0] = o ? managed::wrapper_of(o) : nullptr;
                break;
            }
            case ParamKind::Event: args[0] = make_event_object(d, e, clip, legacy_id, legacy_state_name); break;
            case ParamKind::Unsupported: continue;
        }
        // A receiver that returns IEnumerator runs as a coroutine (Unity starts it), not as a bare call.
        player::invoke_message(mb, w, r.method, r.kind == ParamKind::None ? nullptr : args, "AnimationEvent");
    }
    if (!received && e.message_options == 0) {
        RWARN_ONCE_KEY("anim", e.function.c_str(), "'%s' AnimationEvent '%s' on clip %s has no receiver",
                       go->name.c_str(), e.function.c_str(), clip ? clip->name.c_str() : "?");
    }
}

// An Animator that stopped running since the last frame loses its state unless keepAnimatorStateOnDisable is set
// (Unity drops its playables in OnDisable), and writes its defaults first when writeDefaultValuesOnDisable is.
void note_inactive(Animator* a) {
    AnimatorRuntime* raw = a->runtime.get();
    if (!raw || !raw->was_active) return;
    raw->was_active = false;
    if (a->write_defaults_on_disable) {
        std::shared_ptr<AnimatorRuntime> hold = a->runtime;
        AnimatorRuntime* rt = hold.get();
        const int32_t id = a->instance_id;
        // Unity writes defaults directly on disable even when an ancestor Timeline or Controller claimed the
        // Transform on the same pass (verified in Unity 6000.3.23f1); the ancestor's write takes over next frame.
        write_defaults(a);
        // The writes may run OnEnable/OnDisable, which may destroy the Animator or give it another controller (and
        // runtime): then this one is no longer the Animator's to drop or keep.
        if (find_object(id) != a || a->runtime.get() != rt) return;
        hold.reset();
    }
    if (!a->keep_state_on_disable) drop_runtime(a->runtime);
    else raw->revalidate = true;  // the binding is kept with the state (evaluate checks it on the next step)
}

int g_in_update_mode = -1;

// Active-Animator index maintained by GameObject/Component activity and Behaviour.enabled hooks
// (modeled on render/sprite.cpp's ActiveSpriteTable). Keeps update_mode() O(active) instead of
// scanning thousands of inactive pooled Animators every tick while preserving registration
// order, mid-pass activation semantics, and note_inactive() timing.
struct ActiveAnimatorTable {
    platform::Mutex mutex;
    std::vector<Animator*> entries;
    std::shared_ptr<const std::vector<Animator*>> sorted_cache = std::make_shared<std::vector<Animator*>>();
    std::atomic<uint64_t> version{0};
    std::atomic<uint64_t> insert_version{0};
    std::atomic<uint32_t> fixed_entries{0};
    uint64_t sorted_version = 0;

    static bool wants_locked(const Animator* a) {
        if (!a || a->is_destroyed() || a->destroying || a->persistent_asset) return false;
        if (a->game_object && a->game_object->persistent_asset) return false;
        // Keep a previously-running Animator indexed until update_mode() runs note_inactive(a) in
        // registration order on its matching update_mode pass (preserving write_defaults_on_disable timing).
        if (a->runtime && a->runtime->was_active) return true;
        return a->enabled && a->game_object && !a->game_object->is_destroyed() &&
               !a->game_object->destroying && a->game_object->active_in_hierarchy();
    }

    void remove_locked(Animator* a) {
        if (!a || a->active_slot < 0) return;
        const size_t idx = size_t(a->active_slot);
        if (idx < entries.size() && entries[idx] == a) {
            if (a->active_is_fixed) {
                fixed_entries.fetch_sub(1, std::memory_order_relaxed);
                a->active_is_fixed = false;
            }
            Animator* moved = entries.back();
            entries[idx] = moved;
            if (moved) moved->active_slot = int32_t(idx);
            entries.pop_back();
            version.fetch_add(1, std::memory_order_release);
        }
        a->active_slot = -1;
    }

    void sync_locked(Animator* a) {
        if (!a) return;
        if (!wants_locked(a)) {
            remove_locked(a);
            return;
        }
        const bool is_fixed = a->update_mode == 1;
        if (a->active_slot >= 0) {
            if (a->active_is_fixed != is_fixed) {
                a->active_is_fixed = is_fixed;
                if (is_fixed) fixed_entries.fetch_add(1, std::memory_order_relaxed);
                else fixed_entries.fetch_sub(1, std::memory_order_relaxed);
            }
            return;
        }
        a->active_slot = int32_t(entries.size());
        // Already-running controllers stay indexed through disable (wants_locked). A genuine
        // insertion gets a fresh registration even if another controller activated it mid-pass.
        if (a->from_scene_file) a->update_seq = 0;
        a->active_is_fixed = is_fixed;
        if (is_fixed) fixed_entries.fetch_add(1, std::memory_order_relaxed);
        entries.push_back(a);
        version.fetch_add(1, std::memory_order_release);
        insert_version.fetch_add(1, std::memory_order_release);
    }

    void sync(Animator* a) {
        if (!a) return;
        std::lock_guard<platform::Mutex> lock(mutex);
        sync_locked(a);
    }

    uint32_t fixed_count() const { return fixed_entries.load(std::memory_order_acquire); }

    uint64_t insert_version_relaxed() const { return insert_version.load(std::memory_order_acquire); }

    std::shared_ptr<const std::vector<Animator*>> snapshot(uint64_t& out_insert_version,
                                                           uint64_t* out_version = nullptr) {
        std::lock_guard<platform::Mutex> lock(mutex);
        const uint64_t v = version.load(std::memory_order_relaxed);
        if (sorted_version != v) {
            auto next = std::make_shared<std::vector<Animator*>>(entries);
            // Activity hooks run before the subtree gets its final hierarchy order. Capture it
            // here on insertion, then keep it stable while indexed (timeline-activation-sub-ctrl).
            for (Animator* a : *next)
                if (!a->update_seq && a->game_object) a->update_seq = a->game_object->activation_seq;
            std::sort(next->begin(), next->end(),
                      [](const Animator* x, const Animator* y) { return x->update_order() < y->update_order(); });
            sorted_cache = std::move(next);
            sorted_version = v;
        }
        out_insert_version = insert_version.load(std::memory_order_relaxed);
        if (out_version) *out_version = sorted_version;
        return sorted_cache;
    }

    size_t size() {
        std::lock_guard<platform::Mutex> lock(mutex);
        return entries.size();
    }
};

ActiveAnimatorTable g_active_animators;
uint64_t g_anim_update_pass = 0;
bool g_in_apply_timelines = false;
std::vector<int32_t> g_mid_pass_inactive;

void record_mid_pass_inactive_locked(Animator* a) {
    if (g_in_update_mode >= 0 && a && a->runtime && a->runtime->was_active &&
        ((g_in_update_mode == 1) == (a->update_mode == 1))) {
        g_mid_pass_inactive.push_back(a->instance_id);
    }
}

void mark_subtree_anim_bound_transforms_shared(Transform* t, int depth = 0) {
    if (!t || depth > 64) return;
    if (t->anim_bound && !t->anim_shared) {
        t->anim_shared = true;
        bump_anim_write_epoch(AnimWriteDomain::Transform);
    }
    for (Transform* c : t->children) mark_subtree_anim_bound_transforms_shared(c, depth + 1);
}

void reset_speculative_prebind(Animator* a) {
    if (!a || !a->runtime || a->runtime->evaluating) return;
    a->runtime->prebound_defs.clear();
    if (a->runtime->prebound_only) {
        // Drop speculatively pre-bound defaults if deactivated before ever evaluating; never touch a
        // previously evaluated runtime (e.g. keepAnimatorStateOnDisable) whose original defaults must survive.
        a->runtime->bound = false;
        a->runtime->prebound_only = false;
        a->runtime->revalidate = false;
    }
}

void on_animator_game_object_activity_changed(GameObject* go) {
    if (!go || !go->has_activity_observer(GameObject::kObserverAnimator)) return;
    std::lock_guard<platform::Mutex> lock(g_active_animators.mutex);
    for (Component* c : go->components) {
        if (c && c->class_id == ClassID::Animator) {
            auto* a = static_cast<Animator*>(c);
            const bool runs = animator_runs(a);
            if (g_in_apply_timelines && runs) a->deferred_controller_pass = g_anim_update_pass;
            if (!runs) reset_speculative_prebind(a);
            if (!runs) record_mid_pass_inactive_locked(a);
            g_active_animators.sync_locked(a);
        }
    }
}

void on_animator_component_changed(Component* c) {
    if (!c || c->class_id != ClassID::Animator) return;
    auto* a = static_cast<Animator*>(c);
    if (a->game_object) mark_subtree_anim_bound_transforms_shared(a->game_object->transform());
    std::lock_guard<platform::Mutex> lock(g_active_animators.mutex);
    const bool runs = animator_runs(a);
    if (g_in_apply_timelines && runs) a->deferred_controller_pass = g_anim_update_pass;
    if (!runs) reset_speculative_prebind(a);
    if (!runs) record_mid_pass_inactive_locked(a);
    g_active_animators.sync_locked(a);
}

void ensure_animator_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_animator_game_object_activity_changed, GameObject::kObserverAnimator);
        add_component_attach_hook(on_animator_component_changed);
        std::lock_guard<platform::Mutex> lock(g_active_animators.mutex);
        for (Object* o : objects_of_class_raw(ClassID::Animator)) {
            if (o) g_active_animators.sync_locked(static_cast<Animator*>(o));
        }
        return true;
    }();
    (void)installed;
}

const bool g_animator_component_registered =
    (player::register_component_maker(
         "UnityEngine.Animator", []() -> Component* { return new Animator(); }, nullptr,
         [](Component* c) {
             ensure_animator_hooks();
             if (c && c->class_id == ClassID::Animator) on_animator_component_changed(c);
         }),
     true);

std::shared_ptr<const std::vector<Animator*>> snapshot_active_animators(uint64_t& out_insert_ver) {
    // Main-thread snapshot cache: avoids mutex lock when ActiveAnimatorTable::version is unchanged.
    static std::shared_ptr<const std::vector<Animator*>> s_snap;
    static uint64_t s_snap_ver = ~uint64_t(0);
    static uint64_t s_snap_insert_ver = 0;
    const uint64_t cur_ver = g_active_animators.version.load(std::memory_order_acquire);
    if (s_snap_ver != cur_ver || !s_snap) {
        s_snap = g_active_animators.snapshot(s_snap_insert_ver, &s_snap_ver);
    }
    out_insert_ver = s_snap_insert_ver;
    return s_snap;
}

void sample_job(void* data, size_t index, uint32_t worker_id) {
    auto& frame = *static_cast<FrameArena*>(data);
    auto& job = frame.jobs[frame.eligible[index]];
    auto& ws = frame.ws[worker_id];
    auto* rt = job.runtime.get();
    ws.references.clear();
    const uint32_t ws_stamp = job.write_stamp;
    OutputSlotWrite* const jw = frame.all_slot_writes.data() + job.slot_write_first;
    PoseSampler<true> sampler{nullptr, rt, ws.eval, job.flush, &job, jw, &ws, ws_stamp, rt->data->needs_hold_tracking};
    if (job.single) {
        sampler.single(frame.all_contribs[job.first_clip], job.single_t, job.pptr_kind, job.time_invariant);
    } else {
        const bool direct_out = (job.end_layer == job.first_layer + 1) &&
                                (frame.all_layers[job.first_layer].index == 0);
        for (size_t i = job.first_layer; i < job.end_layer; ++i) {
            const auto& layer = frame.all_layers[i];
            const auto* data = frame.all_contribs.data();
            PreparedMotions motions{layer, {data + layer.first, data + layer.end}};
            sampler.layer(motions, layer.index, layer.weight, job.base_wd, false, job.rig,
                          job.root_delta, job.human_delta, job.root_rot, job.pptr_kind, direct_out);
        }
        if (!direct_out) {
            for (size_t i = 0; i < job.slot_count; ++i) {
                auto& out = jw[i];
                if (out.stamp != ws_stamp) continue;
                const auto& sb = ws.blends[i];
                std::memcpy(out.out, sb.out, sizeof out.out);
                if (rt->slots[i].discrete && sb.out_obj) {
                    const auto& ref = ws.references[size_t(sb.out_obj - 1)];
                    out.pptr_clip = ref.clip;
                    out.out_obj = ref.index;
                    job.has_pptr_writes = true;
                } else {
                    out.pptr_clip = nullptr;
                    out.out_obj = rt->slots[i].discrete ? rt->slots[i].def_obj : 0;
                }
            }
        }
    }

    if (job.rig) {
        auto& pose = job.human->pose;
        pose = *job.rig;
        pose.begin_pose();
        for (size_t i = 0; i < job.slot_count; ++i) {
            const auto& s = rt->slots[i];
            if (s.kind != Kind::Human) continue;
            const auto& out = jw[i];
            const bool written = (out.stamp == ws_stamp);
            if (written || job.base_wd >= 1)
                pose.write(s.index, s.width, written ? out.out : s.def, written);
        }
        if (pose.has_pose) {
            const float human_eps = job.worker_write_eps >= 0.0f ? job.worker_write_eps : 0.0f;
            sample_joints(*job.rig, pose, job.human->joints, /*compute_body_solve=*/true, human_eps);
        }
    }

    // Pre-filter unchanged slots on the worker when WriteDefaults is active and at least one
    // skippable domain was clean at gather time. Core 0 re-validates clean_domains at commit time
    // and seamlessly falls back to a full scan on any domain invalidation or mid-loop script write.
    if (job.worker_write_eps >= 0.0f && !rt->data->needs_hold_tracking && job.base_wd >= 1.0f &&
        job.worker_clean_domains != 0 && job.slot_count > 0) {
        const Slot* slot_data = rt->slots.data();
        const SlotBlend* blend_data = rt->slot_blends.data();
        uint32_t* dirty_out = frame.all_dirty_slots.data() + job.slot_write_first;
        uint32_t dirty_n = 0;
        uint32_t skipped_n = 0;
        const uint16_t clean_mask = job.worker_clean_domains;
        const float eps = job.worker_write_eps;
        for (size_t si = 0; si < job.slot_count; ++si) {
            const Slot& s = slot_data[si];
            if (s.kind == Kind::Root) continue;
            const OutputSlotWrite& ow = jw[si];
            const bool animated = (ow.stamp == ws_stamp);
            const uint8_t dom = s.write_domain;
            const bool dom_clean = dom < kAnimWriteDomainCount && ((clean_mask & uint16_t(1u << dom)) != 0);
            if (!animated) {
                if (dom_clean && s.wrote_valid && s.last_write_was_def) {
                    ++skipped_n;
                    continue;
                }
            } else if (!s.discrete && dom_clean && s.wrote_valid) {
                const SlotBlend& sb = blend_data[si];
                const bool same = s.last_write_was_def
                                      ? slot_value_matches(s, s.def, s.def_obj, ow.out, 0, eps)
                                      : slot_value_matches(s, sb.last_v, sb.last_obj, ow.out, 0, eps);
                if (same) {
                    ++skipped_n;
                    continue;
                }
            }
            dirty_out[dirty_n++] = uint32_t(si);
        }
        job.dirty_slot_count = dirty_n;
        job.worker_skipped_slots = skipped_n;
        job.has_dirty_slots = true;
    }
}

void gather_frame(FrameArena& frame, const std::vector<Animator*>& anims, uint32_t start_creation,
                  int which, float dt, float unscaled_dt, float time_scale, CullingCache& culling) {
    // A callback invalidates every later speculative result. If the same Animator
    // is still present, speculate only through it this pass. The commit loop still
    // visits the entire snapshot in order, even if the callback no longer fires.
    const uint64_t previous_callback = frame.first_callback[which];
    frame.first_callback[which] = UINT64_MAX;
    if (++frame.write_stamp == 0) {
        for (auto& sw : frame.all_slot_writes) sw.stamp = 0;
        frame.write_stamp = 1;
    }
    if (frame.jobs.size() < anims.size()) {
        const size_t prev_cap = frame.jobs.capacity();
        frame.jobs.resize(anims.size());
        if (frame.jobs.capacity() != prev_cap) ++g_frame_arena_reallocs;
    }
    const bool skip_on = skip_unchanged_enabled();
    const float write_eps = skip_on ? anim_write_eps() : -1.0f;
    const uint64_t cur_retire_ep = skip_on ? anim_retire_epoch() : 0;
    for (auto* a : anims) {
        if (!a || a->creation >= start_creation) continue;
        if (a->destroyed || a->destroying || (a->update_mode == 1) != (which == 1) ||
            a->timeline || !animator_runs(a) || !a->game_object->transform() ||
            (!which && a->deferred_controller_pass == g_anim_update_pass)) continue;
        const size_t i = frame.used++;
        auto& job = frame.jobs[i];
        job.order = a->update_order();
        job.sync_fallback = true;
        job.cull_visual_hint = false;
        job.cull_completely_hint = false;
        job.cull_hint_all_quiet = false;
        job.cull_hint_frustum_epoch = 0;
        job.sample_cost = 0;
        job.dirty_slot_count = 0;
        job.worker_skipped_slots = 0;
        job.worker_clean_domains = 0;
        job.worker_write_eps = write_eps;
        job.has_dirty_slots = false;
        job.has_pptr_writes = false;
        const bool unscaled = a->update_mode == 2;
        evaluate(a, unscaled ? unscaled_dt : dt, time_scale, unscaled, &culling, false, 0, 0, &frame, &job);
        if (!job.sync_fallback && !job.cached_stamp) {
            if (skip_on && job.runtime) {
                job.worker_clean_domains = compute_clean_domains(*job.runtime, cur_retire_ep);
            }
            // Curve-weighted LPT estimate: dynamic curve sampling dominates multi-clip BlendTree
            // workers far more than slot count alone, so weight streamed/dense curves directly.
            uint32_t cost = job.rig ? 250u : 0u;
            const size_t end_clip = frame.all_contribs.size();
            for (size_t ci = job.first_clip; ci < end_clip; ++ci) {
                const auto& pc = frame.all_contribs[ci];
                if (pc.events_only || !pc.data || pc.data->bindings.empty()) continue;
                cost += pc.data->streamed_count * 4u + pc.data->dense_count * 2u + uint32_t(pc.data->bindings.size());
            }
            job.sample_cost = cost ? cost : uint32_t(job.slot_count);
            frame.eligible.push_back(i);
        }
        if (job.order == previous_callback) break;
    }
    if (frame.eligible.size() < kMinParallelJobs || !FrameWorkers::available()) {
        // A stationary cache hit still owns its speculative step and needs no sampling.
        for (size_t i : frame.eligible) frame.jobs[i].sync_fallback = true;
        return;
    }
    if (frame.all_slot_writes.size() < frame.total_slot_writes) {
        const size_t prev_cap = frame.all_slot_writes.capacity();
        frame.all_slot_writes.resize(frame.total_slot_writes);
        if (frame.all_slot_writes.capacity() != prev_cap) ++g_frame_arena_reallocs;
    }
    if (frame.all_dirty_slots.size() < frame.total_slot_writes) {
        const size_t prev_cap = frame.all_dirty_slots.capacity();
        frame.all_dirty_slots.resize(frame.total_slot_writes);
        if (frame.all_dirty_slots.capacity() != prev_cap) ++g_frame_arena_reallocs;
    }
    for (auto& ws : frame.ws) {
        if (frame.all_layers.size() >= UINT32_MAX - ws.stamp) {
            for (auto& sb : ws.blends) sb.layer_stamp = 0;
            ws.stamp = 0;
        }
        ws.eval.values.reserve(frame.max_curves);
        ws.eval.ref_values.reserve(frame.max_curves);
        reserve_cursor(ws.reference_cursor, frame.max_streamed);
        ws.eval.touched.reserve(frame.max_slots);
        ws.references.reserve(frame.max_refs);
        if (ws.blends.size() < frame.max_slots) ws.blends.resize(frame.max_slots);
    }
    // Longest-Processing-Time-first (LPT) scheduling: dispatch heaviest Animators first so
    // workers start stragglers at t=0 and pack small jobs into tail slack (commit order unchanged).
    if (frame.eligible.size() > 2) {
        std::stable_sort(frame.eligible.begin(), frame.eligible.end(), [&](size_t lhs, size_t rhs) {
            return frame.jobs[lhs].sample_cost > frame.jobs[rhs].sample_cost;
        });
    }
    last_parallel_jobs = frame.eligible.size();
    FrameWorkers::dispatch(&frame, frame.eligible.size(), sample_job);
}

// Validate every versioned and scalar input sampled by the speculative job.
// Callbacks on earlier Animators (e.g. OnAnimatorIK) that do not invalidate
// this Animator's runtime, parameters, controller, hierarchy, or epochs keep
// this speculative job valid and committable.
bool valid_job(const FrameJob& job, Animator* a, AnimatorRuntime* rt, bool any_callback_ran,
               float dt, float time_scale, CullingCache& culling, uint64_t flush_epoch, uint64_t asset_epoch) {
    if (job.sync_fallback || job.runtime.get() != rt || rt->evaluating || !rt->bound ||
        rt->revalidate || job.controller != a->controller || job.params != rt->param_version ||
        job.state_ver != rt->state_version || job.speed != a->speed || job.dt != dt ||
        job.time_scale != time_scale || job.culling_mode != a->culling_mode ||
        job.update_mode != a->update_mode || job.apply_root_motion != a->apply_root_motion ||
        job.fire_events != a->fire_events ||
        job.binding != rt->stamp || job.flush != flush_epoch || job.assets != asset_epoch ||
        job.retire != anim_retire_epoch() || job.mutation != clip_data_mutation_epoch() ||
        job.ids != instance_id_change_epoch() || job.avatar != a->avatar_id ||
        job.overrides != override_chain_version(a->controller) ||
        job.rig != a->human.get()) return false;
    if (job.rig && job.avatar_sig != human_avatar_solve_sig(*job.rig)) return false;
    if (job.cached_stamp && !can_reuse_cached_slots(*rt, false)) return false;
    auto* root = a->game_object->transform();
    if (!root || job.hierarchy != root->subtree_structure_version ||
        (job.rig && job.names != compact_name_any_write_epoch())) return false;
    if (!a->culling_mode) return true;
    if (!any_callback_ran && job.canvas_gen == canvas_drive_generation() &&
        job.tgen == transform_change_generation() && job.ui_tgen == ui_transform_change_generation())
        return true;
    return animator_visible(*rt, &culling, flush_epoch);
}

bool commit_job(FrameArena& frame, FrameJob& job, Animator* a, float dt, float time_scale, bool unscaled) {
    auto* rt = job.runtime.get();
    EvaluatingScope scope(rt);
    const auto keep_rig = a->human;
    auto* human = keep_rig.get();
    job.swap_state(*rt);
    rt->prebound_only = false;
    rt->delta_rotation = job.root_rot;
    if (job.cached_stamp) {
        if (human) human->begin_pose();
        return commit_pose(a, rt, *scope.scratch, dt, time_scale, unscaled, job.flush, false, human,
                           {}, {}, job.cached_stamp, job.base_wd, true, job.events, job.params);
    }
    ++last_parallel_commits;
    const uint32_t out_stamp = ++rt->stamp;
    if (job.single) {
        const auto& pc = frame.all_contribs[job.first_clip];
        cache_single(rt, pc.clip, *pc.data, job.single_t, job.base_wd, out_stamp, job.pptr_kind, job.time_invariant);
    } else {
        invalidate_single_cache(*rt);
        cache_multi(rt, job.controller, job.overrides, job.assets, job.base_wd, out_stamp, job.pptr_kind, false);
    }
    const bool has_writes = job.slot_count == rt->slots.size() &&
                            size_t(job.slot_write_first) + job.slot_count <= frame.all_slot_writes.size();
    OutputSlotWrite* const writes_ptr = has_writes ? (frame.all_slot_writes.data() + job.slot_write_first) : nullptr;
    const uint32_t* dirty_ptr = (has_writes && job.has_dirty_slots)
                                    ? (frame.all_dirty_slots.data() + job.slot_write_first)
                                    : nullptr;
    // Resolve deferred PPtr indices before commit_pose() can run any slot setter callback that
    // could replace ClipData (freeing the borrowed ClipData*) or advance graveyard_flush_epoch().
    // Animated discrete slots are never skipped by sample_job()'s dirty_slots builder.
    if (writes_ptr && job.has_pptr_writes) {
        auto resolve_ow = [&](size_t si) {
            OutputSlotWrite& ow = writes_ptr[si];
            if (ow.stamp != job.write_stamp) return;
            if (ow.pptr_clip != nullptr) {
                int32_t resolved_id = 0;
                ow.resolved_obj = ow.pptr_clip->resolve_pptr_fast(ow.out_obj, job.flush, &resolved_id);
                ow.out_obj = resolved_id;
                ow.pptr_clip = nullptr;
            } else {
                ow.resolved_obj = nullptr;
            }
        };
        if (dirty_ptr) {
            for (uint32_t di = 0; di < job.dirty_slot_count; ++di) resolve_ow(dirty_ptr[di]);
        } else {
            for (size_t si = 0; si < job.slot_count; ++si) resolve_ow(si);
        }
    }
    return commit_pose(a, rt, *scope.scratch, dt, time_scale, unscaled, job.flush, false, human,
                       job.root_delta, job.human_delta, out_stamp, job.base_wd, false, job.events, job.params,
                       human ? job.human.get() : nullptr, writes_ptr, job.write_stamp, job.has_pptr_writes,
                       dirty_ptr, job.dirty_slot_count, job.worker_skipped_slots,
                       job.worker_clean_domains, job.worker_write_eps);
}

void update_mode(int which, float dt, float unscaled_dt, float time_scale) {
    last_parallel_jobs = last_parallel_commits = 0;
    ensure_animator_hooks();
    if (which == 1 && g_active_animators.fixed_count() == 0) return;
    static profile::Counter* const counter = profile::counter("anim: animators");
    profile::Scope timed(counter);
    const uint32_t start_creation = next_object_creation();
    uint64_t snap_insert_ver = 0;
    std::shared_ptr<const std::vector<Animator*>> anims = snapshot_active_animators(snap_insert_ver);
    if (anims->empty()) return;
    static CullingCache s_culling;
    s_culling.needs_verify = true;
    uint64_t flush_epoch = graveyard_flush_epoch();
    uint64_t asset_epoch = anim_asset_retire_epoch();
    size_t idx = 0;
    uint64_t last_order = 0;
    bool have_last = false;
    struct UpdateModeGuard {
        int prev;
        explicit UpdateModeGuard(int mode) : prev(g_in_update_mode) { g_in_update_mode = mode; }
        ~UpdateModeGuard() { g_in_update_mode = prev; }
    } mode_guard(which);
    struct FrameArenaGuard {
        FrameArena* frame;
        explicit FrameArenaGuard(FrameArena* f) : frame(f) {
            if (frame) frame->busy = true;
        }
        ~FrameArenaGuard() {
            if (frame) frame->clear();
        }
    };
    static FrameArena arena;
    const size_t fixed_count = g_active_animators.fixed_count();
    const size_t candidates = which ? fixed_count : anims->size() - std::min(fixed_count, anims->size());
    const bool parallel = candidates >= kMinParallelJobs && !arena.busy && parallel_anim_enabled();
    FrameArenaGuard guard(parallel ? &arena : nullptr);
    FrameArena* frame = guard.frame;
    if (frame) {
        gather_frame(*frame, *anims, start_creation, which, dt, unscaled_dt, time_scale, s_culling);
        flush_epoch = graveyard_flush_epoch();
        asset_epoch = anim_asset_retire_epoch();
    }
    size_t next_job = 0;
    bool any_callback_ran = false;
    uint64_t first_cb_order = UINT64_MAX;
    uint64_t cam_clean_tgen = ~uint64_t(0);
    uint64_t cam_clean_frustum_epoch = 0;
    bool cam_clean_cached = false;
    auto cameras_transforms_clean = [&]() -> bool {
        if (!s_culling.valid || s_culling.needs_verify) return false;
        for (const CullingCam& cc : s_culling.active_cams) {
            if (cc.has_custom_world_to_camera) continue;
            if (!cc.transform || cc.transform->is_destroyed() ||
                cc.transform->creation != cc.transform_creation ||
                !(cc.transform->world_cache_flags_ & Transform::kAnimatorCameraValid))
                return false;
        }
        return true;
    };
    while (idx < anims->size()) {
        const auto previous_flush = flush_epoch;
        Animator* a = (*anims)[idx++];
        if (!a || a->creation >= start_creation) continue;
        last_order = a->update_order();
        have_last = true;
        if (a->destroyed || a->destroying) continue;
        const bool fixed = a->update_mode == 1;
        if ((which == 1) != fixed) continue;
        if (!animator_runs(a)) {
            note_inactive(a);
            any_callback_ran = true;
            s_culling.needs_verify = true;
            flush_epoch = graveyard_flush_epoch();
            asset_epoch = anim_asset_retire_epoch();
            if (previous_flush == flush_epoch) g_active_animators.sync(a);
        } else if (which != 0 || a->deferred_controller_pass != g_anim_update_pass) {
            AnimatorRuntime* rt = runtime_fast(a, asset_epoch);
            if (rt) {
                rt->was_active = true;
                // A director holds it: Timeline's output replaces the controller, which keeps its state meanwhile.
                if (!a->timeline) {
                    const bool unscaled = a->update_mode == 2;
                    const float delta = unscaled ? unscaled_dt : dt;
                    FrameJob* job = nullptr;
                    if (frame) {
                        while (next_job < frame->used && frame->jobs[next_job].order < last_order) ++next_job;
                        if (next_job < frame->used && frame->jobs[next_job].order == last_order)
                            job = &frame->jobs[next_job++];
                    }
                    const bool ready = job && valid_job(*job, a, rt, any_callback_ran, delta, time_scale, s_culling, flush_epoch, asset_epoch);
                    if (frame && any_callback_ran && first_cb_order != UINT64_MAX &&
                        job && !job->sync_fallback && !ready &&
                        frame->first_callback[which] == UINT64_MAX) {
                        frame->first_callback[which] = first_cb_order;
                    }
                    auto cull_hint_scene_valid = [&](const FrameJob& j) -> bool {
                        if (any_callback_ran || j.runtime.get() != rt || j.culling_mode != a->culling_mode)
                            return false;
                        if (j.cull_hint_ui_tgen != ui_transform_change_generation() ||
                            j.cull_hint_retire != cull_retire_epoch() ||
                            j.cull_hint_flush != flush_epoch ||
                            j.cull_hint_id_epoch != instance_id_change_epoch() ||
                            j.cull_hint_cam_gen != class_generation(ClassID::Camera) ||
                            j.cull_hint_mc_epoch != mesh_cull_epoch() ||
                            j.cull_hint_mf_cgen != class_generation(ClassID::MeshFilter) ||
                            j.cull_hint_sb_epoch !=
                                render::detail::g_sprite_bounds_epoch.load(std::memory_order_relaxed) ||
                            j.cull_hint_canvas_gen != canvas_drive_generation() ||
                            j.cull_hint_active_ep != anim_write_epoch(AnimWriteDomain::Active) ||
                            j.cull_hint_sprite_ep != anim_write_epoch(AnimWriteDomain::Sprite) ||
                            j.cull_hint_rprop_ep != anim_write_epoch(AnimWriteDomain::RenderProp) ||
                            j.cull_hint_ffield_ep != anim_write_epoch(AnimWriteDomain::FloatField)) {
                            return false;
                        }
                        const uint64_t cur_tgen = transform_change_generation();
                        if (j.cull_hint_tgen == cur_tgen) {
                            return j.cull_hint_frustum_epoch == 0 ||
                                   j.cull_hint_frustum_epoch == s_culling.frustum_epoch;
                        }
                        if (!j.cull_hint_all_quiet || j.cull_hint_qtgen == 0 ||
                            j.cull_hint_qtgen != quiet_transform_generation())
                            return false;
                        if (!s_culling.valid || s_culling.needs_verify ||
                            j.cull_hint_frustum_epoch == 0 ||
                            j.cull_hint_frustum_epoch != s_culling.frustum_epoch)
                            return false;
                        if (cam_clean_tgen != cur_tgen || cam_clean_frustum_epoch != s_culling.frustum_epoch) {
                            cam_clean_cached = cameras_transforms_clean();
                            cam_clean_tgen = cur_tgen;
                            cam_clean_frustum_epoch = s_culling.frustum_epoch;
                        }
                        return cam_clean_cached;
                    };
                    if (!ready && job && job->cull_completely_hint && a->culling_mode == 2 &&
                        rt->bound && !rt->revalidate && !rt->evaluating && !rt->pending_timeline_release &&
                        !(rt->compiled_plan &&
                          (rt->compiled_plan->is_override || a->controller != rt->compiled_plan->owner)) &&
                        job->controller == a->controller && job->state_ver == rt->state_version &&
                        job->avatar == a->avatar_id && job->rig == a->human.get() &&
                        (!a->avatar_id || rig_ready(a, flush_epoch)) &&
                        cull_hint_scene_valid(*job)) {
                        rt->paused.valid = false;
                        ++rt->state_version;
                        rt->prebound_only = false;
                        if (a->avatar_id && a->human) a->human->begin_pose();
                        rt->delta_rotation = {0, 0, 0, 1};
                        ++g_culling_stats.cull_completely_hint_hits;
                    } else {
                        const FrameJob* cull_hint = nullptr;
                        if (!ready && job && job->cull_visual_hint && cull_hint_scene_valid(*job)) {
                            cull_hint = job;
                        }
                        if (ready ? commit_job(*frame, *job, a, delta, time_scale, unscaled)
                                  : evaluate(a, delta, time_scale, unscaled, &s_culling, true, flush_epoch, asset_epoch,
                                             nullptr, nullptr, cull_hint)) {
                            if (!any_callback_ran) first_cb_order = last_order;
                            any_callback_ran = true;
                            s_culling.needs_verify = true;
                            flush_epoch = graveyard_flush_epoch();
                            asset_epoch = anim_asset_retire_epoch();
                        }
                    }
                }
            }
        }
        // Re-snapshot after a graveyard flush (old pointers can be dead) or an insertion
        // and advance past the last registration so existing later Animators activated mid-pass
        // still evaluate on this frame. Removals (including bulk
        // note_inactive evictions after SetActive(false) on a subtree) only shrink entries for the
        // next frame, avoiding O(N^2 log N) re-copy/re-sort passes.
        if (previous_flush != flush_epoch || g_active_animators.insert_version_relaxed() != snap_insert_ver) {
            anims = snapshot_active_animators(snap_insert_ver);
            if (have_last) {
                auto it = std::upper_bound(anims->begin(), anims->end(), last_order,
                                           [](uint64_t c, const Animator* x) { return c < x->update_order(); });
                idx = size_t(it - anims->begin());
            } else {
                idx = 0;
            }
        }
    }
    // Flush any previously-active Animator disabled mid-pass by a later-creation Animator (e.g. a parent
    // controller animating child m_IsActive=0) so writeDefaultValuesOnDisable runs on the same frame as in Unity.
    std::vector<int32_t> pending_inactive;
    while (true) {
        {
            std::lock_guard<platform::Mutex> lock(g_active_animators.mutex);
            if (g_mid_pass_inactive.empty()) break;
            pending_inactive.swap(g_mid_pass_inactive);
        }
        for (int32_t id : pending_inactive) {
            auto* a = fast_object_cast<Animator>(find_object(id));
            if (!a || a->destroyed || a->destroying) continue;
            if ((which == 1) != (a->update_mode == 1)) continue;
            if (!animator_runs(a) && a->runtime && a->runtime->was_active) {
                note_inactive(a);
                g_active_animators.sync(a);
            }
        }
        pending_inactive.clear();
    }
}

}  // namespace

void prebind_runnable_animators(int which) {
    ensure_animator_hooks();
    if (which == 1 && g_active_animators.fixed_count() == 0) return;
    uint64_t insert_ver = 0;
    std::shared_ptr<const std::vector<Animator*>> anims = snapshot_active_animators(insert_ver);
    if (anims->empty()) return;
    uint64_t flush_epoch = graveyard_flush_epoch();
    uint64_t asset_epoch = anim_asset_retire_epoch();
    std::vector<Slot> previous_slots;
    for (Animator* a : *anims) {
        if (!a || a->destroyed || a->destroying || a->timeline || !a->controller) continue;
        if (which >= 0 && ((which == 1) != (a->update_mode == 1))) continue;
        if (!animator_runs(a)) continue;
        AnimatorRuntime* existing = a->runtime.get();
        if (existing && existing->bound) {
            if (!existing->revalidate) continue;
            AnimatorRuntime* rt = runtime_fast(a, asset_epoch);
            if (!rt || rt->evaluating || !rt->bound || !rt->revalidate) continue;
            const Transform* tr = a->game_object ? a->game_object->transform() : nullptr;
            const bool same_plan = has_same_bound_plan(a, *rt, tr);
            if (same_plan && tr->subtree_structure_version == rt->bound_root_version &&
                !rt->compiled_plan->has_material_bindings) {
                continue;
            }
            // Snapshot newly-resolvable targets into prebound_defs without mutating `rt->slots` or
            // `rt->revalidate`, so earlier Controllers/Timelines cannot poison new targets' defaults
            // while existing kept defaults and pending revalidation stay untouched until evaluate().
            AnimatorRuntime probe;
            probe.data = rt->data;
            auto saved_cache = a->bind_cache;
            bind(a, probe);
            a->bind_cache = std::move(saved_cache);
            flush_epoch = graveyard_flush_epoch();
            asset_epoch = anim_asset_retire_epoch();
            for (const Slot& ps : probe.slots) {
                if (ps.kind == Kind::Root || ps.kind == Kind::AnimatorFloat || ps.kind == Kind::Human) continue;
                bool already = false;
                if (same_plan) {
                    for (const Slot& s : rt->slots) {
                        if (slot_matches_timeline_write(s, ps)) {
                            already = true;
                            break;
                        }
                    }
                }
                if (!already) {
                    for (const Slot& p : rt->prebound_defs) {
                        if (slot_matches_timeline_write(p, ps)) {
                            already = true;
                            break;
                        }
                    }
                }
                if (!already) rt->prebound_defs.push_back(ps);
            }
            continue;
        }
        AnimatorRuntime* rt = runtime_fast(a, asset_epoch);
        if (!rt || rt->evaluating || rt->bound) continue;
        ensure_bound(a, *rt, previous_slots, flush_epoch, asset_epoch);
        if (rt->bound) {
            rt->prebound_only = true;
            rt->revalidate = true;
        }
    }
}

bool slot_matches_timeline_write(const Slot& cs, const Slot& ts) {
    if (cs.target != ts.target || cs.target == 0) return false;
    if (cs.kind == Kind::Rotation && ts.kind == Kind::Rotation) return true;
    if (cs.kind != ts.kind || cs.key_attr != ts.key_attr || cs.key_custom_type != ts.key_custom_type) return false;
    if (cs.kind == Kind::Material && (cs.index != ts.index || cs.prop_id != ts.prop_id || cs.comp != ts.comp))
        return false;
    return true;
}

namespace {

const Transform* slot_target_transform(const Slot& s, Object* o) {
    if (!o) return nullptr;
    if (s.kind == Kind::Active) return static_cast<GameObject*>(o)->transform();
    if (s.kind <= Kind::Scale || s.kind == Kind::Root) return static_cast<Transform*>(o);
    const GameObject* go = static_cast<Component*>(o)->game_object;
    return go ? go->transform() : nullptr;
}

}  // namespace

void prebind_for_timeline_writes(int which, const Transform* scope_root, const std::vector<const Slot*>& written_slots) {
    if (!scope_root || written_slots.empty()) return;
    ensure_animator_hooks();
    if (which == 1 && g_active_animators.fixed_count() == 0) return;
    uint64_t insert_ver = 0;
    std::shared_ptr<const std::vector<Animator*>> anims = snapshot_active_animators(insert_ver);
    if (anims->empty()) return;
    uint64_t asset_epoch = anim_asset_retire_epoch();
    for (Animator* a : *anims) {
        if (!a || a->destroyed || a->destroying || a->timeline || !a->controller) continue;
        if (which >= 0 && ((which == 1) != (a->update_mode == 1))) continue;
        if (!animator_runs(a)) continue;
        const Transform* tr = a->game_object ? a->game_object->transform() : nullptr;
        if (!tr || (tr != scope_root && !tr->is_child_of(scope_root))) continue;
        AnimatorRuntime* existing = a->runtime.get();
        if (existing && existing->bound && !existing->revalidate &&
            existing->controller_id == a->controller->instance_id &&
            existing->cached_controller == a->controller &&
            existing->cached_controller_epoch == asset_epoch) {
            continue;
        }
        // Snapshot pre-Timeline scene values only for written slots inside this Animator's subtree,
        // without mutating `bound`, `slots`, or `revalidate` ahead of actual evaluation.
        AnimatorRuntime* rt = existing;
        for (const Slot* ts : written_slots) {
            if (!ts || ts->kind == Kind::Root || ts->kind == Kind::AnimatorFloat || ts->kind == Kind::Human) continue;
            Object* o = find_object(ts->target);
            if (!o || o->destroyed || o->destroying) continue;
            const Transform* target_tr = slot_target_transform(*ts, o);
            if (!target_tr || (target_tr != tr && !target_tr->is_child_of(tr))) continue;
            if (!rt) {
                rt = runtime_fast(a, asset_epoch);
                if (!rt || rt->evaluating || (rt->bound && !rt->revalidate)) break;
            }
            if (rt->evaluating || (rt->bound && !rt->revalidate)) break;
            bool already_captured = false;
            if (rt->bound && has_same_bound_plan(a, *rt, tr)) {
                for (const Slot& s : rt->slots) {
                    if (slot_matches_timeline_write(s, *ts)) {
                        already_captured = true;
                        break;
                    }
                }
            }
            if (!already_captured) {
                for (const Slot& p : rt->prebound_defs) {
                    if (slot_matches_timeline_write(p, *ts)) {
                        already_captured = true;
                        break;
                    }
                }
            }
            if (already_captured) continue;
            Slot snap = *ts;
            read_slot(snap, o, snap.def, &snap.def_obj);
            rt->prebound_defs.push_back(snap);
        }
    }
}

void record_timeline_transform_write(Transform* target, Kind kind, uint16_t writer_depth) {
    if (!g_transform_claims.active || !target || kind > Kind::Scale) return;
    auto& e = g_transform_claims.find_or_insert(target);
    uint16_t& cur = e.min_depth[size_t(kind)];
    if (writer_depth < cur) cur = writer_depth;
}

// ---- public API ----------------------------------------------------------------------------------------------

void dispatch_events(const std::vector<PendingEvent>& events, int32_t legacy_id) {
    for (const PendingEvent& pe : events) {
        if (legacy_id && !find_object(legacy_id)) break;
        Object* go_obj = find_object(pe.go_id);
        auto* go = (go_obj && go_obj->class_id == ClassID::GameObject) ? static_cast<GameObject*>(go_obj) : nullptr;
        if (!go || go->destroying) break;
        const Event& e = pe.data->events[pe.index];
        if (g_event_observer) {
            g_event_observer(go, e);
            if (find_object(pe.go_id) != go) continue;
        }
        Object* clip_obj = find_object(pe.clip_id);
        auto* clip = (clip_obj && clip_obj->class_id == ClassID::AnimationClip)
                         ? static_cast<AnimationClip*>(clip_obj)
                         : nullptr;
        send_event(go, *pe.data, e, clip, legacy_id, pe.legacy_state_name);
    }
}

void Animator_ensure_initialized(Animator* a) { runtime(a); }

void behaviour_enabled_changed(Behaviour* b) {
    if (!b || b->class_id != ClassID::Animator) return;
    ensure_animator_hooks();
    auto* a = static_cast<Animator*>(b);
    const bool runs = animator_runs(a);
    if (g_in_apply_timelines && runs) a->deferred_controller_pass = g_anim_update_pass;
    if (!runs) reset_speculative_prebind(a);
    if (!runs) {
        std::lock_guard<platform::Mutex> lock(g_active_animators.mutex);
        record_mid_pass_inactive_locked(a);
    }
    g_active_animators.sync(a);
}

void update_mode_changed(Animator* a) {
    if (!a) return;
    ensure_animator_hooks();
    g_active_animators.sync(a);
}

size_t active_animator_index_size() {
    ensure_animator_hooks();
    return g_active_animators.size();
}

size_t active_fixed_animator_count() {
    ensure_animator_hooks();
    return g_active_animators.fixed_count();
}

void update(float delta_time, float unscaled_delta_time, float time_scale) {
    ensure_animator_hooks();
    ++g_anim_update_pass;
    // Prebind runnable Normal/UnscaledTime Animators about to evaluate in update_mode(0) before
    // Timeline writes or earlier-created Controllers mutate shared scene Transforms. (AnimatePhysics
    // Animators inside a pending Timeline's subtree are prebound by apply_timelines() on demand.)
    prebind_runnable_animators(0);
    TransformPassGuard tx_guard;
    {
        struct TimelinePassGuard {
            bool prev;
            TimelinePassGuard() : prev(g_in_apply_timelines) { g_in_apply_timelines = true; }
            ~TimelinePassGuard() { g_in_apply_timelines = prev; }
        } guard;
        apply_timelines();
    }
    update_mode(0, delta_time, unscaled_delta_time, time_scale);
}

void update_fixed(float fixed_delta_time, float time_scale) {
    prebind_runnable_animators(1);
    TransformPassGuard tx_guard;
    update_mode(1, fixed_delta_time, fixed_delta_time, time_scale);
    update_legacy_fixed(fixed_delta_time);
}

void apply_newly_visible_humanoids() {
    if (pending_pose_frame != player::state.frame_count) return;
    for (auto& pose : pending_human_poses) {
        if (!pose.id) continue;
        auto* a = fast_object_cast<Animator>(find_object(pose.id));
        auto rt = pose.runtime.lock();
        auto rig = pose.rig.lock();
        if (!a || !rt || !rig || !animator_runs(a) || a->runtime != rt || a->human != rig || rt->evaluating ||
            !rt->bound || rt->revalidate || rt->stamp != pose.stamp || a->timeline || a->culling_mode != 1 ||
            offscreen_skin_visibility(*rt) != SkinVisibility::Visible || human_rig(a) != rig.get())
            continue;
        pose.id = 0;
        // Restore only the sampled muscles. Advancing the state machine a
        // second time would repeat root motion, scripts and animation events.
        rig->begin_pose();
        for (size_t i = 0; i < rt->slots.size(); ++i) {
            auto& s = rt->slots[i];
            if (s.kind != Kind::Human) continue;
            const bool animated = s.out_stamp == pose.out_stamp;
            if (!animated && pose.base_wd <= 0) continue;
            auto& sb = rt->slot_blends[i];
            float rest[4];
            int32_t obj = 0;
            if (!animated) rest_value(s, sb, pose.base_wd, rest, &obj, a);
            const float* v = animated ? sb.out : rest;
            rig->write(s.index, s.width, v, animated);
            if (rt->data->needs_hold_tracking) {
                std::memcpy(sb.wrote, v, sizeof sb.wrote);
                sb.has_wrote = true;
                s.wrote_is_def = !animated && pose.base_wd >= 1;
            }
            s.wrote_valid = false;
        }
        if (rig->has_pose) apply_human(a, *rig, skip_unchanged_enabled() ? anim_write_eps() : 0.f);
    }
}

void update_one(Animator* a, float delta_time) {
    if (!a || !a->game_object || !player::active_in_hierarchy(a->game_object)) return;
    if (a->timeline) return;  // a director holds it (see update_mode)
    if (AnimatorRuntime* rt = runtime(a)) {
        ensure_animator_hooks();
        // A disabled Animator a script steps by hand (Animator.Update on one kept with keepAnimatorStateOnDisable, as
        // reduced-rate updaters do) stays disabled: it doesn't join the frame's pass, which would take it for one that
        // just stopped running (note_inactive) and unbind it, so every manual step paid a full rebind.
        if (animator_runs(a)) {
            rt->was_active = true;
            g_active_animators.sync(a);
        }
        struct TransformPassPauseGuard {
            bool prev;
            TransformPassPauseGuard() : prev(g_transform_claims.active) { g_transform_claims.active = false; }
            ~TransformPassPauseGuard() { g_transform_claims.active = prev; }
        } pause_guard;
        evaluate(a, delta_time, 1.0f, true);
    }
}

namespace {

// The layer to act on and the state's index in it, for Play/CrossFade (layer -1: the first that has the state).
bool find_state(AnimatorRuntime& rt, int32_t layer, uint32_t hash, int32_t* out_layer, int32_t* out_state) {
    const size_t n = rt.data->layers.size();
    for (size_t l = 0; l < n; l++) {
        if (layer >= 0 && int32_t(l) != layer) continue;
        const StateMachine* sm = machine_of(rt, int32_t(l));
        if (!sm) continue;
        for (size_t i = 0; i < sm->states.size(); i++) {
            const State& s = sm->states[i];
            if (s.name_hash == hash || s.path_hash == hash || s.full_path_hash == hash) {
                *out_layer = int32_t(l);
                *out_state = int32_t(i);
                return true;
            }
        }
        if (layer >= 0) break;
    }
    return false;
}

void warn_state(Animator* a, int32_t hash, const char* what) {
    if (!a->log_warnings) return;
    const uint64_t key = (uint64_t(uint32_t(a->controller ? a->controller->instance_id : 0)) << 32) | uint32_t(hash);
    RLOG_ONCE_KEY("anim", key, "%s: %s could not find state %08x in %s", a->name.c_str(), what, uint32_t(hash),
                  a->controller ? a->controller->name.c_str() : "?");
}

}  // namespace

static void begin_script_state(Animator* a, AnimatorRuntime* rt, MachineRuntime* m) {
    // A script can enter a state on enable and disable the Animator again before its
    // first tick. Keep it indexed for note_inactive so the disable policy still applies.
    if (!rt->was_active && animator_runs(a)) rt->was_active = true;
    m->started = true;
    m->entry_pending = false;
    m->no_trans_state = -1;
    rt->multi_pose.valid = false;
    rt->paused.valid = false;
    ++rt->state_version;
}

void play(Animator* a, int32_t state_hash, int32_t layer, float time, bool fixed_time) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return;
    int32_t l = -1, s = -1;
    if (state_hash == 0) {
        // Play(0): the layer's current state again.
        l = layer < 0 ? 0 : layer;
        MachineRuntime* m = machine_rt(*rt, l);
        if (!m) return;
        s = m->cur.state;
    } else if (!find_state(*rt, layer, uint32_t(state_hash), &l, &s)) {
        warn_state(a, state_hash, "Play");
        return;
    }
    MachineRuntime* m = machine_rt(*rt, l);
    const StateMachine* sm = machine_of(*rt, l);
    if (!m || !sm) return;
    begin_script_state(a, rt, m);
    const bool keep = !std::isfinite(time) && m->cur.state == s && !m->in_transition;
    float nt = 0;
    if (std::isfinite(time)) {
        nt = time;
        if (fixed_time) {
            if (const State* st = state_at(*sm, s)) {
                const float len = state_length_cached(a, *rt, l, 0, s, *st, rt->data->layers[size_t(l)].motion_set);
                const float rate = std::fabs(st->speed * state_speed_multiplier(*rt, *st));
                nt = rate > 0.0f ? (time * rate / len) : 0.0f;
            }
        }
    }
    m->in_transition = false;
    m->next = Playing{};
    m->progress = 0;
    if (keep) return;
    m->cur = make_script_entry(s, nt);
}

void cross_fade(Animator* a, int32_t state_hash, float duration, int32_t layer, float offset, float transition_time,
                bool fixed_time) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return;
    int32_t l = -1, s = -1;
    if (!find_state(*rt, layer, uint32_t(state_hash), &l, &s)) {
        warn_state(a, state_hash, "CrossFade");
        return;
    }
    MachineRuntime* m = machine_rt(*rt, l);
    const StateMachine* sm = machine_of(*rt, l);
    if (!m || !sm) return;
    begin_script_state(a, rt, m);
    const uint32_t ms = rt->data->layers[size_t(l)].motion_set;
    float nt = std::isfinite(offset) ? offset : 0.0f;
    if (fixed_time && nt != 0) {
        if (const State* st = state_at(*sm, s)) {
            const float len = state_length_cached(a, *rt, l, 1, s, *st, ms);
            const float rate = std::fabs(st->speed * state_speed_multiplier(*rt, *st));
            nt = rate > 0.0f ? (nt * rate / len) : 0.0f;
        }
    }
    const float prog = std::isfinite(transition_time) ? std::clamp(transition_time, 0.0f, 1.0f) : 0.0f;
    if (!(duration > 0.0f) || prog >= 1.0f || m->cur.state < 0) {
        m->cur = make_script_entry(s, nt);
        m->in_transition = false;
        m->next = Playing{};
        return;
    }
    if (m->in_transition) {
        // Unity freezes the interrupted blend; the destination so far becomes the source here.
        if (m->progress >= 0.5f) m->cur = m->next;
    }
    m->next = make_script_entry(s, nt);
    m->in_transition = true;
    m->fixed = fixed_time;
    m->duration = duration;
    m->progress = prog;
    m->elapsed = fixed_time ? duration * prog : 0.0f;
    m->interruption = kInterruptNone;
    m->ordered = true;
    m->source_index = -1;
    m->any_state = false;
    m->full_path = 0;
    m->name = 0;
    m->user_name = 0;
}

bool has_state(Animator* a, int32_t layer, int32_t state_hash) {
    AnimatorRuntime* rt = runtime(a);
    int32_t l, s;
    return rt && find_state(*rt, layer, uint32_t(state_hash), &l, &s);
}

bool is_in_transition(Animator* a, int32_t layer) {
    AnimatorRuntime* rt = runtime(a);
    MachineRuntime* m = rt ? machine_rt(*rt, layer) : nullptr;
    return m && m->in_transition;
}

void reset(Animator* a) {
    if (!a) return;
    drop_runtime(a->runtime);
    runtime(a);
}

void write_defaults(Animator* a) {
    if (!a) return;
    // Held across the writes, which may run scripts that replace the runtime (see evaluate()).
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (!rt || !rt->bound || rt->prebound_only) return;
    if (auto* r = human_rig(a)) r->begin_pose();
    ++rt->state_version;
    rt->written_valid = false;
    const int32_t id = a->instance_id;
    for (size_t i = 0; i < rt->slots.size(); i++) {
        Slot& s = rt->slots[i];
        if (s.kind == Kind::Root) continue;
        s.wrote_is_def = false;
        s.wrote_valid = false;
        s.last_write_was_def = false;
        if (Object* o = slot_target(s)) {
            if (write_slot(s, o, s.def, s.def_obj) && slot_may_run_scripts(s.kind, s.prop) &&
                (find_object(id) != a || a->runtime.get() != rt))
                return;
        }
    }
    if (auto* r = human_rig(a); r && r->has_pose) apply_human(a, *r);
}

void rebind(Animator* a) {
    if (!a) return;
    a->bind_cache.reset();
    const int32_t id = a->instance_id;
    write_defaults(a);
    if (find_object(id) == a) reset(a);
}

void set_controller(Animator* a, RuntimeAnimatorController* c) {
    if (!a || c == a->controller) return;
    std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (rt && c && object_from_ptr(reinterpret_cast<intptr_t>(c)) && rt->data && data_of(c) == rt->data) {
        // The same state machines (an AnimatorOverrideController on this controller, or back): the state and the
        // parameters carry over, as in Unity. The new controller's clips bind as they first play.
        a->controller = c;
        ++rt->state_version;
        rt->controller_id = c->instance_id;
        rt->paused.valid = false;
        rt->cached_controller = nullptr;
        rt->cached_data_owner = nullptr;
        rt->cached_controller_epoch = 0;
        rt->clip_cache.clear();
        rt->layer_len_cache.assign(rt->data->layers.size(), AnimatorRuntime::LayerLengthCache{});
        rt->last_clip_id = 0;
        rt->last_compiled_map = nullptr;
        rt->last_direct_slots = nullptr;
        rt->fast_clip_maps.clear();
        rt->last_fast_clip_id = 0;
        rt->last_fast_clip = nullptr;
        rt->clip_cursors.clear();
        invalidate_single_cache(*rt);
        return;
    }
    a->bind_cache.reset();
    const int32_t id = a->instance_id;
    write_defaults(a);
    if (find_object(id) != a) return;
    hold.reset();
    if (!a->controller || !c || data_ptr_of(a->controller) != data_ptr_of(c)) a->clear_behaviour_instances();
    a->controller = c;
    drop_runtime(a->runtime);
    a->ensure_initialized();
}

static std::vector<int32_t> behaviour_ids_for(Animator* a, Il2CppClass* type, bool first, int32_t source_id) {
    std::vector<int32_t> result;
    if (!a || !type) return result;
    const auto data = data_of(a->controller);
    if (!data) return result;
    const int32_t owner = a->instance_id;
    for (int32_t id : data->behaviour_ids) {
        if (source_id && source_id != id) continue;
        auto* source = fast_object_cast<MonoBehaviour>(find_object(id));
        if (!source || !managed::is_subclass(source->managed_class.load(), type)) continue;
        auto& instances = a->behaviour_instances;
        auto matches = [id](const auto& item) { return item.first == id; };
        auto it = std::find_if(instances.begin(), instances.end(), matches);
        if (it == instances.end()) {
            static Il2CppClass* attr = managed::find_class("UnityEngine", "SharedBetweenAnimatorsAttribute");
            bool shared = false;
            if (attr) managed::for_each_class_attribute(source->managed_class.load(), attr,
                                                        [&](Il2CppObject*) { shared = true; });
            if (shared) {
                result.push_back(id);
                if (first) break;
                continue;
            }
            // The script constructor may re-enter this lookup, replace the controller or destroy the Animator.
            instances.emplace_back(id, 0);
            Object* copy = player::instantiate(source);
            if (find_object(owner) != a || data_ptr_of(a->controller) != data.get()) {
                retire_object(copy);
                return {};
            }
            it = std::find_if(instances.begin(), instances.end(), matches);
            if (it == instances.end() || it->second) {
                retire_object(copy);
                return {};
            }
            if (copy) it->second = copy->instance_id;
        }
        if (find_object(it->second)) {
            result.push_back(it->second);
            if (first) break;
        }
    }
    return result;
}

std::vector<int32_t> behaviour_ids(Animator* a, Il2CppClass* type, bool first) {
    return behaviour_ids_for(a, type, first, 0);
}

bool machine_enter(Animator* a, AnimatorRuntime& rt, int32_t layer, uint32_t path, bool& ran_scripts) {
    const int32_t id = a->instance_id;
    auto live = [&] {
        return find_object(id) == a && a->runtime.get() == &rt &&
               runtime_fast(a, anim_asset_retire_epoch(), true) == &rt;
    };
    for (const auto& binding : rt.data->behaviour_bindings) {
        if (binding.path != path || binding.layer != layer) continue;
        auto* source = fast_object_cast<MonoBehaviour>(find_object(binding.source));
        auto* klass = source ? source->managed_class.load() : nullptr;
        const auto* method = klass ? il2cpp::il2cpp_class_get_method_from_name(klass, "OnStateMachineEnter", 2) : nullptr;
        if (!method || !il2cpp::il2cpp_method_is_instance(method) || managed::takes_byref(method)) continue;
        auto* animator = managed::wrapper_of(a);
        if (!animator || il2cpp::il2cpp_class_from_type(il2cpp::il2cpp_method_get_param(method, 0)) !=
                             il2cpp::il2cpp_object_get_class(animator) ||
            il2cpp::il2cpp_type_get_type(il2cpp::il2cpp_method_get_param(method, 1)) != IL2CPP_TYPE_I4) continue;
        ran_scripts = true;  // Instantiating the behaviour may run a constructor.
        const auto ids = behaviour_ids_for(a, klass, true, binding.source);
        if (!live()) return false;
        if (ids.empty()) continue;
        auto* instance = managed::wrapper_of(find_object(ids.front()));
        if (!instance) continue;
        void* args[] = {animator, &path};
        managed::invoke(method, instance, args, "OnStateMachineEnter");
        if (!live()) return false;
    }
    return true;
}

bool state_info(Animator* a, int32_t layer, bool next, StateInfo* out) {
    std::memset(out, 0, sizeof *out);
    const uint64_t asset_epoch = anim_asset_retire_epoch();
    AnimatorRuntime* rt = runtime_fast(a, asset_epoch);
    if (!rt) return false;
    MachineRuntime* m = machine_rt(*rt, layer);
    const StateMachine* sm = machine_of(*rt, layer);
    if (!m || !sm) return false;
    if (next && !m->in_transition) return false;
    const Playing& p = next ? m->next : m->cur;
    const State* st = state_at(*sm, p.state);
    if (!st) return false;
    bool loop = false;
    const float len = state_length_cached(a, *rt, layer, next ? 1 : 0, p.state, *st,
                                          rt->data->layers[size_t(layer)].motion_set, &loop, asset_epoch);
    out->short_name_hash = int32_t(st->name_hash);
    out->path_hash = int32_t(st->path_hash);
    out->full_path_hash = int32_t(st->full_path_hash);
    out->normalized_time = p.time;
    out->speed = st->speed;
    out->speed_multiplier = state_speed_multiplier(*rt, *st);
    // The machine advances using the unscaled motion length. The public state
    // reports seconds per cycle at the current state speed, even in reverse.
    const float rate = std::fabs(out->speed * out->speed_multiplier);
    out->length = rate == 0 ? std::numeric_limits<float>::infinity() : len / rate;
    out->tag_hash = int32_t(st->tag_hash);
    out->loop = (loop || st->loop) ? 1 : 0;
    return true;
}

bool transition_info(Animator* a, int32_t layer, TransitionInfo* out) {
    std::memset(out, 0, sizeof *out);
    AnimatorRuntime* rt = runtime(a);
    MachineRuntime* m = rt ? machine_rt(*rt, layer) : nullptr;
    if (!m || !m->in_transition) return false;
    out->full_path_hash = int32_t(m->full_path);
    out->user_name_hash = int32_t(m->user_name);
    out->name_hash = int32_t(m->name);
    out->has_fixed_duration = m->fixed ? 1 : 0;
    out->duration = m->duration;
    out->normalized_time = std::clamp(m->progress, 0.0f, 1.0f);
    out->any_state = m->any_state ? 1 : 0;
    out->transition_type = m->any_state ? 1 : 0;
    return true;
}

void clip_weights(Animator* a, int32_t layer, bool next, std::vector<ClipWeight>& out) {
    out.clear();
    const uint64_t asset_epoch = anim_asset_retire_epoch();
    AnimatorRuntime* rt = runtime_fast(a, asset_epoch);
    if (!rt) return;
    MachineRuntime* m = machine_rt(*rt, layer);
    const StateMachine* sm = machine_of(*rt, layer);
    if (!m || !sm || (next && !m->in_transition)) return;
    const Playing& p = next ? m->next : m->cur;
    const State* st = state_at(*sm, p.state);
    if (!st) return;
    float sw = 1.0f;
    if (m->in_transition) {
        const float pr = std::clamp(m->progress, 0.0f, 1.0f);
        sw = next ? pr : 1.0f - pr;
    }
    const BlendTree* tree = st->tree(rt->data->layers[size_t(layer)].motion_set);
    if (!tree || tree->nodes.empty()) return;
    if (tree->nodes[0].children.empty()) {
        if (AnimationClip* c = resolve_clip_fast(a->controller, rt, tree->nodes[0].clip_index, asset_epoch))
            out.push_back({c, sw});
        return;
    }
    std::vector<Leaf> leaves;
    collect_leaves(*rt, *tree, 0, 1.0f, 0, leaves);
    for (const Leaf& l : leaves)
        if (AnimationClip* c = resolve_clip_fast(a->controller, rt, l.clip_index, asset_epoch))
            out.push_back({c, l.weight * sw});
}

void peek_layer_states(const Animator* a, void (*fn)(void* ctx, int32_t layer, int32_t full_path_hash, float time),
                       void* ctx) {
    const AnimatorRuntime* rt = a ? a->runtime.get() : nullptr;
    if (!rt || !rt->data) return;
    for (size_t layer = 0; layer < rt->data->layers.size(); layer++) {
        const uint32_t m = rt->data->layers[layer].state_machine;
        if (m >= rt->machines.size() || m >= rt->data->state_machines.size()) continue;
        const State* st = state_at(rt->data->state_machines[m], rt->machines[m].cur.state);
        if (st) fn(ctx, int32_t(layer), int32_t(st->full_path_hash), rt->machines[m].cur.time);
    }
}

int32_t layer_count(Animator* a) {
    AnimatorRuntime* rt = runtime(a);
    return rt ? int32_t(rt->data->layers.size()) : 0;
}

float layer_weight(Animator* a, int32_t layer) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt || layer < 0 || size_t(layer) >= rt->layer_weights.size()) return 0.0f;
    return rt->layer_weights[size_t(layer)];
}

void set_layer_weight(Animator* a, int32_t layer, float weight) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt || layer <= 0 || size_t(layer) >= rt->layer_weights.size()) return;  // the base layer stays at 1
    if (rt->layer_weights[size_t(layer)] != weight) {
        rt->layer_weights[size_t(layer)] = weight;
        rt->paused.valid = false;
        ++rt->state_version;
    }
}

int32_t layer_index(Animator* a, const std::string& name) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return -1;
    const uint32_t h = crc32(name);
    for (size_t l = 0; l < rt->data->layers.size(); l++) {
        if (rt->data->layers[l].name_hash == h) return int32_t(l);
        auto it = rt->data->names.find(rt->data->layers[l].name_hash);
        if (it != rt->data->names.end() && it->second == name) return int32_t(l);
    }
    return -1;
}

std::string layer_name(Animator* a, int32_t layer) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt || layer < 0 || size_t(layer) >= rt->data->layers.size()) return {};
    auto it = rt->data->names.find(rt->data->layers[size_t(layer)].name_hash);
    return it == rt->data->names.end() ? std::string() : it->second;
}

std::string resolve_hash(Animator* a, int32_t hash) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return {};
    auto it = rt->data->names.find(uint32_t(hash));
    return it == rt->data->names.end() ? std::string() : it->second;
}

namespace {

int32_t param_for(Animator* a, AnimatorRuntime*& rt, int32_t hash, uint32_t want, const char* what) {
    rt = runtime(a);
    if (!rt) return -1;
    const int32_t i = rt->data->parameter_index(uint32_t(hash));
    const bool ok = i >= 0 && (rt->data->parameters[size_t(i)].type == want ||
                               (want == kParamBool && rt->data->parameters[size_t(i)].type == kParamTrigger));
    if (!ok && a->log_warnings) {
        const uint64_t key = (uint64_t(uint32_t(rt->controller_id)) << 32) | uint32_t(hash);
        RLOG_ONCE_KEY("anim", key, "%s: %s: parameter %08x %s in %s", a->name.c_str(), what, uint32_t(hash),
                      i < 0 ? "does not exist" : "has another type", a->controller ? a->controller->name.c_str() : "?");
    }
    return ok ? i : -1;
}

bool curve_controls(Animator* a, AnimatorRuntime& rt, size_t index) {
    const auto* plan = parameter_plan(a, rt);
    return plan && plan->controls(index);
}

}  // namespace

bool parameter_controlled_by_curve(Animator* a, int32_t hash) {
    auto* rt = runtime(a);
    const int32_t i = rt ? rt->data->parameter_index(uint32_t(hash)) : -1;
    return i >= 0 && curve_controls(a, *rt, size_t(i));
}

bool set_float(Animator* a, int32_t hash, float v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamFloat, "SetFloat");
    if (i < 0 || curve_controls(a, *rt, size_t(i))) return false;
    const float prev = rt->fval[size_t(i)];
    rt->fval[size_t(i)] = v;
    if (prev != v) rt->param_version++;
    return true;
}

bool set_int(Animator* a, int32_t hash, int32_t v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamInt, "SetInteger");
    if (i < 0) return false;
    if (rt->ival[size_t(i)] != v) {
        rt->ival[size_t(i)] = v;
        rt->param_version++;
    }
    return true;
}

bool set_bool(Animator* a, int32_t hash, bool v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamBool, "SetBool");
    if (i < 0) return false;
    const uint8_t b = v ? 1 : 0;
    if (rt->bval[size_t(i)] != b) {
        rt->bval[size_t(i)] = b;
        rt->param_version++;
    }
    return true;
}

bool set_trigger(Animator* a, int32_t hash, bool v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamTrigger, v ? "SetTrigger" : "ResetTrigger");
    if (i < 0) return false;
    const uint8_t b = v ? 1 : 0;
    if (rt->bval[size_t(i)] != b) {
        rt->bval[size_t(i)] = b;
        rt->param_version++;
    }
    return true;
}

float get_float(Animator* a, int32_t hash) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return 0;
    if (rt->compiled_plan && !rt->compiled_plan->curve_parameters.empty()) parameter_plan(a, *rt);
    return param_float(*rt, uint32_t(hash));
}

int32_t get_int(Animator* a, int32_t hash) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return 0;
    const int32_t i = rt->data->parameter_index(uint32_t(hash));
    return i >= 0 ? rt->ival[size_t(i)] : 0;
}

bool get_bool(Animator* a, int32_t hash) {
    AnimatorRuntime* rt = runtime(a);
    return rt && param_bool(*rt, uint32_t(hash));
}

void set_float_damp(Animator* a, int32_t hash, float v, float damp_time, float delta_time) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamFloat, "SetFloat");
    if (i < 0 || curve_controls(a, *rt, size_t(i))) return;
    float& cur = rt->fval[size_t(i)];
    const float prev = cur;
    if (damp_time <= 0.0f || delta_time <= 0.0f) {
        cur = v;
    } else {
        // Unity's Animator takes one implicit damping step per SetFloat call.
        const float k = delta_time / (damp_time + delta_time);
        cur += (v - cur) * k;
    }
    if (cur != prev) rt->param_version++;
}

int32_t parameter_count(Animator* a) {
    AnimatorRuntime* rt = runtime(a);
    return rt ? int32_t(rt->data->parameters.size()) : 0;
}

bool parameter_at(Animator* a, int32_t index, uint32_t* hash, uint32_t* type, float* f, int32_t* i, bool* b) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt || index < 0 || size_t(index) >= rt->data->parameters.size()) return false;
    const Parameter& p = rt->data->parameters[size_t(index)];
    *hash = p.hash;
    *type = p.type;
    *f = p.default_float;
    *i = p.default_int;
    *b = p.default_bool;
    return true;
}

bool has_root_motion(Animator* a) {
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return false;
    if (!rt->bound) return a->apply_root_motion || go_has_on_animator_move(a->game_object);
    return rt->root_motion;
}

Quaternion delta_rotation(Animator* a) {
    const AnimatorRuntime* rt = rt_of(a);
    return rt ? rt->delta_rotation : Quaternion{0, 0, 0, 1};
}

Vector3 delta_position(Animator* a) {
    const AnimatorRuntime* rt = rt_of(a);
    return rt ? rt->delta_position : Vector3{0, 0, 0};
}

Vector3 velocity(Animator* a) {
    const AnimatorRuntime* rt = rt_of(a);
    return rt ? rt->velocity : Vector3{0, 0, 0};
}

float playback_time(const Animator* a) { return a ? a->playback_time : -1.0f; }

void set_playback_time(Animator* a, float time) {
    if (!a || !std::isfinite(time)) return;
    a->playback_time = std::max(0.0f, time);
}

void start_playback(Animator* a) {
    if (!a || a->recorder_mode != static_cast<int32_t>(RecorderMode::Offline)) return;
    a->recorder_mode = static_cast<int32_t>(RecorderMode::Playback);
}

void stop_playback(Animator* a) {
    if (!a || a->recorder_mode != static_cast<int32_t>(RecorderMode::Playback)) return;
    a->recorder_mode = static_cast<int32_t>(RecorderMode::Offline);
    a->playback_time = -1.0f;
}

void start_recording(Animator* a, int32_t frame_count) {
    if (!a || frame_count < 0 || a->recorder_mode != static_cast<int32_t>(RecorderMode::Offline)) return;
    a->recorder_mode = static_cast<int32_t>(RecorderMode::Record);
    a->playback_time = -1.0f;
    a->recorder_start_time = -1.0f;
    a->recorder_stop_time = -1.0f;
}

void stop_recording(Animator* a) {
    if (!a || a->recorder_mode != static_cast<int32_t>(RecorderMode::Record)) return;
    a->recorder_mode = static_cast<int32_t>(RecorderMode::Offline);
}

RecorderMode recorder_mode(const Animator* a) {
    return a ? static_cast<RecorderMode>(a->recorder_mode) : RecorderMode::Offline;
}

float recorder_start_time(const Animator* a) { return a ? a->recorder_start_time : -1.0f; }

float recorder_stop_time(const Animator* a) { return a ? a->recorder_stop_time : -1.0f; }

void for_each_saved_asset_id(const Animator* a, void (*visit)(int32_t, void*), void* ctx) {
    if (!a || !visit) return;
    auto visit_rt = [&](const AnimatorRuntime& rt) {
        if (rt.controller_id != 0) visit(rt.controller_id, ctx);
        for (const Slot& p : rt.prebound_defs) {
            if (p.def_obj != 0) visit(p.def_obj, ctx);
        }
        for (size_t i = 0; i < rt.slots.size(); i++) {
            const Slot& s = rt.slots[i];
            if (s.def_obj != 0) visit(s.def_obj, ctx);
            if (i < rt.slot_blends.size()) {
                const SlotBlend& sb = rt.slot_blends[i];
                if (s.out_stamp != 0 && sb.out_obj != 0) visit(sb.out_obj, ctx);
                if (sb.hold_valid && sb.hold_obj != 0) visit(sb.hold_obj, ctx);
                if (sb.has_wrote && sb.wrote_obj != 0) visit(sb.wrote_obj, ctx);
            }
        }
    };
    auto visit_tl = [&](const TimelineRuntime& tl) {
        visit_rt(tl.rt);
        for (const auto& layer : tl.layers)
            for (const TimelineSample& smp : layer)
                if (smp.clip_id != 0) visit(smp.clip_id, ctx);
    };
    if (a->runtime) visit_rt(*a->runtime);
    if (a->timeline) visit_tl(*a->timeline);
}

bool parallel_anim_enabled() {
    if (parallel_anim_override >= 0) return parallel_anim_override != 0;
    static const bool enabled = env_switch("RADICAL_PARALLEL_ANIM", true);
    return enabled;
}

void set_parallel_anim_for_test(int mode) { parallel_anim_override = mode; }
size_t parallel_anim_jobs_for_test() { return last_parallel_jobs; }
size_t parallel_anim_commits_for_test() { return last_parallel_commits; }
uint64_t parallel_anim_dirty_slot_commits_for_test() { return g_dirty_slot_commits; }
uint64_t parallel_anim_dirty_slot_bails_for_test() { return g_dirty_slot_bails; }
uint64_t parallel_anim_arena_reallocs_for_test() { return g_frame_arena_reallocs; }

void set_skip_unchanged_for_test(int override_mode) { g_skip_unchanged_override = override_mode; }

void set_write_eps_for_test(float eps) { g_write_eps_override = eps; }

SkipWriteStats skip_write_stats() { return g_skip_stats; }

void reset_skip_write_stats() { g_skip_stats = {}; }

CullingCacheStats culling_cache_stats() { return g_culling_stats; }

void reset_culling_cache_stats() { g_culling_stats = {}; }

void log_skip_write_summary() {
    const uint64_t total_slots = g_skip_stats.whole_skipped_slots + g_skip_stats.slot_skipped + g_skip_stats.slot_written;
    if (total_slots == 0) return;
    const uint64_t total_skipped = g_skip_stats.whole_skipped_slots + g_skip_stats.slot_skipped;
    const double pct = 100.0 * double(total_skipped) / double(total_slots);
    RLOG("anim", "write-skip: %llu/%llu slots skipped (%.1f%%: %llu whole-anim across %llu evals + %llu per-slot, %llu written)",
         (unsigned long long)total_skipped, (unsigned long long)total_slots, pct,
         (unsigned long long)g_skip_stats.whole_skipped_slots,
         (unsigned long long)g_skip_stats.whole_skipped_animators,
         (unsigned long long)g_skip_stats.slot_skipped, (unsigned long long)g_skip_stats.slot_written);
}

void set_event_observer_for_test(EventObserver observer) { g_event_observer = observer; }

namespace {

void add_streamed_cursor_bytes(const ClipData::StreamedCursor& cur, HeapBytes& h) {
    h.add(vector_heap_bytes(cur.offsets));
    h.add(vector_heap_bytes(cur.chunks));
    h.add(vector_heap_bytes(cur.coeffs));
}

void add_compiled_plan_bytes(const CompiledControllerBindings& p, HeapBytes& h) {
    h.add(sizeof(CompiledControllerBindings));
    h.add(vector_heap_bytes(p.chain_sigs));
    h.add(vector_heap_bytes(p.clip_sigs));
    h.add(vector_heap_bytes(p.resolved_clips));
    h.add(vector_heap_bytes(p.clip_index_to_unique));
    for (const auto& v : p.clip_index_to_unique) h.add(vector_heap_bytes(v));
    h.add(vector_heap_bytes(p.unique));
    h.add(vector_heap_bytes(p.curve_parameters));
    h.add(vector_heap_bytes(p.unique_paths));
    h.add(vector_heap_bytes(p.unresolved_scripts));
    h.add(unordered_heap_bytes(p.clip_to_unique));
    for (const auto& kv : p.clip_to_unique) h.add(vector_heap_bytes(kv.second));
}

void add_param_curve_plan_bytes(const ParameterCurvePlan& p, HeapBytes& h) {
    h.add(sizeof(ParameterCurvePlan));
    h.add(vector_heap_bytes(p.chain_sigs));
    h.add(vector_heap_bytes(p.clip_sigs));
    h.add(vector_heap_bytes(p.curve_parameters));
}

void add_bind_cache_bytes(const AnimatorBindCache& bc, std::unordered_set<const void*>& seen_shared, HeapBytes& h,
                          MemoryStats* breakdown) {
    h.add(sizeof(AnimatorBindCache));
    h.add(vector_heap_bytes(bc.slots));
    h.add(vector_heap_bytes(bc.non_skippable_slots));
    h.add(vector_heap_bytes(bc.compiled_unique_slots));
    h.add(vector_heap_bytes(bc.renderers));
    h.add(vector_heap_bytes(bc.path_snapshot));
    h.add(vector_heap_bytes(bc.child_names));
    if (bc.plan && seen_shared.insert(bc.plan.get()).second) {
        HeapBytes ph;
        add_compiled_plan_bytes(*bc.plan, ph);
        h.add(ph);
        if (breakdown) {
            breakdown->controller_plans.add(ph);
            ++breakdown->controller_plan_count;
        }
    }
}

void add_animator_runtime_fields(const AnimatorRuntime& rt, std::unordered_set<const void*>* seen_shared, HeapBytes& h,
                                 MemoryStats* breakdown) {
    h.add(vector_heap_bytes(rt.machines));
    for (const MachineRuntime& m : rt.machines) h.add(vector_heap_bytes(m.dropped));
    h.add(vector_heap_bytes(rt.layer_weights));
    h.add(vector_heap_bytes(rt.fval));
    h.add(vector_heap_bytes(rt.ival));
    h.add(vector_heap_bytes(rt.bval));
    h.add(vector_heap_bytes(rt.fired_triggers));
    h.add(vector_heap_bytes(rt.layer_len_cache));
    for (const auto& lc : rt.layer_len_cache) {
        for (const auto& sl : lc.slot) {
            h.add(vector_heap_bytes(sl.bt_raw_clips));
            h.add(vector_heap_bytes(sl.bt_params));
            h.add(vector_heap_bytes(sl.bt_leaves));
        }
    }
    h.add(vector_heap_bytes(rt.clip_cursors));
    for (const auto& cur : rt.clip_cursors) add_streamed_cursor_bytes(cur, h);
    h.add(vector_heap_bytes(rt.prebound_defs));
    h.add(vector_heap_bytes(rt.slots));
    h.add(vector_heap_bytes(rt.slot_blends));
    if (seen_shared) {
        if (rt.compiled_plan && seen_shared->insert(rt.compiled_plan.get()).second) {
            HeapBytes ph;
            add_compiled_plan_bytes(*rt.compiled_plan, ph);
            h.add(ph);
            if (breakdown) {
                breakdown->controller_plans.add(ph);
                ++breakdown->controller_plan_count;
            }
        }
        if (rt.bind_cache_ref && seen_shared->insert(rt.bind_cache_ref.get()).second) {
            HeapBytes bh;
            add_bind_cache_bytes(*rt.bind_cache_ref, *seen_shared, bh, breakdown);
            h.add(bh);
            if (breakdown) {
                breakdown->bind_caches.add(bh);
                ++breakdown->bind_cache_count;
            }
        }
    }
    h.add(vector_heap_bytes(rt.compiled_unique_slots));
    h.add(unordered_heap_bytes(rt.clip_slots));
    for (const auto& kv : rt.clip_slots) h.add(vector_heap_bytes(kv.second));
    h.add(unordered_heap_bytes(rt.fast_clip_maps));
    for (const auto& kv : rt.fast_clip_maps) {
        const auto& fm = kv.second;
        h.add(vector_heap_bytes(fm.root_first_curves));
        h.add(vector_heap_bytes(fm.binds));
        h.add(vector_heap_bytes(fm.const_binds));
        h.add(vector_heap_bytes(fm.const_rot_binds));
        h.add(vector_heap_bytes(fm.const_vec3_binds));
        h.add(vector_heap_bytes(fm.const_f1_binds));
        h.add(vector_heap_bytes(fm.dyn_binds));
    }
    h.add(vector_heap_bytes(rt.clip_cache));
    h.add(unordered_heap_bytes(rt.root_clips));
    h.add(vector_heap_bytes(rt.slot_keys.table));
    h.add(vector_heap_bytes(rt.path_snapshot));
    h.add(unordered_heap_bytes(rt.paths));
    h.add(vector_heap_bytes(rt.renderers));
    h.add(vector_heap_bytes(rt.renderer_ptrs));
    h.add(vector_heap_bytes(rt.renderer_bounds));
    h.add(vector_heap_bytes(rt.multi_pose.machines));
    h.add(vector_heap_bytes(rt.multi_pose.layer_weights));
    h.add(vector_heap_bytes(rt.non_skippable_slots));
}

}  // namespace

void add_animator_memory(const Animator* a, std::unordered_set<const void*>& seen_shared, HeapBytes& out,
                         MemoryStats* breakdown) {
    if (!a) return;
    out.add(vector_heap_bytes(a->behaviour_instances));
    if (a->runtime && seen_shared.insert(a->runtime.get()).second) {
        HeapBytes rh;
        rh.add(sizeof(AnimatorRuntime));
        add_animator_runtime_fields(*a->runtime, &seen_shared, rh, breakdown);
        out.add(rh);
        if (breakdown) {
            breakdown->runtimes.add(rh);
            ++breakdown->runtime_count;
        }
    }
    if (a->bind_cache && seen_shared.insert(a->bind_cache.get()).second) {
        HeapBytes bh;
        add_bind_cache_bytes(*a->bind_cache, seen_shared, bh, breakdown);
        out.add(bh);
        if (breakdown) {
            breakdown->bind_caches.add(bh);
            ++breakdown->bind_cache_count;
        }
    }
    if (a->timeline && seen_shared.insert(a->timeline.get()).second) {
        HeapBytes th;
        const TimelineRuntime& tl = *a->timeline;
        th.add(sizeof(TimelineRuntime));
        add_animator_runtime_fields(tl.rt, &seen_shared, th, breakdown);
        th.add(vector_heap_bytes(tl.layers));
        for (const auto& layer : tl.layers) th.add(vector_heap_bytes(layer));
        th.add(unordered_heap_bytes(tl.legacy_clip_versions));
        th.add(vector_heap_bytes(tl.pending_prune_spec.surviving_track_ids));
        th.add(vector_heap_bytes(tl.pending_prune_spec.surviving_clips));
        out.add(th);
        if (breakdown) {
            breakdown->timelines.add(th);
            ++breakdown->timeline_count;
        }
    }
}

void add_controller_plan_memory(const RuntimeAnimatorController* ctrl, std::unordered_set<const void*>& seen_shared,
                                HeapBytes& out, MemoryStats* breakdown) {
    if (!ctrl) return;
    if (ctrl->binding_plan && seen_shared.insert(ctrl->binding_plan.get()).second) {
        HeapBytes ph;
        add_compiled_plan_bytes(*ctrl->binding_plan, ph);
        out.add(ph);
        if (breakdown) {
            breakdown->controller_plans.add(ph);
            ++breakdown->controller_plan_count;
        }
    }
    if (ctrl->param_curve_plan && seen_shared.insert(ctrl->param_curve_plan.get()).second) {
        HeapBytes ph;
        add_param_curve_plan_bytes(*ctrl->param_curve_plan, ph);
        out.add(ph);
        if (breakdown) breakdown->controller_plans.add(ph);
    }
}

HeapBytes pool_memory_bytes() {
    HeapBytes h;
    const auto& rpool = runtime_pool();
    h.add(vector_heap_bytes(rpool));
    for (const auto& rt : rpool) {
        if (!rt) continue;
        h.add(sizeof(AnimatorRuntime));
        add_animator_runtime_fields(*rt, nullptr, h, nullptr);
    }
    const auto& spool = eval_scratch_pool();
    h.add(vector_heap_bytes(spool));
    for (const auto& sc : spool) {
        if (!sc) continue;
        h.add(sizeof(EvalScratch));
        h.add(vector_heap_bytes(sc->stepped));
        h.add(vector_heap_bytes(sc->motions.list));
        h.add(vector_heap_bytes(sc->leaves));
        h.add(vector_heap_bytes(sc->values));
        h.add(vector_heap_bytes(sc->ref_values));
        h.add(vector_heap_bytes(sc->events));
        h.add(vector_heap_bytes(sc->touched));
        h.add(vector_heap_bytes(sc->applied_scripts));
        h.add(vector_heap_bytes(sc->receivers));
        h.add(vector_heap_bytes(sc->previous_slots));
    }
    return h;
}

}  // namespace radical::anim

void radical::Animator::ensure_initialized() { anim::Animator_ensure_initialized(this); }

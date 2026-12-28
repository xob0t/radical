// The Animator's state machines: parameters and conditions, the motions a state weighs (blend trees), Entry and
// the default state, transitions (exit time, conditions, Any State, interruption) and each layer's step
// (animation/animator_internal.h).
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "animation/animation.h"
#include "animation/animator_internal.h"
#include "animation/data.h"
#include "core/det_math.h"
#include "core/log.h"
#include "core/object.h"

namespace radical::anim {

namespace {

// ---- parameters ----

bool condition_holds(const AnimatorRuntime& rt, const Condition& c, float nt) {
    if (c.mode == kExitTime) return nt >= c.exit_time;
    const int32_t idx = resolve_param_index(*rt.data, c.param, c.param_index);
    switch (c.mode) {
        case kIf: return param_bool_at(rt, idx);
        case kIfNot: return !param_bool_at(rt, idx);
        case kGreater: return param_float_at(rt, idx) > c.threshold;
        case kLess: return param_float_at(rt, idx) < c.threshold;
        case kEquals: return param_float_at(rt, idx) == c.threshold;
        case kNotEqual: return param_float_at(rt, idx) != c.threshold;
        default: return false;
    }
}

bool conditions_hold(const AnimatorRuntime& rt, const std::vector<Condition>& cs, float nt) {
    for (const Condition& c : cs)
        if (!condition_holds(rt, c, nt)) return false;
    return true;
}

// A transition consumes the triggers its conditions test. The reset waits until every layer has been stepped
// (flush_triggers), so a trigger that several layers test fires in each of them.
void consume_triggers(AnimatorRuntime& rt, const std::vector<Condition>& cs) {
    for (const Condition& c : cs) {
        if (c.mode != kIf) continue;
        const int32_t i = resolve_param_index(*rt.data, c.param, c.param_index);
        if (i >= 0 && rt.data->parameters[size_t(i)].type == kParamTrigger) rt.fired_triggers.push_back(i);
    }
}

}  // namespace

// ---- states and motions ----

const StateMachine* machine_of(const AnimatorRuntime& rt, int32_t layer) {
    if (layer < 0 || size_t(layer) >= rt.data->layers.size()) return nullptr;
    const uint32_t m = rt.data->layers[size_t(layer)].state_machine;
    return m < rt.data->state_machines.size() ? &rt.data->state_machines[m] : nullptr;
}

MachineRuntime* machine_rt(AnimatorRuntime& rt, int32_t layer) {
    if (layer < 0 || size_t(layer) >= rt.data->layers.size()) return nullptr;
    const uint32_t m = rt.data->layers[size_t(layer)].state_machine;
    return m < rt.machines.size() ? &rt.machines[m] : nullptr;
}

namespace {

void blend_weights_1d(const AnimatorRuntime& rt, const BlendNode& n, float* w, size_t k) {
    for (size_t i = 0; i < k; i++) w[i] = 0.0f;
    if (!k) return;
    const float v = param_float_at(rt, resolve_param_index(*rt.data, n.param_x, n.param_x_index));
    const std::vector<float>& t = n.thresholds;
    if (t.size() != k) {
        w[0] = 1.0f;
        return;
    }
    if (v <= t[0]) {
        w[0] = 1.0f;
        return;
    }
    if (v >= t[k - 1]) {
        w[k - 1] = 1.0f;
        return;
    }
    for (size_t i = 0; i + 1 < k; i++) {
        if (v >= t[i] && v <= t[i + 1]) {
            const float span = t[i + 1] - t[i];
            const float f = span > 0.0f ? (v - t[i]) / span : 0.0f;
            w[i] = 1.0f - f;
            w[i + 1] = f;
            return;
        }
    }
    w[0] = 1.0f;
}

// 2D Simple Directional: the two motions whose directions bracket the input's, plus the one at the centre.
void blend_weights_simple_2d(const AnimatorRuntime& rt, const BlendNode& n, float* w, size_t k) {
    for (size_t i = 0; i < k; i++) w[i] = 0.0f;
    if (!k || n.positions.size() != k) {
        if (k) w[0] = 1.0f;
        return;
    }
    const float px = param_float_at(rt, resolve_param_index(*rt.data, n.param_x, n.param_x_index));
    const float py = param_float_at(rt, resolve_param_index(*rt.data, n.param_y, n.param_y_index));
    const bool has_precomputed = (n.simple2d_center != -2 && n.simple2d_angles.size() == k);
    int32_t center = has_precomputed ? n.simple2d_center : -1;
    if (!has_precomputed) {
        for (size_t i = 0; i < k; i++)
            if (std::fabs(n.positions[i].x) < 1e-5f && std::fabs(n.positions[i].y) < 1e-5f) center = int32_t(i);
    }
    const float plen = std::sqrt(px * px + py * py);
    if (plen < 1e-5f) {
        if (center >= 0) w[size_t(center)] = 1.0f;
        else
            for (size_t i = 0; i < k; i++) w[i] = 1.0f / float(k);
        return;
    }
    const float pa = detmath::atan2(py, px);
    // The children just before and just after the input's angle (counter-clockwise).
    int32_t a = -1, b = -1;
    float best_a = FLT_MAX, best_b = FLT_MAX;
    const float* pre_angles = has_precomputed ? n.simple2d_angles.data() : nullptr;
    for (size_t i = 0; i < k; i++) {
        if (int32_t(i) == center) continue;
        const float ca = pre_angles ? pre_angles[i] : detmath::atan2(n.positions[i].y, n.positions[i].x);
        float before = pa - ca;
        while (before < 0) before += 6.2831853f;
        while (before >= 6.2831853f) before -= 6.2831853f;
        float after = ca - pa;
        while (after < 0) after += 6.2831853f;
        while (after >= 6.2831853f) after -= 6.2831853f;
        if (before < best_a) best_a = before, a = int32_t(i);
        if (after < best_b) best_b = after, b = int32_t(i);
    }
    if (a < 0) {
        if (center >= 0) w[size_t(center)] = 1.0f;
        return;
    }
    const Vector2 va = n.positions[size_t(a)], vb = n.positions[size_t(b)];
    float wa = 0, wb = 0;
    const float det = va.x * vb.y - va.y * vb.x;
    if (a == b || std::fabs(det) < 1e-6f) {
        // One direction (or two opposite ones): project onto the nearest.
        const float len2 = va.x * va.x + va.y * va.y;
        wa = len2 > 0 ? std::max(0.0f, (px * va.x + py * va.y) / len2) : 0.0f;
    } else {
        wa = (px * vb.y - py * vb.x) / det;
        wb = (va.x * py - va.y * px) / det;
        wa = std::max(0.0f, wa);
        wb = std::max(0.0f, wb);
    }
    float s = wa + wb;
    if (s > 1.0f || center < 0) {
        if (s <= 0) wa = 1.0f, s = 1.0f;
        wa /= s;
        wb /= s;
        s = 1.0f;
    }
    w[size_t(a)] += wa;
    if (b >= 0 && b != a) w[size_t(b)] += wb;
    if (center >= 0) w[size_t(center)] += 1.0f - s;
}

float radius(Vector2 v) { return std::sqrt(v.x * v.x + v.y * v.y); }

float signed_angle(Vector2 a, float ra, Vector2 b, float rb) {
    const float scale = ra * rb;
    if (scale == 0.0f) return 0.0f;
    const float cosine = (a.x * b.x + a.y * b.y) / scale;
    const float angle = detmath::acos(std::clamp(cosine, -1.0f, 1.0f));
    return a.x * b.y < a.y * b.x ? -angle : angle;
}

// Position-only trees have no baked neighbor table. Reconstruct a band for each distinct pair.
BlendBand make_band(Vector2 a, float ra, Vector2 b, uint32_t j, bool directional) {
    if (directional) {
        const float rb = radius(b);
        const float inv = ra + rb > 0 ? 2.0f / (ra + rb) : 0.0f;
        return {j, {signed_angle(a, ra, b, rb), (rb - ra) * inv}, inv};
    }
    const Vector2 d{b.x - a.x, b.y - a.y};
    const float d2 = d.x * d.x + d.y * d.y;
    return {j, d, d2 > 0 ? 1.0f / d2 : 0.0f};
}

// Gradient bands: each neighbor limits this child's influence by the input's projection onto the
// segment between them. Take the tightest limit, clamp at zero, then normalize across children.
void blend_weights_freeform(const AnimatorRuntime& rt, const BlendNode& n, float* w, size_t k) {
    if (!k || n.positions.size() != k) {
        std::fill_n(w, k, 0.0f);
        if (k) w[0] = 1.0f;
        return;
    }
    const Vector2 p{param_float_at(rt, resolve_param_index(*rt.data, n.param_x, n.param_x_index)),
                    param_float_at(rt, resolve_param_index(*rt.data, n.param_y, n.param_y_index))};
    const bool directional = n.type == kBlendFreeformDirectional2D;
    const float r = directional ? radius(p) : 0.0f;
    const bool baked = n.freeform.size() == k;
    float sum = 0;
    for (size_t i = 0; i < k; i++) {
        const Vector2 a = n.positions[i];
        // At rest there is no input direction. Cartesian still evaluates its baked projections at a knot.
        if (directional && r == 0 && a.x == 0 && a.y == 0) {
            std::fill_n(w, k, 0.0f);
            w[i] = 1.0f;
            return;
        }
        const FreeformChild* child = baked ? &n.freeform[i] : nullptr;
        const float ra = child ? child->radius : (directional ? radius(a) : 0.0f);
        const float angle = directional ? signed_angle(a, ra, p, r) : 0.0f;
        float weight = 1.0f - std::fabs(angle) / 3.14159265f;
        const size_t count = child ? child->bands.size() : k;
        for (size_t j = 0; j < count && weight > 0; ++j) {
            if (!child && i == j) continue;
            const BlendBand band = child ? child->bands[j] : make_band(a, ra, n.positions[j], uint32_t(j), directional);
            if (!(band.inverse > 0) || !std::isfinite(band.inverse)) continue;
            Vector2 d = band.delta;
            float projection;
            if (directional) {
                // In polar space the origin takes the input direction, on either end of the band.
                const Vector2 b = n.positions[band.neighbor];
                if (ra == 0) d.x = signed_angle(p, r, b, baked ? n.freeform[band.neighbor].radius : radius(b));
                else if (b.x == 0 && b.y == 0) d.x = angle;
                const float d2 = d.x * d.x + d.y * d.y;
                if (d2 == 0) continue;
                projection = (angle * d.x + (r - ra) * band.inverse * d.y) / d2;
            } else {
                projection = ((p.x - a.x) * d.x + (p.y - a.y) * d.y) * band.inverse;
            }
            weight = std::min(weight, 1.0f - projection);
        }
        w[i] = std::max(0.0f, weight);
        sum += w[i];
    }
    if (sum == 0) {
        w[0] = 1.0f;
        return;
    }
    const float inv = 1.0f / sum;
    for (size_t i = 0; i < k; i++) w[i] *= inv;
}

}  // namespace

void collect_leaves(const AnimatorRuntime& rt, const BlendTree& tree, uint32_t node, float weight, int depth,
                    std::vector<Leaf>& out) {
    if (node >= tree.nodes.size() || depth > 16 || weight <= 0.0f) return;
    const BlendNode& n = tree.nodes[node];
    if (n.children.empty()) {
        // m_Duration stores the reciprocal child playback rate. A missing value
        // leaves the original clip duration intact.
        out.push_back({n.clip_index, weight, n.cycle_offset, n.duration != 0 ? n.duration : 1.0f});
        return;
    }
    const size_t k = n.children.size();
    float w_stack[16];
    std::vector<float> w_heap;
    float* w = w_stack;
    if (k > 16) {
        w_heap.resize(k);
        w = w_heap.data();
    }
    switch (n.type) {
        case kBlend1D: blend_weights_1d(rt, n, w, k); break;
        case kBlendSimpleDirectional2D: blend_weights_simple_2d(rt, n, w, k); break;
        case kBlendFreeformDirectional2D:
        case kBlendFreeformCartesian2D: blend_weights_freeform(rt, n, w, k); break;
        case kBlendDirect:
            for (size_t i = 0; i < k; i++) w[i] = 0.0f;
            for (size_t i = 0; i < k && i < n.direct_params.size(); i++)
                w[i] = param_float(rt, n.direct_params[i]);
            break;
        default: {
            const float inv = k ? 1.0f / float(k) : 0.0f;
            for (size_t i = 0; i < k; i++) w[i] = inv;
            break;
        }
    }
    for (size_t i = 0; i < k; i++) collect_leaves(rt, tree, n.children[i], weight * w[i], depth + 1, out);
}


AnimationClip* resolve_clip_fast(const RuntimeAnimatorController* ctrl, AnimatorRuntime* rt, uint32_t clip_index,
                                 uint64_t asset_epoch) {
    if (!ctrl) return nullptr;
    if (ctrl->data && ctrl->overrides.empty()) {
        if (clip_index >= ctrl->clips.size()) return nullptr;
        AnimationClip* raw = ctrl->clips[clip_index];
        if (!raw) return nullptr;
        if (rt) {
            if (asset_epoch == 0) asset_epoch = anim_asset_retire_epoch();
            if (clip_index < rt->clip_cache.size()) {
                const auto& ce = rt->clip_cache[clip_index];
                if (ce.clip == raw && ce.epoch == asset_epoch)
                    return (!raw->destroyed && !raw->destroying) ? raw : nullptr;
            }
            if (object_from_ptr(reinterpret_cast<intptr_t>(raw))) {
                if (rt->clip_cache.size() <= clip_index) rt->clip_cache.resize(ctrl->clips.size());
                rt->clip_cache[clip_index] = {raw, asset_epoch};
                return raw;
            }
            return nullptr;
        }
    } else if (const CompiledControllerBindings* plan = ctrl->binding_plan.get()) {
        if (asset_epoch == 0) asset_epoch = anim_asset_retire_epoch();
        if (plan->is_override && plan->anim_asset_epoch == asset_epoch && plan->chain_sigs.size() == 2 &&
            plan->chain_sigs[0].ctrl == ctrl &&
            ctrl->overrides.version() == plan->chain_sigs[0].override_version &&
            ctrl->base_controller == plan->chain_sigs[1].ctrl && plan->owner == ctrl->base_controller &&
            plan->owner->overrides.empty() && clip_index < plan->resolved_clips.size() &&
            clip_index < plan->owner->clips.size() &&
            plan->owner->clips[clip_index] == plan->clip_sigs[clip_index].base_raw_clip) {
            return plan->resolved_clips[clip_index];
        }
    }
    return ctrl->resolve_clip(clip_index);
}

namespace {

// Main-thread reusable scratch vector for BlendTree leaf collection outside evaluate()
// (avoids thread_local on MinGW/vitasdk and avoids heap allocation on state_info cache misses).
struct StateInfoLeavesLease {
    std::vector<Leaf> local;
    std::vector<Leaf>& vec;
    bool leased;

    StateInfoLeavesLease() : vec(acquire(leased, local)) { vec.clear(); }
    ~StateInfoLeavesLease() {
        vec.clear();
        if (leased) main_busy() = false;
    }
    StateInfoLeavesLease(const StateInfoLeavesLease&) = delete;
    StateInfoLeavesLease& operator=(const StateInfoLeavesLease&) = delete;

private:
    static bool& main_busy() {
        static bool busy = false;
        return busy;
    }
    static std::vector<Leaf>& main_buf() {
        static auto* buf = new std::vector<Leaf>();
        return *buf;
    }
    static std::vector<Leaf>& acquire(bool& out_leased, std::vector<Leaf>& fallback) {
        if (!profile::main_thread_set() || profile::on_main()) {
            bool& busy = main_busy();
            if (!busy) {
                busy = true;
                out_leased = true;
                return main_buf();
            }
        }
        out_leased = false;
        return fallback;
    }
};

}  // namespace

// A state's length in seconds at speed 1: its clip's, or the weighted lengths of its blend tree's clips. Clips of
// length 0 (one pose) count as 1 s, so normalized time still runs.
float state_length(const Animator* a, const AnimatorRuntime& rt, const State& st, uint32_t motion_set,
                   bool* loop, uint64_t asset_epoch, std::vector<Leaf>* leaves_scratch,
                   AnimatorRuntime* rt_mut) {
    const BlendTree* t = st.tree(motion_set);
    if (!t || t->nodes.empty()) {
        if (loop) *loop = false;
        return 1.0f;
    }
    if (t->nodes[0].children.empty()) {
        AnimationClip* c = a->controller ? resolve_clip_fast(a->controller, rt_mut, t->nodes[0].clip_index, asset_epoch)
                                         : nullptr;
        if (loop) *loop = c ? c->loop_time : false;
        return (c && c->length > 1e-6f) ? c->length : 1.0f;
    }
    std::vector<Leaf> local_leaves;
    std::vector<Leaf>& leaves = leaves_scratch ? *leaves_scratch : local_leaves;
    leaves.clear();
    collect_leaves(rt, *t, 0, 1.0f, 0, leaves);
    float len = 0, wsum = 0;
    bool any_loop = false;
    for (const Leaf& l : leaves) {
        AnimationClip* c =
            a->controller ? resolve_clip_fast(a->controller, rt_mut, l.clip_index, asset_epoch) : nullptr;
        if (!c) continue;
        len += l.weight * (c->length * std::fabs(l.duration_scale));
        wsum += l.weight;
        any_loop = any_loop || c->loop_time;
    }
    if (loop) *loop = any_loop;
    if (wsum > 0) len /= wsum;
    return len > 1e-6f ? len : 1.0f;
}

namespace {

void add_tree_param(const AnimatorRuntime& rt, int32_t idx,
                    std::vector<AnimatorRuntime::StateLengthCacheEntry::CachedParam>& out) {
    if (idx < 0) return;
    for (const auto& p : out)
        if (p.index == idx) return;
    out.push_back({idx, param_float_at(rt, idx)});
}

void collect_tree_params(const AnimatorRuntime& rt, const BlendTree& tree, uint32_t node, int depth,
                         std::vector<AnimatorRuntime::StateLengthCacheEntry::CachedParam>& out) {
    if (node >= tree.nodes.size() || depth > 16) return;
    const BlendNode& n = tree.nodes[node];
    if (n.children.empty()) return;
    switch (n.type) {
        case kBlend1D:
            add_tree_param(rt, resolve_param_index(*rt.data, n.param_x, n.param_x_index), out);
            break;
        case kBlendSimpleDirectional2D:
        case kBlendFreeformDirectional2D:
        case kBlendFreeformCartesian2D:
            add_tree_param(rt, resolve_param_index(*rt.data, n.param_x, n.param_x_index), out);
            add_tree_param(rt, resolve_param_index(*rt.data, n.param_y, n.param_y_index), out);
            break;
        case kBlendDirect:
            for (size_t i = 0; i < n.children.size() && i < n.direct_params.size(); i++)
                add_tree_param(rt, rt.data->parameter_index(n.direct_params[i]), out);
            break;
        default: break;
    }
    for (uint32_t ch : n.children) collect_tree_params(rt, tree, ch, depth + 1, out);
}

bool bt_params_match(const AnimatorRuntime& rt,
                     const std::vector<AnimatorRuntime::StateLengthCacheEntry::CachedParam>& params) {
    for (const auto& cp : params) {
        if (param_float_at(rt, cp.index) != cp.value) return false;
    }
    return true;
}

float length_from_leaves(const Animator* a, AnimatorRuntime* rt_mut, const std::vector<Leaf>& leaves,
                         bool* loop, uint64_t asset_epoch) {
    float len = 0, wsum = 0;
    bool any_loop = false;
    for (const Leaf& l : leaves) {
        AnimationClip* c =
            a->controller ? resolve_clip_fast(a->controller, rt_mut, l.clip_index, asset_epoch) : nullptr;
        if (!c) continue;
        len += l.weight * (c->length * std::fabs(l.duration_scale));
        wsum += l.weight;
        any_loop = any_loop || c->loop_time;
    }
    if (loop) *loop = any_loop;
    if (wsum > 0) len /= wsum;
    return len > 1e-6f ? len : 1.0f;
}

}  // namespace

float state_length_cached(const Animator* a, AnimatorRuntime& rt, int32_t layer, int slot_idx, int32_t state_idx,
                          const State& st, uint32_t motion_set, bool* loop, uint64_t asset_epoch,
                          std::vector<Leaf>* leaves_scratch) {
    if (asset_epoch == 0) asset_epoch = anim_asset_retire_epoch();
    const RuntimeAnimatorController* ctrl = a ? a->controller : nullptr;
    const bool cacheable =
        slot_idx >= 0 && slot_idx < 2 && layer >= 0 && size_t(layer) < rt.layer_len_cache.size() && ctrl &&
        ((ctrl->data && ctrl->overrides.empty()) ||
         (!ctrl->data && ctrl->base_controller && ctrl->base_controller->data &&
          ctrl->base_controller->overrides.empty()));
    if (cacheable) {
        const RuntimeAnimatorController* owner = ctrl->data ? ctrl : ctrl->base_controller;
        const uint64_t ov_ver = ctrl->overrides.version();
        AnimatorRuntime::StateLengthCacheEntry& e = rt.layer_len_cache[size_t(layer)].slot[slot_idx];
        const bool meta_match = e.state == state_idx && e.controller == ctrl &&
                                e.base_controller == ctrl->base_controller && e.override_version == ov_ver &&
                                e.asset_epoch == asset_epoch;
        if (meta_match) {
            const bool params_ok = !e.is_blend_tree || e.param_version == rt.param_version ||
                                   bt_params_match(rt, e.bt_params);
            if (params_ok) {
                bool clips_match = true;
                if (e.is_blend_tree) {
                    for (const auto& [cidx, raw] : e.bt_raw_clips) {
                        const AnimationClip* cur = cidx < owner->clips.size() ? owner->clips[cidx] : nullptr;
                        if (cur != raw) {
                            clips_match = false;
                            break;
                        }
                    }
                } else if (e.single_clip_index != 0xffffffffu) {
                    const AnimationClip* cur =
                        e.single_clip_index < owner->clips.size() ? owner->clips[e.single_clip_index] : nullptr;
                    if (cur != e.single_base_raw_clip) clips_match = false;
                }
                if (clips_match) {
                    e.param_version = rt.param_version;
                    if (loop) *loop = e.clip_loop;
                    return e.length;
                }
            }
        }
        const BlendTree* t = st.tree(motion_set);
        const bool is_bt = t && !t->nodes.empty() && !t->nodes[0].children.empty();
        bool clip_loop = false;
        float len = 1.0f;
        if (is_bt) {
            e.bt_leaves.clear();
            collect_leaves(rt, *t, 0, 1.0f, 0, e.bt_leaves);
            len = length_from_leaves(a, &rt, e.bt_leaves, &clip_loop, asset_epoch);
            e.bt_leaves_valid = true;
            if (meta_match && e.is_blend_tree) {
                for (auto& cp : e.bt_params) cp.value = param_float_at(rt, cp.index);
            } else {
                e.bt_params.clear();
                collect_tree_params(rt, *t, 0, 0, e.bt_params);
            }
        } else {
            e.bt_leaves_valid = false;
            e.bt_leaves.clear();
            e.bt_params.clear();
            len = state_length(a, rt, st, motion_set, &clip_loop, asset_epoch, leaves_scratch, &rt);
        }
        const bool keep_bt_raw = meta_match && is_bt && e.is_blend_tree;
        e.state = state_idx;
        e.controller = ctrl;
        e.base_controller = ctrl->base_controller;
        e.override_version = ov_ver;
        e.asset_epoch = asset_epoch;
        e.param_version = rt.param_version;
        e.length = len;
        e.clip_loop = clip_loop;
        e.is_blend_tree = is_bt;
        if (!is_bt && t && !t->nodes.empty()) {
            e.bt_raw_clips.clear();
            e.single_clip_index = t->nodes[0].clip_index;
            e.single_base_raw_clip =
                e.single_clip_index < owner->clips.size() ? owner->clips[e.single_clip_index] : nullptr;
        } else {
            e.single_clip_index = 0xffffffffu;
            e.single_base_raw_clip = nullptr;
            if (is_bt && t && !keep_bt_raw) {
                e.bt_raw_clips.clear();
                for (const auto& node : t->nodes) {
                    if (node.children.empty()) {
                        const AnimationClip* raw =
                            node.clip_index < owner->clips.size() ? owner->clips[node.clip_index] : nullptr;
                        e.bt_raw_clips.push_back({node.clip_index, raw});
                    }
                }
            } else if (!is_bt) {
                e.bt_raw_clips.clear();
            }
        }
        if (loop) *loop = clip_loop;
        return len;
    }
    if (!leaves_scratch) {
        const BlendTree* t = st.tree(motion_set);
        if (t && !t->nodes.empty() && !t->nodes[0].children.empty()) {
            StateInfoLeavesLease lease;
            return state_length(a, rt, st, motion_set, loop, asset_epoch, &lease.vec, &rt);
        }
    }
    return state_length(a, rt, st, motion_set, loop, asset_epoch, leaves_scratch, &rt);
}

const std::vector<Leaf>* cached_blend_leaves(AnimatorRuntime& rt, int32_t layer, int slot_idx, int32_t state_idx,
                                             const RuntimeAnimatorController* ctrl) {
    if (slot_idx < 0 || slot_idx >= 2 || layer < 0 || size_t(layer) >= rt.layer_len_cache.size() || !ctrl)
        return nullptr;
    AnimatorRuntime::StateLengthCacheEntry& e = rt.layer_len_cache[size_t(layer)].slot[slot_idx];
    if (!e.bt_leaves_valid || !e.is_blend_tree || e.state != state_idx || e.controller != ctrl ||
        e.base_controller != ctrl->base_controller)
        return nullptr;
    if (e.param_version != rt.param_version) {
        if (!bt_params_match(rt, e.bt_params)) return nullptr;
        e.param_version = rt.param_version;
    }
    return &e.bt_leaves;
}

namespace {

// ---- the state machine ----

// Stop the entire lookup if a callback destroyed the owner or replaced the controller.
constexpr int32_t kOwnerLost = -2;

// Where a destination leads: a state, or through a selector (an Entry or Exit node) to one. A selector takes its
// first transition whose conditions hold, the unconditional (default) ones last. Triggers the taken transitions test
// are consumed when `consume` is set.
int32_t resolve_destination(AnimatorRuntime& rt, const StateMachine& sm, uint32_t dest, float nt, int depth,
                            bool consume, Animator* a = nullptr, int32_t layer = -1, bool* ran_scripts = nullptr,
                            bool* speculative_abort = nullptr) {
    if (dest < kSelectorBase) return dest < sm.states.size() ? int32_t(dest) : -1;
    if (depth > 8) return -1;
    const uint32_t sel = dest - kSelectorBase;
    if (sel >= sm.selectors.size()) return -1;
    const Selector& node = sm.selectors[sel];
    // A submachine's entry callback can change parameters used by its entry conditions.
    // Do not run it while predicting a destination or entering the layer's root machine.
    if (a && ran_scripts && node.is_entry && !rt.data->behaviour_bindings.empty() &&
        node.full_path_hash != rt.data->layers[size_t(layer)].name_hash) {
        if (speculative_abort) {
            for (const auto& binding : rt.data->behaviour_bindings) {
                if (binding.path == node.full_path_hash && binding.layer == layer) {
                    *speculative_abort = true;
                    return kOwnerLost;
                }
            }
        } else if (!machine_enter(a, rt, layer, node.full_path_hash, *ran_scripts)) {
            return kOwnerLost;
        }
    }
    const std::vector<SelectorTransition>& ts = node.transitions;
    for (int pass = 0; pass < 2; pass++) {
        for (const SelectorTransition& t : ts) {
            if (t.conditions.empty() != (pass == 1) || !conditions_hold(rt, t.conditions, nt)) continue;
            const int32_t d = resolve_destination(rt, sm, t.destination, nt, depth + 1, consume, a, layer, ran_scripts,
                                                  speculative_abort);
            if (d == kOwnerLost) return d;
            if (d < 0) continue;
            if (consume) consume_triggers(rt, t.conditions);
            return d;
        }
    }
    return -1;
}

int32_t default_state(const StateMachine& sm) {
    if (sm.default_state < sm.states.size()) return int32_t(sm.default_state);
    return sm.states.empty() ? -1 : 0;
}

}  // namespace

// The state a layer's machine starts in: through its Entry node (the entry selector whose path is the layer's name),
// whose conditional transitions come before the default one; the stored default state when it has none.
int32_t entry_state(AnimatorRuntime& rt, uint32_t machine, bool consume, Animator* owner, bool* ran_scripts,
                    bool* speculative_abort) {
    if (machine >= rt.data->state_machines.size()) return -1;
    const StateMachine& sm = rt.data->state_machines[machine];
    for (const Layer& layer : rt.data->layers) {
        if (layer.state_machine != machine) continue;
        for (size_t i = 0; i < sm.selectors.size(); i++) {
            if (!sm.selectors[i].is_entry || sm.selectors[i].full_path_hash != layer.name_hash) continue;
            const int32_t d = resolve_destination(rt, sm, kSelectorBase + uint32_t(i), 0.0f, 0, consume,
                                                  owner, int32_t(&layer - rt.data->layers.data()), ran_scripts,
                                                  speculative_abort);
            if (d == kOwnerLost) return d;
            if (d >= 0) return d;
        }
    }
    return default_state(sm);
}

namespace {

// Whether the exit time `e` is reached during `prev -> cur`, and where in the step (`*out_at`) it was reached.
// Unity checks an exit time only where the state's normalized time crosses it, the same for looping and non-looping
// states (a non-looping clip holds its last pose while its normalized time runs on); conformance probe
// animator-exit-time:
// - e <= 1: every k + e (k >= 0), so a condition that turns true after one crossing fires at the next one (a fall that
//   ends once the vertical velocity drops, an Enable -> Disable with exit time 1);
// - e > 1: once, at e. Nothing stays eligible past its crossing.
// Crossings are checked in the direction of motion: (prev, cur] forward, [cur, prev) backward (inclusive of `prev` on
// a state's first step).
bool exit_time_at(float e, float prev, float cur, bool inclusive, float* out_at = nullptr) {
    auto hit = [&](float at) {
        if (out_at) *out_at = at;
        return true;
    };
    const bool backward = cur < prev;
    if (e > 1.0f) {
        if (!backward) {
            if (inclusive ? (prev <= e && e <= cur) : (prev < e && e <= cur)) return hit(e);
            return false;
        }
        if (inclusive ? (cur <= e && e <= prev) : (cur <= e && e < prev)) return hit(e);
        return false;
    }
    // e <= 1: first crossing of k + e (k >= 0) in the direction of motion.
    if (!backward) {
        const float k = std::max(0.0f, inclusive ? std::ceil(prev - e) : std::floor(prev - e) + 1.0f);
        const float at = k + e;
        if (at <= cur) return hit(at);
        return false;
    }
    const float k = inclusive ? std::floor(prev - e) : std::ceil(prev - e) - 1.0f;
    if (k < 0.0f) return false;
    const float at = k + e;
    if (at >= cur) return hit(at);
    return false;
}

// Whether transition t may fire now from `from` (avoid_state: a destination it may not take unless it can
// transition to itself; -1 none). When `t.has_exit_time`, `*out_at` receives the point in `from.prev -> from.time`
// where the exit time was reached.
bool transition_fires(AnimatorRuntime& rt, const StateMachine& sm, const Transition& t, const Playing& from,
                      int32_t avoid_state, float* out_at = nullptr) {
    if (!t.has_exit_time && t.conditions.empty()) return false;  // Unity ignores such a transition
    float at = from.time;
    if (t.has_exit_time && !exit_time_at(t.exit_time, from.prev, from.time, from.fresh, &at))
        return false;
    if (!conditions_hold(rt, t.conditions, from.time)) return false;
    if (avoid_state >= 0 && !t.can_transition_to_self &&
        resolve_destination(rt, sm, t.destination, from.time, 0, false) == avoid_state)
        return false;
    if (out_at) *out_at = at;
    return true;
}

// The first transition of `list` that may fire now (-1 none).
int32_t pick_transition(AnimatorRuntime& rt, const StateMachine& sm, const std::vector<Transition>& list,
                        const Playing& from, int32_t avoid_state, float* out_at = nullptr) {
    for (size_t i = 0; i < list.size(); i++)
        if (transition_fires(rt, sm, list[i], from, avoid_state, out_at)) return int32_t(i);
    return -1;
}

// Like pick_transition, checking only the precomputed subset of time-dependent transitions.
int32_t pick_time_transition(AnimatorRuntime& rt, const StateMachine& sm, const std::vector<Transition>& list,
                             const std::vector<uint32_t>& indices, const Playing& from, int32_t avoid_state,
                             float* out_at = nullptr) {
    for (uint32_t idx : indices)
        if (transition_fires(rt, sm, list[idx], from, avoid_state, out_at)) return int32_t(idx);
    return -1;
}

// A state the machine stops playing in this step: what its last step crossed still fires its events.
void drop(MachineRuntime& m, const Playing& p) {
    if (p.state >= 0) m.dropped.push_back(p);
}

bool advance_playing(const Animator* a, AnimatorRuntime& rt, const StateMachine& sm, int32_t layer, int slot_idx,
                     uint32_t motion_set, Playing& p, float dt, bool* out_loops = nullptr, uint64_t asset_epoch = 0,
                     std::vector<Leaf>* leaves_scratch = nullptr);

// The source state's step, cut at the fraction `f` (0..1) of it: what it played before the machine left it.
Playing cut_step(const Playing& p, float f) {
    Playing c = p;
    const float t = std::clamp(f, 0.0f, 1.0f);
    c.time = p.prev + (p.time - p.prev) * t;
    return c;
}

// Starts transition t from m.cur, whose step of `dt` seconds just ended. An exit-time transition starts where the
// step crossed its exit time (`exit_at`), not at the step's end: the rest of the step already counts towards the blend
// (and plays the destination), so the blend spans exactly the source's [exit time, exit time + duration].
void begin_transition(Animator* a, AnimatorRuntime& rt, MachineRuntime& m, const StateMachine& sm,
                      const Transition& t, bool any_state, int32_t index, int32_t layer, uint32_t motion_set, float dt,
                      float exit_at, bool& ran_scripts, uint64_t asset_epoch = 0, std::vector<Leaf>* leaves_scratch = nullptr,
                      bool* speculative_abort = nullptr) {
    const int32_t dest = resolve_destination(rt, sm, t.destination, m.cur.time, 0, true, a, layer, &ran_scripts,
                                             speculative_abort);
    if (dest == kOwnerLost) return;
    // Entry scripts can retire clips before we advance the destination.
    if (ran_scripts) asset_epoch = anim_asset_retire_epoch();
    consume_triggers(rt, t.conditions);
    if (dest < 0) {
        if (a->log_warnings) RLOG("anim", "%s: a transition goes nowhere (destination %u)", a->name.c_str(), t.destination);
        return;
    }
    m.no_trans_state = -1;
    if (m.in_transition) drop(m, m.next);  // the interrupted transition's destination
    // The part of the step after the exit time (0: the transition starts at the step's end).
    float rest = 0;
    const float span = m.cur.time - m.cur.prev;
    if (t.has_exit_time && span != 0.0f) rest = std::clamp((m.cur.time - exit_at) / span, 0.0f, 1.0f);
    Playing next = make_playing(dest, t.offset);
    if (rest > 0) {
        advance_playing(a, rt, sm, layer, t.duration <= 0.0f ? 0 : 1, motion_set, next, dt * rest, nullptr, asset_epoch,
                        leaves_scratch);
        next.prev = t.offset;  // fresh: its events from the offset on fire
    }
    if (t.duration <= 0.0f) {
        drop(m, cut_step(m.cur, 1.0f - rest));
        m.cur = next;
        m.in_transition = false;
        m.next = Playing{};
        return;
    }
    float elapsed = 0, progress = 0;
    if (rest > 0) {
        if (t.fixed_duration) {
            elapsed = std::fabs(dt) * rest;
            progress = elapsed / t.duration;
        } else {
            progress = std::fabs(span) * rest / t.duration;
        }
    }
    if (progress >= 1.0f) {
        // The whole blend fits in the rest of the step: the source played until it ended.
        drop(m, cut_step(m.cur, (1.0f - rest) + rest / progress));
        m.cur = next;
        m.in_transition = false;
        m.next = Playing{};
        m.progress = 0;
        return;
    }
    m.next = next;
    m.in_transition = true;
    m.progress = progress;
    m.elapsed = elapsed;
    m.duration = t.duration;
    m.fixed = t.fixed_duration;
    m.interruption = t.interruption;
    m.ordered = t.ordered_interruption;
    m.source_index = index;
    m.any_state = any_state;
    m.full_path = t.full_path_hash;
    m.name = t.name_hash;
    m.user_name = t.user_name_hash;
}

bool advance_playing(const Animator* a, AnimatorRuntime& rt, const StateMachine& sm, int32_t layer, int slot_idx,
                     uint32_t motion_set, Playing& p, float dt, bool* out_loops, uint64_t asset_epoch,
                     std::vector<Leaf>* leaves_scratch) {
    p.prev = p.time;
    const bool hold = p.hold_entry;
    p.hold_entry = false;
    const State* st = state_at(sm, p.state);
    if (!st) {
        if (out_loops) *out_loops = false;
        return true;
    }
    if (st->time_param != 0xffffffffu && st->time_param != 0) {
        const int32_t idx = resolve_param_index(*rt.data, st->time_param, st->time_param_index);
        if (idx >= 0) {
            p.time = param_float_at(rt, idx);
            return false;
        }
    }
    bool clip_loop = false;
    const float len = state_length_cached(a, rt, layer, slot_idx, p.state, *st, motion_set,
                                          out_loops ? &clip_loop : nullptr, asset_epoch, leaves_scratch);
    if (out_loops) *out_loops = clip_loop || st->loop;
    if (hold) return true;  // a script entry's first step samples the entry time (Playing::hold_entry)
    const float rate = std::fabs(st->speed) * state_speed_multiplier(rt, *st);
    p.time += dt * rate / len;
    return true;
}

}  // namespace

void step_machine(Animator* a, AnimatorRuntime& rt, int32_t layer, float dt, bool& ran_scripts, uint64_t asset_epoch,
                  std::vector<Leaf>* leaves_scratch, bool* speculative_abort) {
    const StateMachine* smp = machine_of(rt, layer);
    MachineRuntime* mp = machine_rt(rt, layer);
    if (!smp || !mp) return;
    const StateMachine& sm = *smp;
    MachineRuntime& m = *mp;
    m.dropped.clear();
    const uint32_t motion_set = rt.data->layers[size_t(layer)].motion_set;
    if (!m.started || m.entry_pending) {
        // The first step enters through Entry, whose conditions see the parameters scripts have set by now.
        const int32_t s = entry_state(rt, rt.data->layers[size_t(layer)].state_machine, true, a, &ran_scripts,
                                      speculative_abort);
        if (s == kOwnerLost) return;
        if (ran_scripts) asset_epoch = anim_asset_retire_epoch();
        if (!m.started || s != m.cur.state) m.cur = make_playing(s, 0);
        m.started = true;
        m.entry_pending = false;
    }
    if (m.cur.state < 0) return;

    advance_playing(a, rt, sm, layer, 0, motion_set, m.cur, dt, nullptr, asset_epoch, leaves_scratch);
    const float progress_before = m.progress;
    if (m.in_transition) {
        advance_playing(a, rt, sm, layer, 1, motion_set, m.next, dt, nullptr, asset_epoch, leaves_scratch);
        if (m.fixed) {
            m.elapsed += std::fabs(dt);
            m.progress = m.duration > 0 ? m.elapsed / m.duration : 1.0f;
        } else {
            m.progress += m.duration > 0 ? std::fabs(m.cur.time - m.cur.prev) / m.duration : 1.0f;
        }
    }

    if (!m.in_transition) {
        const State* st = state_at(sm, m.cur.state);
        float exit_at = m.cur.time;
        const bool skip_param_only = rt.data->finalized && !sm.selectors_have_exit_time &&
                                     m.no_trans_state == m.cur.state && m.no_trans_param_ver == rt.param_version;
        int32_t i = skip_param_only
                        ? (sm.any_time_indices.empty()
                               ? -1
                               : pick_time_transition(rt, sm, sm.any_state, sm.any_time_indices, m.cur, m.cur.state,
                                                      &exit_at))
                        : pick_transition(rt, sm, sm.any_state, m.cur, m.cur.state, &exit_at);
        if (i >= 0) {
            begin_transition(a, rt, m, sm, sm.any_state[size_t(i)], true, i, layer, motion_set, dt, exit_at, ran_scripts,
                             asset_epoch, leaves_scratch, speculative_abort);
        } else if (st) {
            i = skip_param_only
                    ? (st->time_trans_indices.empty()
                           ? -1
                           : pick_time_transition(rt, sm, st->transitions, st->time_trans_indices, m.cur, -1, &exit_at))
                    : pick_transition(rt, sm, st->transitions, m.cur, -1, &exit_at);
            if (i >= 0) {
                begin_transition(a, rt, m, sm, st->transitions[size_t(i)], false, i, layer, motion_set, dt, exit_at, ran_scripts,
                                 asset_epoch, leaves_scratch, speculative_abort);
            } else if (!skip_param_only && rt.data->finalized && !sm.selectors_have_exit_time) {
                m.no_trans_state = m.cur.state;
                m.no_trans_param_ver = rt.param_version;
            }
        } else if (!skip_param_only && rt.data->finalized && !sm.selectors_have_exit_time) {
            m.no_trans_state = m.cur.state;
            m.no_trans_param_ver = rt.param_version;
        }
        return;
    }

    // Interruptions (Manual: Transition interruption). The candidates are queued and parsed in order: Any State's
    // always first, then the current and/or the next state's as the active transition's interruption source says.
    // Parsing ends at the first one that fires or, with ordered interruption, on reaching the active transition.
    // Only an Any State transition can interrupt itself.
    enum Source : uint8_t { kAny, kCurrent, kNext };
    Source queue[3];
    int nq = 0;
    queue[nq++] = kAny;
    switch (m.interruption) {
        case kInterruptSource: queue[nq++] = kCurrent; break;
        case kInterruptDestination: queue[nq++] = kNext; break;
        case kInterruptSourceThenDestination: queue[nq++] = kCurrent, queue[nq++] = kNext; break;
        case kInterruptDestinationThenSource: queue[nq++] = kNext, queue[nq++] = kCurrent; break;
        default: break;
    }
    bool parsed = false;
    for (int qi = 0; qi < nq && !parsed; qi++) {
        const Source src = queue[qi];
        const State* owner = src == kAny ? nullptr : state_at(sm, src == kCurrent ? m.cur.state : m.next.state);
        if (src != kAny && !owner) continue;
        const std::vector<Transition>& list = src == kAny ? sm.any_state : owner->transitions;
        const Playing& from = src == kNext ? m.next : m.cur;
        for (size_t i = 0; i < list.size(); i++) {
            const bool active = src != kNext && int32_t(i) == m.source_index && (src == kAny) == m.any_state;
            float exit_at = from.time;
            if (!(active && src == kCurrent) &&
                transition_fires(rt, sm, list[i], from, src == kAny ? m.next.state : -1, &exit_at)) {
                if (src == kNext) {
                    // The next state's own transition: the blend is over, the next state becomes the source.
                    drop(m, m.cur);
                    m.cur = m.next;
                    m.next = Playing{};
                    m.in_transition = false;
                }
                begin_transition(a, rt, m, sm, list[i], src == kAny, int32_t(i), layer, motion_set, dt, exit_at, ran_scripts,
                                 asset_epoch, leaves_scratch, speculative_abort);
                return;
            }
            if (active && m.ordered) {
                parsed = true;
                break;
            }
        }
    }
    if (m.progress >= 1.0f) {
        // The source's events count up to where the blend ended in this step, not to the step's end.
        const float inc = m.progress - progress_before;
        drop(m, cut_step(m.cur, inc > 0 ? (1.0f - progress_before) / inc : 1.0f));
        m.cur = m.next;
        m.next = Playing{};
        m.in_transition = false;
        m.progress = 0;
    }
}


}  // namespace radical::anim

// The Animator's state machines and its evaluation into the scene (animation/animation.h).
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "animation/animation.h"
#include "animation/data.h"
#include "assets/asset_objects.h"
#include "core/job_system.h"
#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "player/player.h"
#include "render/objects.h"
#include "render/properties.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "render/ui.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::anim {

// ---- the runtime an Animator holds ----------------------------------------------------------------------------

struct Playing {
    int32_t state = -1;
    float time = 0;     // normalized time, unwrapped (2.5 = the middle of the third loop)
    float prev = 0;     // time before this frame's step
    bool fresh = true;  // entered since the last evaluation: events at `prev` itself fire too
};

struct MachineRuntime {
    Playing cur, next;
    bool in_transition = false;
    float progress = 0;  // 0..1
    float elapsed = 0;   // seconds (fixed durations)
    float duration = 0;  // seconds when fixed, else in the source state's normalized time
    bool fixed = false;
    int32_t interruption = kInterruptNone;
    bool ordered = true;
    int32_t source_index = -1;  // the active transition's index in Any State's or the source state's list (-1: a cross-fade)
    bool any_state = false;
    uint32_t full_path = 0, name = 0, user_name = 0;
    bool started = false;        // a state has been entered
    bool entry_pending = false;  // the first step goes through Entry again, with the parameters scripts set by then
    // States this step left (a transition completed or was interrupted): their last step's events still fire.
    std::vector<Playing> dropped;
};

enum class Kind : uint8_t {
    Position,
    Rotation,  // quaternion and Euler curves both land here
    Scale,
    Active,
    BehaviourEnabled,
    RendererEnabled,
    Registered,
    Material,
    Sprite,
    MaterialRef,
    ManagedValue,
    ManagedObject,
    Root,  // the root position curve, when it is root motion
};

enum class VType : uint8_t { F32, F64, I32, U32, I16, U16, I8, U8, Bool };

struct Property {
    FloatGetter get;
    FloatSetter set;
};

struct Slot {
    Kind kind = Kind::Position;
    uint8_t width = 1;
    bool discrete = false;
    int32_t target = 0;
    const Property* prop = nullptr;
    int32_t prop_id = -1;
    int8_t comp = -1;  // Material: 0..3, -1 a float
    uint32_t offset = 0;
    VType vtype = VType::F32;
    uint32_t index = 0;  // MaterialRef
    float def[4] = {0, 0, 0, 0};
    int32_t def_obj = 0;
    Il2CppClass* field_class = nullptr;  // ManagedObject: the field's declared class
    // A layer's accumulation (reset per layer) and the composed result of the frame.
    float acc[4] = {0, 0, 0, 0};
    float w = 0;
    float w_state[2] = {0, 0};  // the part of w from the layer's current (0) and next (1) state
    float ref_acc[4] = {0, 0, 0, 0};  // additive layers: the clips' reference poses (their first frames), weighted
    // What the scene holds under this Animator's layers where its base layer leaves a property alone (a state
    // without write defaults): captured from the scene only when something else changed it since this Animator's
    // last write (`wrote`), so upper layers never compose over their own previous result.
    float hold[4] = {0, 0, 0, 0};
    int32_t hold_obj = 0;
    bool hold_valid = false;
    float wrote[4] = {0, 0, 0, 0};
    int32_t wrote_obj = 0;
    bool has_wrote = false;
    int32_t obj = 0;
    float obj_w = -1;
    uint32_t layer_stamp = 0;
    float out[4] = {0, 0, 0, 0};
    int32_t out_obj = 0;
    uint32_t out_stamp = 0;
};

struct Contribution {
    const AnimationClip* clip;
    std::shared_ptr<const ClipData> data;
    float weight;
    float prev_nt, nt;  // the state's normalized times (clip time follows)
    bool fresh;
    bool loop;
    float length;
    float cycle_offset;
    uint8_t state;     // 0 the current state, 1 the next, 2 a state left this step
    bool events_only;  // weight 0 (a transition's first step, a state left this step): events, no pose
};

}  // namespace radical::anim

namespace radical::anim {

struct AnimatorRuntime {
    std::shared_ptr<const ControllerData> data;
    int32_t controller_id = 0;
    std::vector<MachineRuntime> machines;
    std::vector<float> layer_weights;
    std::vector<float> fval;
    std::vector<int32_t> ival;
    std::vector<uint8_t> bval;
    std::vector<int32_t> fired_triggers;  // consumed once every layer has been stepped

    bool bound = false;
    bool evaluating = false;  // evaluate() is running: scripts it calls can't start another on the same runtime
    bool root_motion = false;  // the root position curve moves the Animator instead of being written
    bool has_on_animator_move = false;
    bool was_active = false;
    std::vector<Slot> slots;
    std::unordered_map<int32_t, std::vector<int32_t>> clip_slots;  // clip instance id -> slot per binding (-1 none)
    // Timeline root offsets: per clip, its root position / rotation bindings and their first-frame values (sampled
    // once), and the root Transform's position and rotation slots (-2 not looked up yet, -1 none).
    struct RootClipInfo {
        int32_t pos_bi = -1, rot_bi = -1;
        Vector3 p0{0, 0, 0};
        Quaternion q0{0, 0, 0, 1};
    };
    std::unordered_map<int32_t, RootClipInfo> root_clips;
    int32_t root_pos_slot = -2, root_rot_slot = -2;
    std::unordered_map<std::string, int32_t> slot_keys;            // a slot's target and property -> its index
    std::unordered_map<uint32_t, int32_t> paths;                   // path hash -> Transform instance id
    std::vector<int32_t> renderers;                                // culling
    uint32_t stamp = 0;

    Vector3 delta_position{0, 0, 0};
    Vector3 velocity{0, 0, 0};
};

// What a PlayableDirector's AnimationTracks drive on an Animator: the bindings of their clips (an AnimatorRuntime
// without a controller) and the pose the director set for this frame.
struct TimelineRuntime {
    AnimatorRuntime rt;
    int32_t director_id = 0;
    std::vector<std::vector<TimelineSample>> layers;
    bool pending = false;
};

namespace {

// ---- registered properties --------------------------------------------------------------------------------

std::unordered_map<uint64_t, Property>& properties() {
    static std::unordered_map<uint64_t, Property> p;
    return p;
}

uint64_t prop_key(int32_t class_id, uint32_t attr) { return (uint64_t(uint32_t(class_id)) << 32) | attr; }

EventObserver g_event_observer = nullptr;

const uint32_t kIsActive = crc32("m_IsActive", 10);
const uint32_t kEnabled = crc32("m_Enabled", 9);

// ---- helpers ----

using unity_math::kDeg2Rad;

Quaternion euler_to_quat(float x, float y, float z) {
    const float hx = x * kDeg2Rad * 0.5f, hy = y * kDeg2Rad * 0.5f, hz = z * kDeg2Rad * 0.5f;
    const Quaternion qx{std::sin(hx), 0, 0, std::cos(hx)};
    const Quaternion qy{0, std::sin(hy), 0, std::cos(hy)};
    const Quaternion qz{0, 0, std::sin(hz), std::cos(hz)};
    return qy * qx * qz;  // Unity's Euler order: z, then x, then y
}

float frac(float x) { return x - std::floor(x); }

int32_t class_id_of(const Object* o) {
    if (o->class_id == ClassID::Placeholder) return static_cast<const Placeholder*>(o)->serialized_class_id;
    return int32_t(o->class_id);
}

bool is_renderer(const Object* o) {
    switch (o->class_id) {
        case ClassID::SpriteRenderer:
        case ClassID::MeshRenderer:
        case ClassID::SpriteMask:
        case ClassID::TilemapRenderer:
        case ClassID::SpriteShapeRenderer:
        case ClassID::LineRenderer:
        case ClassID::TrailRenderer:
            return true;
        default:
            return false;
    }
}

bool class_matches(int32_t have, int32_t want) {
    if (have == want) return true;
    if (want == 4) return have == 224;  // a RectTransform is a Transform
    if (want == 25) return have == 212 || have == 23 || have == 331 || have == 199 || have == 96 || have == 120 ||
                            have == 483693784 || have == 1971053207;  // TilemapRenderer, SpriteShapeRenderer
    return false;
}

const AnimatorRuntime* rt_of(const Animator* a) { return a ? a->runtime.get() : nullptr; }

std::shared_ptr<const ControllerData> data_of(const RuntimeAnimatorController* c) {
    for (int depth = 0; c && depth < 8; depth++) {
        if (c->data) return c->data;
        c = c->base_controller && object_from_ptr(reinterpret_cast<intptr_t>(c->base_controller)) ? c->base_controller
                                                                                                    : nullptr;
    }
    return nullptr;
}

bool controller_live(const Animator* a) {
    return a->controller && object_from_ptr(reinterpret_cast<intptr_t>(a->controller));
}

// ---- parameters ----

bool param_bool(const AnimatorRuntime& rt, uint32_t hash, bool* found = nullptr) {
    const int32_t i = rt.data->parameter_index(hash);
    if (found) *found = i >= 0;
    if (i < 0) return false;
    switch (rt.data->parameters[size_t(i)].type) {
        case kParamFloat: return rt.fval[size_t(i)] != 0.0f;
        case kParamInt: return rt.ival[size_t(i)] != 0;
        default: return rt.bval[size_t(i)] != 0;
    }
}

float param_float(const AnimatorRuntime& rt, uint32_t hash) {
    const int32_t i = rt.data->parameter_index(hash);
    if (i < 0) return 0.0f;
    switch (rt.data->parameters[size_t(i)].type) {
        case kParamFloat: return rt.fval[size_t(i)];
        case kParamInt: return float(rt.ival[size_t(i)]);
        default: return rt.bval[size_t(i)] ? 1.0f : 0.0f;
    }
}

bool condition_holds(const AnimatorRuntime& rt, const Condition& c, float nt) {
    switch (c.mode) {
        case kIf: return param_bool(rt, c.param);
        case kIfNot: return !param_bool(rt, c.param);
        case kGreater: return param_float(rt, c.param) > c.threshold;
        case kLess: return param_float(rt, c.param) < c.threshold;
        case kEquals: return param_float(rt, c.param) == c.threshold;
        case kNotEqual: return param_float(rt, c.param) != c.threshold;
        case kExitTime: return nt >= c.exit_time;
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
        const int32_t i = rt.data->parameter_index(c.param);
        if (i >= 0 && rt.data->parameters[size_t(i)].type == kParamTrigger) rt.fired_triggers.push_back(i);
    }
}

void flush_triggers(AnimatorRuntime& rt) {
    for (int32_t i : rt.fired_triggers) rt.bval[size_t(i)] = 0;
    rt.fired_triggers.clear();
}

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

const State* state_at(const StateMachine& sm, int32_t i) {
    return i >= 0 && size_t(i) < sm.states.size() ? &sm.states[size_t(i)] : nullptr;
}

struct Leaf {
    uint32_t clip_index;
    float weight;
    float cycle_offset;
};

void blend_weights_1d(const AnimatorRuntime& rt, const BlendNode& n, std::vector<float>& w) {
    const size_t k = n.children.size();
    w.assign(k, 0.0f);
    if (!k) return;
    const float v = param_float(rt, n.param_x);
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
void blend_weights_simple_2d(const AnimatorRuntime& rt, const BlendNode& n, std::vector<float>& w) {
    const size_t k = n.children.size();
    w.assign(k, 0.0f);
    if (!k || n.positions.size() != k) {
        if (k) w[0] = 1.0f;
        return;
    }
    const float px = param_float(rt, n.param_x), py = param_float(rt, n.param_y);
    int32_t center = -1;
    for (size_t i = 0; i < k; i++)
        if (std::fabs(n.positions[i].x) < 1e-5f && std::fabs(n.positions[i].y) < 1e-5f) center = int32_t(i);
    const float plen = std::sqrt(px * px + py * py);
    if (plen < 1e-5f) {
        if (center >= 0) w[size_t(center)] = 1.0f;
        else
            for (float& x : w) x = 1.0f / float(k);
        return;
    }
    const float pa = std::atan2(py, px);
    // The children just before and just after the input's angle (counter-clockwise).
    int32_t a = -1, b = -1;
    float best_a = FLT_MAX, best_b = FLT_MAX;
    for (size_t i = 0; i < k; i++) {
        if (int32_t(i) == center) continue;
        const float ca = std::atan2(n.positions[i].y, n.positions[i].x);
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

// Freeform 2D: inverse squared distance (a simplification of Unity's gradient band interpolation).
void blend_weights_freeform(const AnimatorRuntime& rt, const BlendNode& n, std::vector<float>& w) {
    const size_t k = n.children.size();
    w.assign(k, 0.0f);
    if (!k || n.positions.size() != k) {
        if (k) w[0] = 1.0f;
        return;
    }
    const float px = param_float(rt, n.param_x), py = param_float(rt, n.param_y);
    float sum = 0;
    for (size_t i = 0; i < k; i++) {
        const float dx = px - n.positions[i].x, dy = py - n.positions[i].y;
        const float d2 = dx * dx + dy * dy;
        if (d2 < 1e-8f) {
            std::fill(w.begin(), w.end(), 0.0f);
            w[i] = 1.0f;
            return;
        }
        w[i] = 1.0f / d2;
        sum += w[i];
    }
    for (float& x : w) x /= sum;
}

void collect_leaves(const AnimatorRuntime& rt, const BlendTree& tree, uint32_t node, float weight, int depth,
                    std::vector<Leaf>& out) {
    if (node >= tree.nodes.size() || depth > 16 || weight <= 0.0f) return;
    const BlendNode& n = tree.nodes[node];
    if (n.children.empty()) {
        out.push_back({n.clip_index, weight, n.cycle_offset});
        return;
    }
    std::vector<float> w;
    switch (n.type) {
        case kBlend1D: blend_weights_1d(rt, n, w); break;
        case kBlendSimpleDirectional2D: blend_weights_simple_2d(rt, n, w); break;
        case kBlendFreeformDirectional2D:
        case kBlendFreeformCartesian2D: blend_weights_freeform(rt, n, w); break;
        case kBlendDirect:
            w.assign(n.children.size(), 0.0f);
            for (size_t i = 0; i < n.children.size() && i < n.direct_params.size(); i++)
                w[i] = param_float(rt, n.direct_params[i]);
            break;
        default: w.assign(n.children.size(), n.children.empty() ? 0.0f : 1.0f / float(n.children.size()));
    }
    for (size_t i = 0; i < n.children.size(); i++) collect_leaves(rt, tree, n.children[i], weight * w[i], depth + 1, out);
}

void state_leaves(const AnimatorRuntime& rt, const State& st, uint32_t motion_set, std::vector<Leaf>& out) {
    out.clear();
    if (const BlendTree* t = st.tree(motion_set)) collect_leaves(rt, *t, 0, 1.0f, 0, out);
}

// A state's length in seconds at speed 1: its clip's, or the weighted lengths of its blend tree's clips. Clips of
// length 0 (one pose) count as 1 s, so normalized time still runs.
float state_length(const Animator* a, const AnimatorRuntime& rt, const State& st, uint32_t motion_set,
                   bool* loop = nullptr) {
    std::vector<Leaf> leaves;
    state_leaves(rt, st, motion_set, leaves);
    float len = 0, wsum = 0;
    bool any_loop = false;
    for (const Leaf& l : leaves) {
        AnimationClip* c = a->controller ? a->controller->resolve_clip(l.clip_index) : nullptr;
        if (!c) continue;
        len += l.weight * c->length;
        wsum += l.weight;
        any_loop = any_loop || c->loop_time;
    }
    if (loop) *loop = any_loop;
    if (wsum > 0) len /= wsum;
    return len > 1e-6f ? len : 1.0f;
}

float state_speed(const AnimatorRuntime& rt, const State& st) {
    float s = st.speed;
    if (st.speed_param != 0xffffffffu && st.speed_param != 0) s *= param_float(rt, st.speed_param);
    return s;
}

// ---- the state machine ----

// Where a destination leads: a state, or through a selector (an Entry or Exit node) to one. A selector takes its
// first transition whose conditions hold, the unconditional (default) ones last. Triggers the taken transitions test
// are consumed when `consume` is set.
int32_t resolve_destination(AnimatorRuntime& rt, const StateMachine& sm, uint32_t dest, float nt, int depth,
                            bool consume) {
    if (dest < kSelectorBase) return dest < sm.states.size() ? int32_t(dest) : -1;
    if (depth > 8) return -1;
    const uint32_t sel = dest - kSelectorBase;
    if (sel >= sm.selectors.size()) return -1;
    const std::vector<SelectorTransition>& ts = sm.selectors[sel].transitions;
    for (int pass = 0; pass < 2; pass++) {
        for (const SelectorTransition& t : ts) {
            if (t.conditions.empty() != (pass == 1) || !conditions_hold(rt, t.conditions, nt)) continue;
            const int32_t d = resolve_destination(rt, sm, t.destination, nt, depth + 1, consume);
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

// The state a layer's machine starts in: through its Entry node (the entry selector whose path is the layer's name),
// whose conditional transitions come before the default one; the stored default state when it has none.
int32_t entry_state(AnimatorRuntime& rt, uint32_t machine, bool consume) {
    if (machine >= rt.data->state_machines.size()) return -1;
    const StateMachine& sm = rt.data->state_machines[machine];
    for (const Layer& layer : rt.data->layers) {
        if (layer.state_machine != machine) continue;
        for (size_t i = 0; i < sm.selectors.size(); i++) {
            if (!sm.selectors[i].is_entry || sm.selectors[i].full_path_hash != layer.name_hash) continue;
            const int32_t d = resolve_destination(rt, sm, kSelectorBase + uint32_t(i), 0.0f, 0, consume);
            if (d >= 0) return d;
        }
    }
    return default_state(sm);
}

// Whether the exit time `e` was reached between prev and cur. A looping state reaches an exit time below 1 at every
// loop (k + e); otherwise (an exit time of 1 or more, or a state that doesn't loop) it is reached once, at e.
bool exit_time_crossed(float e, float prev, float cur, bool inclusive, bool looping) {
    if (cur < prev) std::swap(prev, cur);
    if (e >= 1.0f || !looping) return inclusive ? (prev <= e && e <= cur) : (prev < e && e <= cur);
    const float k = std::floor(cur - e);
    if (k < 0) return false;
    const float at = k + e;
    return inclusive ? at >= prev : at > prev;
}

bool state_loops(const Animator* a, const AnimatorRuntime& rt, const StateMachine& sm, uint32_t motion_set,
                 int32_t state) {
    const State* st = state_at(sm, state);
    if (!st) return false;
    bool loop = false;
    state_length(a, rt, *st, motion_set, &loop);
    return loop || st->loop;
}

// Where in [prev, cur] a looping or not state reached the exit time e (exit_time_crossed() said it did).
float exit_time_point(float e, float prev, float cur, bool looping) {
    if (cur < prev) std::swap(prev, cur);
    if (e >= 1.0f || !looping) return e;
    return std::floor(cur - e) + e;
}

// Whether transition t may fire now from `from` (avoid_state: a destination it may not take unless it can
// transition to itself; -1 none).
bool transition_fires(AnimatorRuntime& rt, const StateMachine& sm, const Transition& t, const Playing& from,
                      bool looping, int32_t avoid_state) {
    if (!t.has_exit_time && t.conditions.empty()) return false;  // Unity ignores such a transition
    if (t.has_exit_time && !exit_time_crossed(t.exit_time, from.prev, from.time, from.fresh, looping)) return false;
    if (!conditions_hold(rt, t.conditions, from.time)) return false;
    if (avoid_state >= 0 && !t.can_transition_to_self &&
        resolve_destination(rt, sm, t.destination, from.time, 0, false) == avoid_state)
        return false;
    return true;
}

// The first transition of `list` that may fire now (-1 none).
int32_t pick_transition(AnimatorRuntime& rt, const StateMachine& sm, const std::vector<Transition>& list,
                        const Playing& from, bool looping, int32_t avoid_state) {
    for (size_t i = 0; i < list.size(); i++)
        if (transition_fires(rt, sm, list[i], from, looping, avoid_state)) return int32_t(i);
    return -1;
}

// A state the machine stops playing in this step: what its last step crossed still fires its events.
void drop(MachineRuntime& m, const Playing& p) {
    if (p.state >= 0) m.dropped.push_back(p);
}

void advance_playing(const Animator* a, const AnimatorRuntime& rt, const StateMachine& sm, uint32_t motion_set,
                     Playing& p, float dt);

// The source state's step, cut at the fraction `f` (0..1) of it: what it played before the machine left it.
Playing cut_step(const Playing& p, float f) {
    Playing c = p;
    c.time = p.prev + (p.time - p.prev) * std::clamp(f, 0.0f, 1.0f);
    return c;
}

// Starts transition t from m.cur, whose step of `dt` seconds just ended. An exit-time transition starts where the
// step crossed its exit time, not at the step's end: the rest of the step already counts towards the blend (and
// plays the destination), so the blend spans exactly the source's [exit time, exit time + duration].
void begin_transition(Animator* a, AnimatorRuntime& rt, MachineRuntime& m, const StateMachine& sm,
                      const Transition& t, bool any_state, int32_t index, uint32_t motion_set, float dt) {
    const int32_t dest = resolve_destination(rt, sm, t.destination, m.cur.time, 0, true);
    consume_triggers(rt, t.conditions);
    if (dest < 0) {
        if (a->log_warnings) RLOG("anim", "%s: a transition goes nowhere (destination %u)", a->name.c_str(), t.destination);
        return;
    }
    if (m.in_transition) drop(m, m.next);  // the interrupted transition's destination
    // The part of the step after the exit time (0: the transition starts at the step's end).
    float rest = 0;
    const float span = m.cur.time - m.cur.prev;
    if (t.has_exit_time && span > 0) {
        const float at = exit_time_point(t.exit_time, m.cur.prev, m.cur.time,
                                         state_loops(a, rt, sm, motion_set, m.cur.state));
        rest = std::clamp((m.cur.time - at) / span, 0.0f, 1.0f);
    }
    Playing next{dest, t.offset, t.offset, true};
    if (rest > 0) {
        advance_playing(a, rt, sm, motion_set, next, dt * rest);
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

void advance_playing(const Animator* a, const AnimatorRuntime& rt, const StateMachine& sm, uint32_t motion_set,
                     Playing& p, float dt) {
    p.prev = p.time;
    const State* st = state_at(sm, p.state);
    if (!st) return;
    if (st->time_param != 0xffffffffu && st->time_param != 0) {
        p.time = param_float(rt, st->time_param);
        return;
    }
    const float len = state_length(a, rt, *st, motion_set);
    p.time += dt * state_speed(rt, *st) / len;
}

void step_machine(Animator* a, AnimatorRuntime& rt, int32_t layer, float dt) {
    const StateMachine* smp = machine_of(rt, layer);
    MachineRuntime* mp = machine_rt(rt, layer);
    if (!smp || !mp) return;
    const StateMachine& sm = *smp;
    MachineRuntime& m = *mp;
    m.dropped.clear();
    const uint32_t motion_set = rt.data->layers[size_t(layer)].motion_set;
    if (!m.started || m.entry_pending) {
        // The first step enters through Entry, whose conditions see the parameters scripts have set by now.
        const int32_t s = entry_state(rt, rt.data->layers[size_t(layer)].state_machine, true);
        if (!m.started || s != m.cur.state) m.cur = {s, 0, 0, true};
        m.started = true;
        m.entry_pending = false;
    }
    if (m.cur.state < 0) return;

    advance_playing(a, rt, sm, motion_set, m.cur, dt);
    const float progress_before = m.progress;
    if (m.in_transition) {
        advance_playing(a, rt, sm, motion_set, m.next, dt);
        if (m.fixed) {
            m.elapsed += std::fabs(dt);
            m.progress = m.duration > 0 ? m.elapsed / m.duration : 1.0f;
        } else {
            m.progress += m.duration > 0 ? std::fabs(m.cur.time - m.cur.prev) / m.duration : 1.0f;
        }
    }
    const bool cur_loops = state_loops(a, rt, sm, motion_set, m.cur.state);

    if (!m.in_transition) {
        const State* st = state_at(sm, m.cur.state);
        int32_t i = pick_transition(rt, sm, sm.any_state, m.cur, cur_loops, m.cur.state);
        if (i >= 0) {
            begin_transition(a, rt, m, sm, sm.any_state[size_t(i)], true, i, motion_set, dt);
        } else if (st && (i = pick_transition(rt, sm, st->transitions, m.cur, cur_loops, -1)) >= 0) {
            begin_transition(a, rt, m, sm, st->transitions[size_t(i)], false, i, motion_set, dt);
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
    const bool next_loops = state_loops(a, rt, sm, motion_set, m.next.state);
    bool parsed = false;
    for (int qi = 0; qi < nq && !parsed; qi++) {
        const Source src = queue[qi];
        const State* owner = src == kAny ? nullptr : state_at(sm, src == kCurrent ? m.cur.state : m.next.state);
        if (src != kAny && !owner) continue;
        const std::vector<Transition>& list = src == kAny ? sm.any_state : owner->transitions;
        const Playing& from = src == kNext ? m.next : m.cur;
        const bool looping = src == kNext ? next_loops : cur_loops;
        for (size_t i = 0; i < list.size(); i++) {
            const bool active = src != kNext && int32_t(i) == m.source_index && (src == kAny) == m.any_state;
            if (!(active && src == kCurrent) &&
                transition_fires(rt, sm, list[i], from, looping, src == kAny ? m.next.state : -1)) {
                if (src == kNext) {
                    // The next state's own transition: the blend is over, the next state becomes the source.
                    drop(m, m.cur);
                    m.cur = m.next;
                    m.next = Playing{};
                    m.in_transition = false;
                }
                begin_transition(a, rt, m, sm, list[i], src == kAny, int32_t(i), motion_set, dt);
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

// ---- binding to the scene ----

void collect_paths(Transform* t, const std::string& prefix, std::unordered_map<uint32_t, int32_t>& out, int depth) {
    if (!t || depth > 64) return;
    for (Transform* c : t->children) {
        if (!c || c->destroyed || !c->game_object) continue;
        const std::string p = prefix.empty() ? c->game_object->name : prefix + "/" + c->game_object->name;
        out.emplace(crc32(p), c->instance_id);  // the first of same-named siblings wins, as in Unity
        collect_paths(c, p, out, depth + 1);
    }
}

void collect_renderers(Transform* t, std::vector<int32_t>& out, int depth) {
    if (!t || depth > 64 || !t->game_object) return;
    for (Component* c : t->game_object->components)
        if (c && is_renderer(c)) out.push_back(c->instance_id);
    for (Transform* c : t->children) collect_renderers(c, out, depth + 1);
}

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

const MethodInfo* find_method(Il2CppClass* klass, const char* name, int argc) {
    for (Il2CppClass* k = klass; k && k != managed::classes.mono_behaviour; k = il2cpp::il2cpp_class_get_parent(k)) {
        void* iter = nullptr;
        while (const MethodInfo* m = il2cpp::il2cpp_class_get_methods(k, &iter)) {
            if (il2cpp::il2cpp_method_is_instance(m) && (argc < 0 || int(il2cpp::il2cpp_method_get_param_count(m)) == argc) &&
                std::strcmp(il2cpp::il2cpp_method_get_name(m), name) == 0)
                return m;
        }
    }
    return nullptr;
}

const MethodInfo* cached_method(Il2CppClass* k, const char* name) {
    static std::unordered_map<Il2CppClass*, std::unordered_map<std::string, const MethodInfo*>> cache;
    auto& per = cache[k];
    auto it = per.find(name);
    if (it != per.end()) return it->second;
    const MethodInfo* m = k ? find_method(k, name, 0) : nullptr;
    per.emplace(name, m);
    return m;
}

bool go_has_on_animator_move(GameObject* go) {
    if (!go) return false;
    for (Component* c : go->components)
        if (c && c->class_id == ClassID::MonoBehaviour && c->managed_class.load() &&
            cached_method(c->managed_class.load(), "OnAnimatorMove"))
            return true;
    return false;
}

std::unordered_set<uint64_t>& unbound_logged() {
    static std::unordered_set<uint64_t> s;
    return s;
}

void log_unbound(const Binding& b, const char* why) {
    const uint64_t key = (uint64_t(uint32_t(b.type_id)) << 40) ^ (uint64_t(b.custom_type) << 32) ^ b.attribute;
    if (unbound_logged().insert(key).second)
        RLOG("anim", "binding of class %d attribute %08x (custom %u%s) not animated: %s", b.type_id, b.attribute,
             b.custom_type, b.is_pptr ? ", object" : "", why);
}

// Reads the current scene value of a slot.
void read_slot(const Slot& s, Object* o, float v[4], int32_t* obj) {
    v[0] = v[1] = v[2] = v[3] = 0;
    *obj = 0;
    switch (s.kind) {
        case Kind::Position:
        case Kind::Root: {
            const Vector3 p = static_cast<Transform*>(o)->effective_local_position();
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
        case Kind::Registered: v[0] = s.prop->get(static_cast<Component*>(o)); break;
        case Kind::Material: {
            auto* r = static_cast<render::Renderer*>(o);
            const render::PropertySheet* pb = r->property_block_if_any();
            const render::PropValue* pv = pb ? pb->find(s.prop_id) : nullptr;
            if (!pv)
                if (render::Material* m = r->active_material(0)) pv = m->props.find(s.prop_id);
            if (pv) v[0] = pv->vec_component(s.comp < 0 ? 0 : s.comp);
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

bool same(const float* a, const float* b, int n) {
    for (int i = 0; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

// Writes a slot's value to the scene when it differs. True when something changed.
bool write_slot(const Slot& s, Object* o, const float* v, int32_t obj) {
    float cur[4];
    int32_t cur_obj;
    read_slot(s, o, cur, &cur_obj);
    switch (s.kind) {
        case Kind::Position: {
            if (same(cur, v, 3)) return false;
            static_cast<Transform*>(o)->set_local_position({v[0], v[1], v[2]});
            return true;
        }
        case Kind::Rotation: {
            if (same(cur, v, 4)) return false;
            static_cast<Transform*>(o)->local_rotation = {v[0], v[1], v[2], v[3]};
            return true;
        }
        case Kind::Scale: {
            if (same(cur, v, 3)) return false;
            static_cast<Transform*>(o)->local_scale = {v[0], v[1], v[2]};
            return true;
        }
        case Kind::Active: {
            const bool on = v[0] > 0.5f;
            if ((cur[0] > 0.5f) == on) return false;
            player::set_active(static_cast<GameObject*>(o), on);
            return true;
        }
        case Kind::BehaviourEnabled: {
            const bool on = v[0] > 0.5f;
            if ((cur[0] > 0.5f) == on) return false;
            player::set_behaviour_enabled(static_cast<Behaviour*>(o), on);
            return true;
        }
        case Kind::RendererEnabled: {
            const bool on = v[0] > 0.5f;
            if ((cur[0] > 0.5f) == on) return false;
            static_cast<render::Renderer*>(o)->enabled = on;
            return true;
        }
        case Kind::Registered: {
            if (cur[0] == v[0]) return false;
            s.prop->set(static_cast<Component*>(o), v[0]);
            return true;
        }
        case Kind::Material: {
            if (cur[0] == v[0]) return false;
            auto* r = static_cast<render::Renderer*>(o);
            if (s.comp < 0) {
                r->edit_property_block().set_float(s.prop_id, v[0]);
            } else {
                float vec[4] = {0, 0, 0, 0};
                const render::PropertySheet* pb = r->property_block_if_any();
                const render::PropValue* pv = pb ? pb->find(s.prop_id) : nullptr;
                if (!pv)
                    if (render::Material* m = r->active_material(0)) pv = m->props.find(s.prop_id);
                if (pv) pv->copy_vec4(vec);
                vec[s.comp] = v[0];
                r->edit_property_block().set_vector(s.prop_id, vec);
            }
            return true;
        }
        case Kind::Sprite: {
            if (cur_obj == obj) return false;
            Object* n = obj ? find_object(obj) : nullptr;
            static_cast<render::SpriteRenderer*>(o)->sprite = dynamic_cast<render::Sprite*>(n);
            return true;
        }
        case Kind::MaterialRef: {
            if (cur_obj == obj) return false;
            Object* n = obj ? find_object(obj) : nullptr;
            static_cast<render::Renderer*>(o)->set_shared_material(s.index, dynamic_cast<render::Material*>(n));
            return true;
        }
        case Kind::ManagedValue: {
            bool equal;
            if (s.vtype == VType::F32 || s.vtype == VType::F64) equal = cur[0] == v[0];
            else if (s.vtype == VType::Bool) equal = (cur[0] > 0.5f) == (v[0] > 0.5f);
            else equal = std::lround(cur[0]) == std::lround(v[0]);
            if (equal) return false;
            Il2CppObject* w = managed::bound_wrapper(o);
            if (!w) return false;
            uint8_t* p = reinterpret_cast<uint8_t*>(w) + s.offset;
            switch (s.vtype) {
                case VType::F32: { float x = v[0]; std::memcpy(p, &x, 4); break; }
                case VType::F64: { double x = v[0]; std::memcpy(p, &x, 8); break; }
                case VType::I32: { int32_t x = int32_t(std::lround(v[0])); std::memcpy(p, &x, 4); break; }
                case VType::U32: { uint32_t x = uint32_t(std::lround(v[0])); std::memcpy(p, &x, 4); break; }
                case VType::I16: { int16_t x = int16_t(std::lround(v[0])); std::memcpy(p, &x, 2); break; }
                case VType::U16: { uint16_t x = uint16_t(std::lround(v[0])); std::memcpy(p, &x, 2); break; }
                case VType::I8: *p = uint8_t(int8_t(std::lround(v[0]))); break;
                case VType::U8: *p = uint8_t(std::lround(v[0])); break;
                case VType::Bool: *p = v[0] > 0.5f ? 1 : 0; break;
            }
            return true;
        }
        case Kind::ManagedObject: {
            if (cur_obj == obj) return false;
            Il2CppObject* w = managed::bound_wrapper(o);
            if (!w) return false;
            Object* n = obj ? find_object(obj) : nullptr;
            Il2CppObject* ref = n ? managed::wrapper_of(n) : nullptr;
            if (ref && !assignable(s, ref, o)) return false;
            managed::store_ref(w, reinterpret_cast<uint8_t*>(w) + s.offset, ref);
            return true;
        }
        case Kind::Root: return false;
    }
    return false;
}

Object* slot_target(const Slot& s) {
    Object* o = s.target ? find_object(s.target) : nullptr;
    return o && !o->destroying ? o : nullptr;
}

// Finds (or makes) the slot a binding drives, -1 when it binds to nothing.
int32_t bind_one(Animator* a, AnimatorRuntime& rt, const ClipData& clip, const Binding& b) {
    std::unordered_map<std::string, int32_t>& keys = rt.slot_keys;
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    if (!root) return -1;
    Transform* t = nullptr;
    if (b.path == 0) {
        t = root;
    } else {
        auto it = rt.paths.find(b.path);
        if (it == rt.paths.end()) return -1;  // nothing at that path (Unity skips it too)
        t = dynamic_cast<Transform*>(find_object(it->second));
    }
    if (!t || !t->game_object) return -1;
    GameObject* go = t->game_object;

    Slot s;
    Object* target = nullptr;
    uint32_t attr = b.attribute;

    if (b.type_id == 1) {
        if (b.attribute != kIsActive) {
            log_unbound(b, "a GameObject property other than m_IsActive");
            return -1;
        }
        s.kind = Kind::Active;
        target = go;
    } else if (b.type_id == 4 && b.custom_type != kCustomRectTransform &&
               (b.attribute >= kTransformPosition && b.attribute <= kTransformEuler)) {
        target = t;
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
            Object* so = clip.resolve(b.script_file_id, b.script_path_id);
            auto* script = dynamic_cast<MonoScript*>(so);
            Il2CppClass* sk = script ? script->script_class : nullptr;
            if (!sk) {
                log_unbound(b, "its script is not in this build");
                return -1;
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
        if (!comp) return -1;
        target = comp;
        const int32_t cid = class_id_of(comp);
        if (b.custom_type == kCustomRendererMaterial) {
            if (!is_renderer(comp)) {
                log_unbound(b, "material property on a component that is not a renderer we draw");
                return -1;
            }
            auto* r = static_cast<render::Renderer*>(comp);
            const uint32_t crc28 = b.attribute & 0x0fffffffu;
            const uint32_t top = b.attribute >> 28;
            int32_t id = -1;
            for (size_t mi = 0; mi < std::max<size_t>(1, r->shared_material_count()) && id < 0; mi++) {
                render::Material* m = r->active_material(mi);
                if (!m) continue;
                if (m->shader && m->shader->data)
                    for (const render::ShaderProperty& p : m->shader->data->properties)
                        if ((crc32(p.name) & 0x0fffffffu) == crc28) {
                            id = render::property_id(p.name);
                            break;
                        }
                if (id < 0)
                    for (const auto& kv : m->props.all())
                        if ((crc32(render::property_name(kv.first)) & 0x0fffffffu) == crc28) {
                            id = kv.first;
                            break;
                        }
            }
            if (id < 0) {
                log_unbound(b, "no material property of the renderer has that name");
                return -1;
            }
            s.kind = Kind::Material;
            s.prop_id = id;
            s.comp = top < 8 ? int8_t(top & 3) : -1;
        } else if (b.is_pptr) {
            if (b.custom_type == kCustomSpriteRenderer && comp->class_id == ClassID::SpriteRenderer) {
                s.kind = Kind::Sprite;
            } else if (b.custom_type == kCustomRenderer && is_renderer(comp)) {
                s.kind = Kind::MaterialRef;
                s.index = b.attribute;
            } else if (comp->class_id == ClassID::MonoBehaviour) {
                const auto& fields = fields_of(comp->managed_class.load());
                auto it = fields.find(b.attribute);
                if (it == fields.end() || !it->second.object_ref) {
                    log_unbound(b, "no object field of the script has that name");
                    return -1;
                }
                s.kind = Kind::ManagedObject;
                s.offset = it->second.offset;
                s.field_class = it->second.klass;
            } else {
                log_unbound(b, "an object curve on this component");
                return -1;
            }
            s.discrete = true;
        } else if (b.attribute == kEnabled && comp->class_id != ClassID::Placeholder &&
                   (dynamic_cast<Behaviour*>(comp) || is_renderer(comp))) {
            s.kind = is_renderer(comp) ? Kind::RendererEnabled : Kind::BehaviourEnabled;
        } else if (auto it = properties().find(prop_key(cid, b.attribute)); it != properties().end()) {
            s.kind = Kind::Registered;
            s.prop = &it->second;
        } else if (is_renderer(comp) && properties().count(prop_key(25, b.attribute))) {
            s.kind = Kind::Registered;
            s.prop = &properties().find(prop_key(25, b.attribute))->second;
        } else if (comp->class_id == ClassID::MonoBehaviour) {
            const auto& fields = fields_of(comp->managed_class.load());
            auto it = fields.find(b.attribute);
            if (it == fields.end() || it->second.object_ref) {
                log_unbound(b, "no animatable field of the script has that name");
                return -1;
            }
            s.kind = Kind::ManagedValue;
            s.offset = it->second.offset;
            s.vtype = it->second.type;
        } else {
            log_unbound(b, "a property this engine doesn't animate");
            return -1;
        }
    }
    if (b.is_int) s.discrete = true;

    s.target = target->instance_id;
    const std::string key = std::to_string(s.target) + ":" + std::to_string(int(s.kind)) + ":" + std::to_string(attr) +
                            ":" + std::to_string(b.custom_type);
    auto it = keys.find(key);
    if (it != keys.end()) return it->second;
    read_slot(s, target, s.def, &s.def_obj);
    rt.slots.push_back(s);
    const int32_t index = int32_t(rt.slots.size() - 1);
    keys.emplace(key, index);
    return index;
}

void bind(Animator* a, AnimatorRuntime& rt) {
    rt.bound = true;
    rt.slots.clear();
    rt.slot_keys.clear();
    rt.clip_slots.clear();
    rt.paths.clear();
    rt.renderers.clear();
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    if (!root || !controller_live(a)) return;
    collect_paths(root, "", rt.paths, 0);
    collect_renderers(root, rt.renderers, 0);
    rt.has_on_animator_move = go_has_on_animator_move(a->game_object);
    rt.root_motion = a->apply_root_motion || rt.has_on_animator_move;
    for (AnimationClip* c : a->controller->all_clips()) {
        if (!c || !c->data || rt.clip_slots.count(c->instance_id)) continue;
        std::vector<int32_t> per;
        per.reserve(c->data->bindings.size());
        for (const Binding& b : c->data->bindings) per.push_back(bind_one(a, rt, *c->data, b));
        rt.clip_slots.emplace(c->instance_id, std::move(per));
    }
    static const bool trace = std::getenv("RADICAL_ANIM_TRACE") != nullptr;
    if (trace) {
        size_t bindings = 0, bound = 0;
        for (const auto& kv : rt.clip_slots)
            for (int32_t si : kv.second) bindings++, bound += si >= 0;
        RLOG("anim", "bound '%s' (%s): %zu clips, %zu of %zu bindings to %zu properties%s", a->name.c_str(),
             a->controller->name.c_str(), rt.clip_slots.size(), bound, bindings, rt.slots.size(),
             rt.root_motion ? ", root motion" : "");
    }
}

// ---- runtime lifetime ----

void init_runtime(Animator* a) {
    auto rt = std::make_shared<AnimatorRuntime>();
    rt->data = data_of(a->controller);
    rt->controller_id = a->controller ? a->controller->instance_id : 0;
    if (!rt->data) {
        a->runtime.reset();
        return;
    }
    const ControllerData& d = *rt->data;
    rt->machines.resize(d.state_machines.size());
    rt->layer_weights.resize(d.layers.size());
    for (size_t i = 0; i < d.layers.size(); i++) rt->layer_weights[i] = i == 0 ? 1.0f : d.layers[i].default_weight;
    rt->fval.resize(d.parameters.size());
    rt->ival.resize(d.parameters.size());
    rt->bval.resize(d.parameters.size());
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
        rt->machines[m].cur = {entry_state(*rt, m, false), 0, 0, true};
    }
    a->runtime = std::move(rt);
}

AnimatorRuntime* runtime(Animator* a) {
    if (!a) return nullptr;
    if (!controller_live(a)) {
        if (a->runtime) a->runtime.reset();
        return nullptr;
    }
    AnimatorRuntime* rt = a->runtime.get();
    if (rt && (rt->controller_id != a->controller->instance_id || rt->data != data_of(a->controller))) {
        a->runtime.reset();
        rt = nullptr;
    }
    if (!rt) {
        init_runtime(a);
        rt = a->runtime.get();
    }
    return rt;
}

// ---- evaluation ----

struct LayerMotions {
    std::vector<Contribution> list;
    // The weights of the layer's current (0) and next (1) states, and whether each writes defaults.
    float state_weight[2] = {1, 0};
    bool state_wd[2] = {true, true};
    // The part of the layer's weight whose state writes defaults: what properties no state of the layer animates
    // get of their default.
    float wd_weight = 1;
};

void gather(Animator* a, AnimatorRuntime& rt, int32_t layer, LayerMotions& out, std::vector<Leaf>& leaves) {
    out.list.clear();
    out.state_weight[0] = 1, out.state_weight[1] = 0;
    out.state_wd[0] = out.state_wd[1] = true;
    out.wd_weight = 1;
    const StateMachine* sm = machine_of(rt, layer);
    const MachineRuntime* m = machine_rt(rt, layer);
    if (!sm || !m) return;
    const uint32_t motion_set = rt.data->layers[size_t(layer)].motion_set;
    leaves.clear();
    // A state's clips. Weight 0 (a transition's first step, a state left this step) still fires their events.
    auto add = [&](const Playing& p, float sw, uint8_t which) {
        const State* st = state_at(*sm, p.state);
        if (!st) return;
        state_leaves(rt, *st, motion_set, leaves);
        float offset = st->cycle_offset;
        if (st->cycle_offset_param != 0xffffffffu && st->cycle_offset_param != 0)
            offset = param_float(rt, st->cycle_offset_param);
        const bool events_only = sw <= 0.0f;
        for (const Leaf& l : leaves) {
            AnimationClip* c = a->controller->resolve_clip(l.clip_index);
            if (!c || !c->data || l.weight <= 0.0f) continue;
            if (events_only && c->data->events.empty()) continue;
            out.list.push_back({c, c->data, events_only ? 0.0f : sw * l.weight, p.prev, p.time, p.fresh, c->loop_time,
                                c->length, offset + l.cycle_offset, which, events_only});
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

struct PendingEvent {
    int32_t go_id;
    std::shared_ptr<const ClipData> data;
    size_t index;
    int32_t clip_id;
};

void collect_events(const Animator* a, const Contribution& c, std::vector<PendingEvent>& out) {
    const ClipData& d = *c.data;
    if (d.events.empty() || c.length <= 0.0f) return;
    float lo = c.prev_nt + c.cycle_offset, hi = c.nt + c.cycle_offset;
    if (hi < lo) return;  // played backwards: no events (not modelled)
    bool inclusive = c.fresh;
    if (!c.loop) {
        lo = std::clamp(lo, 0.0f, 1.0f);
        hi = std::clamp(hi, 0.0f, 1.0f);
        if (hi == lo && !inclusive) return;
        for (size_t i = 0; i < d.events.size(); i++) {
            const float e = d.events[i].time / c.length;
            if ((inclusive ? e >= lo : e > lo) && e <= hi) out.push_back({a->game_object->instance_id, c.data, i, c.clip->instance_id});
        }
        return;
    }
    // Looping: every crossing of k + e in (lo, hi], at most a few loops in one step.
    const float k0 = std::floor(lo), k1 = std::floor(hi);
    for (float k = k0; k <= k1 && k <= k0 + 4; k += 1.0f) {
        for (size_t i = 0; i < d.events.size(); i++) {
            const float e = k + d.events[i].time / c.length;
            if ((inclusive ? e >= lo : e > lo) && e <= hi) out.push_back({a->game_object->instance_id, c.data, i, c.clip->instance_id});
        }
    }
}

// Adds w * v into acc (a quaternion on the hemisphere of what acc holds so far, when `some` is set).
void add_weighted(const Slot& s, float* acc, bool some, const float* v, float w) {
    if (s.kind == Kind::Rotation && some) {
        const float dot = acc[0] * v[0] + acc[1] * v[1] + acc[2] * v[2] + acc[3] * v[3];
        const float sign = dot < 0 ? -1.0f : 1.0f;
        for (int i = 0; i < 4; i++) acc[i] += sign * w * v[i];
    } else {
        for (int i = 0; i < s.width; i++) acc[i] += w * v[i];
    }
}

// `ref`: the clip's reference pose for an additive layer (null otherwise).
void accumulate(Slot& s, uint32_t stamp, const float* v, const float* ref, float w, bool discrete_obj, int32_t obj,
                uint8_t state) {
    if (s.layer_stamp != stamp) {
        s.layer_stamp = stamp;
        s.acc[0] = s.acc[1] = s.acc[2] = s.acc[3] = 0;
        s.ref_acc[0] = s.ref_acc[1] = s.ref_acc[2] = s.ref_acc[3] = 0;
        s.w = 0;
        s.w_state[0] = s.w_state[1] = 0;
        s.obj = 0;
        s.obj_w = -1;
    }
    if (state < 2) s.w_state[state] += w;
    if (discrete_obj || s.discrete) {
        if (w > s.obj_w) {
            s.obj_w = w;
            s.obj = obj;
            std::memcpy(s.acc, v, sizeof(float) * s.width);
        }
        s.w += w;
        return;
    }
    add_weighted(s, s.acc, s.w > 0, v, w);
    if (ref) add_weighted(s, s.ref_acc, s.w > 0, ref, w);
    s.w += w;
}

void normalize_quat(float* q) {
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 1e-8f)
        for (int i = 0; i < 4; i++) q[i] /= n;
    else
        q[0] = q[1] = q[2] = 0, q[3] = 1;
}

bool renderer_visible(Object* o, const std::vector<Camera*>& cams) {
    auto* r = static_cast<render::Renderer*>(o);
    if (!r->enabled || !r->game_object || !player::active_in_hierarchy(r->game_object)) return false;
    Vector3 c, e;
    r->compute_world_bounds(c, e);
    for (Camera* cam : cams) {
        if (!cam->enabled || !cam->game_object || !player::active_in_hierarchy(cam->game_object)) continue;
        if (!(cam->culling_mask & (1u << (r->game_object->layer & 31)))) continue;
        if (!cam->orthographic) return true;
        Transform* ct = cam->game_object->transform();
        if (!ct) return true;
        const Vector3 cp = ct->position();
        const float aspect = player::state.screen_height > 0
                                 ? float(player::state.screen_width) * cam->rect.width /
                                       (float(player::state.screen_height) * cam->rect.height)
                                 : 1.0f;
        const float hh = cam->orthographic_size, hw = hh * aspect;
        if (std::fabs(c.x - cp.x) <= hw + e.x && std::fabs(c.y - cp.y) <= hh + e.y) return true;
    }
    return false;
}

bool animator_visible(const AnimatorRuntime& rt) {
    const std::vector<Camera*> cams = player::cameras();
    for (int32_t id : rt.renderers) {
        Object* o = find_object(id);
        if (o && !o->destroying && renderer_visible(o, cams)) return true;
    }
    return false;
}

void send_event(GameObject* go, const ClipData& d, const Event& e, const AnimationClip* clip);

// Whether the scene's value of a slot is still the one this Animator last wrote there (as the scene stores it: a
// bool as on/off, an integer field rounded).
bool scene_is_ours(const Slot& s, const float* cur, int32_t cur_obj) {
    if (!s.has_wrote) return false;
    switch (s.kind) {
        case Kind::Active:
        case Kind::BehaviourEnabled:
        case Kind::RendererEnabled: return (cur[0] > 0.5f) == (s.wrote[0] > 0.5f);
        case Kind::Sprite:
        case Kind::MaterialRef:
        case Kind::ManagedObject: return cur_obj == s.wrote_obj;
        case Kind::ManagedValue:
            if (s.vtype == VType::Bool) return (cur[0] > 0.5f) == (s.wrote[0] > 0.5f);
            if (s.vtype != VType::F32 && s.vtype != VType::F64) return std::lround(cur[0]) == std::lround(s.wrote[0]);
            break;
        default: break;
    }
    for (int i = 0; i < s.width; i++)
        if (std::fabs(cur[i] - s.wrote[i]) > 1e-5f * std::max(1.0f, std::fabs(s.wrote[i]))) return false;
    return true;
}

// The value under this Animator's upper layers is known (the base layer's result, or the default it writes).
void set_hold(Slot& s, const float* v, int32_t obj) {
    std::memcpy(s.hold, v, sizeof s.hold);
    s.hold_obj = obj;
    s.hold_valid = true;
}

// What a property is when no state drives it: its default for the part `wd` (0..1) of the weight whose states write
// defaults, the value it holds apart from this Animator for the rest (a state without write defaults leaves it
// alone). That held value is the scene's, except where the scene still shows this Animator's own last write:
// then it is the value held before (Slot::hold), never the Animator's previous result.
void rest_value(Slot& s, float wd, float v[4], int32_t* obj) {
    if (wd >= 1.0f) {
        std::memcpy(v, s.def, sizeof s.def);
        *obj = s.def_obj;
        set_hold(s, s.def, s.def_obj);
        return;
    }
    if (Object* o = slot_target(s)) {
        float cur[4];
        int32_t cur_obj;
        read_slot(s, o, cur, &cur_obj);
        if (!s.hold_valid || !scene_is_ours(s, cur, cur_obj)) {
            std::memcpy(s.hold, cur, sizeof s.hold);
            s.hold_obj = cur_obj;
            s.hold_valid = true;
        }
        std::memcpy(v, s.hold, sizeof s.hold);
        *obj = s.hold_obj;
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
    for (int i = 0; i < 4; i++) v[i] += (s.def[i] - v[i]) * wd;
    if (s.kind == Kind::Rotation) normalize_quat(v);
}

// Marks a runtime as evaluating for the scope: scripts evaluate() calls can't start another evaluation of it.
struct EvaluatingScope {
    AnimatorRuntime* rt;
    explicit EvaluatingScope(AnimatorRuntime* r) : rt(r) { rt->evaluating = true; }
    ~EvaluatingScope() { rt->evaluating = false; }
};

struct AnimLaneScratch {
    std::vector<uint8_t> stepped;
    LayerMotions motions;
    std::vector<Leaf> leaves;
    std::vector<float> values;
    std::vector<float> ref_values;
    std::vector<int32_t> touched;
};

AnimLaneScratch g_anim_scratch[jobs::kMaxLanes];

struct PoseOutput {
    uint32_t out_stamp = 0;
    float base_wd = 1.0f;
    Vector3 root_delta{0, 0, 0};
    std::vector<PendingEvent> events;
};

// Pure CPU pose computation (state machine advance + clip sampling + layer blending + event collection).
// When worker_mode is true, refuses any operation that touches the scene or lazy asset loading (unbound
// override clip, unresolved PPtr, or multi-layer rest_value needing a scene read) and returns false so
// the main thread can replay this Animator synchronously.
bool evaluate_pose(Animator* a, AnimatorRuntime& rt, float dt, AnimLaneScratch& sc, PoseOutput& out, bool worker_mode) {
    const float step = dt * a->speed;
    const size_t nlayers = rt.data->layers.size();
    sc.stepped.assign(rt.machines.size(), 0);
    for (size_t l = 0; l < nlayers; l++) {
        const uint32_t m = rt.data->layers[l].state_machine;
        if (m >= sc.stepped.size() || sc.stepped[m]) continue;
        sc.stepped[m] = 1;
        step_machine(a, rt, int32_t(l), step);
    }
    // Every layer has seen this step's triggers: those a transition took are reset now.
    flush_triggers(rt);

    // Motions of every layer, blended into the slots.
    // Stamps mark which pass last touched a slot: one for the frame's result, one per layer pass, never reused.
    const uint32_t out_stamp = ++rt.stamp;
    out.out_stamp = out_stamp;
    out.root_delta = {0, 0, 0};
    out.base_wd = 1.0f;
    out.events.clear();
    for (size_t l = 0; l < nlayers; l++) {
        const float lw = rt.layer_weights[l];
        gather(a, rt, int32_t(l), sc.motions, sc.leaves);
        if (l == 0) out.base_wd = sc.motions.wd_weight;
        const bool composes = l == 0 || lw > 0.0f;  // a layer at weight 0 changes nothing
        const uint32_t layer_stamp = ++rt.stamp;
        sc.touched.clear();
        for (const Contribution& c : sc.motions.list) {
            if (a->fire_events && composes) collect_events(a, c, out.events);
            if (c.events_only || !composes) continue;
            auto cs = rt.clip_slots.find(c.clip->instance_id);
            if (cs == rt.clip_slots.end()) {
                if (worker_mode) return false;
                // A clip not seen at bind time (an override set later): bind it now.
                std::vector<int32_t> per;
                for (const Binding& b : c.data->bindings) per.push_back(bind_one(a, rt, *c.data, b));
                cs = rt.clip_slots.emplace(c.clip->instance_id, std::move(per)).first;
            }
            const ClipData& d = *c.data;
            if (d.bindings.empty()) continue;
            sc.values.resize(d.curve_count());
            const float t = clip_time(c, c.nt);
            d.sample(t, sc.values.data());
            // An additive layer adds each clip's difference from its reference pose, its first frame (Unity's default
            // additive reference pose).
            const bool additive = l > 0 && rt.data->layers[l].blending == kLayerAdditive;
            if (additive) {
                sc.ref_values.resize(d.curve_count());
                d.sample(0.0f, sc.ref_values.data());
            }
            for (size_t bi = 0; bi < d.bindings.size() && bi < cs->second.size(); bi++) {
                const int32_t si = cs->second[bi];
                if (si < 0) continue;
                Slot& s = rt.slots[size_t(si)];
                const Binding& b = d.bindings[bi];
                if (s.kind == Kind::Root) {
                    const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                    const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                    const float w = c.weight * (l == 0 ? 1.0f : lw);
                    out.root_delta.x += (p1.x - p0.x) * w;
                    out.root_delta.y += (p1.y - p0.y) * w;
                    out.root_delta.z += (p1.z - p0.z) * w;
                    continue;
                }
                float v[4] = {0, 0, 0, 0}, ref[4] = {0, 0, 0, 0};
                int32_t obj = 0;
                auto value_of = [&](const std::vector<float>& vals, float* dst) {
                    if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                        const Quaternion q = euler_to_quat(vals[b.first_curve], vals[b.first_curve + 1],
                                                           vals[b.first_curve + 2]);
                        dst[0] = q.x, dst[1] = q.y, dst[2] = q.z, dst[3] = q.w;
                    } else {
                        for (int k = 0; k < b.curves && k < 4; k++) dst[k] = vals[b.first_curve + uint32_t(k)];
                        if (s.kind == Kind::Rotation) normalize_quat(dst);
                    }
                };
                if (b.is_pptr) {
                    const int32_t pidx = int32_t(std::lround(sc.values[b.first_curve]));
                    if (worker_mode) {
                        if (!d.try_resolve_pptr_cached(pidx, obj)) return false;
                    } else {
                        Object* o = d.resolve_pptr(pidx);
                        obj = o ? o->instance_id : 0;
                    }
                } else {
                    value_of(sc.values, v);
                    if (additive) value_of(sc.ref_values, ref);
                }
                if (s.layer_stamp != layer_stamp) sc.touched.push_back(si);
                accumulate(s, layer_stamp, v, additive && !b.is_pptr ? ref : nullptr, c.weight, b.is_pptr, obj,
                           c.state);
            }
        }
        // This layer's values over the layers below.
        for (int32_t si : sc.touched) {
            Slot& s = rt.slots[size_t(si)];
            // The weight the layer's states leave to the default: what each state that writes defaults doesn't
            // animate of this property. A state that doesn't write defaults leaves its part to the others.
            float wd_rest = 0;
            for (int k = 0; k < 2; k++)
                if (sc.motions.state_wd[k]) wd_rest += std::max(0.0f, sc.motions.state_weight[k] - s.w_state[k]);
            // The layer's value from an accumulation: the weighted values, plus the default for wd_rest.
            auto layer_value = [&](const float* acc, float* dst) {
                const float total = s.w + wd_rest;
                if (s.kind == Kind::Rotation) {
                    const float dot = acc[0] * s.def[0] + acc[1] * s.def[1] + acc[2] * s.def[2] + acc[3] * s.def[3];
                    const float sign = dot < 0 ? -1.0f : 1.0f;
                    for (int i = 0; i < 4; i++) dst[i] = acc[i] + sign * wd_rest * s.def[i];
                } else {
                    for (int i = 0; i < 4; i++) dst[i] = acc[i] + wd_rest * s.def[i];
                }
                if (total > 0)
                    for (int i = 0; i < 4; i++) dst[i] /= total;
                else
                    std::memcpy(dst, s.def, sizeof s.def);
                if (s.kind == Kind::Rotation) normalize_quat(dst);
            };
            const bool additive = l > 0 && rt.data->layers[l].blending == kLayerAdditive;
            float lv[4], ref[4];
            int32_t lobj = s.obj;
            if (s.discrete) {
                std::memcpy(lv, s.acc, sizeof lv);
                if (wd_rest > s.w) {
                    std::memcpy(lv, s.def, sizeof lv);
                    lobj = s.def_obj;
                }
                std::memcpy(ref, lv, sizeof ref);
            } else {
                layer_value(s.acc, lv);
                if (additive) layer_value(s.ref_acc, ref);
            }
            const bool below = s.out_stamp == out_stamp;
            float base[4];
            int32_t base_obj;
            if (below) {
                std::memcpy(base, s.out, sizeof base);
                base_obj = s.out_obj;
            } else if (l > 0) {
                if (worker_mode && out.base_wd < 1.0f) return false;
                rest_value(s, out.base_wd, base, &base_obj);  // what the base layer leaves there
            } else {
                std::memcpy(base, s.def, sizeof base);
                base_obj = s.def_obj;
            }
            if (l == 0) set_hold(s, lv, lobj);
            float res[4];
            int32_t res_obj = lobj;
            if (l == 0 || (lw >= 1.0f && rt.data->layers[l].blending == kLayerOverride)) {
                std::memcpy(res, lv, sizeof res);
            } else if (additive) {
                if (s.discrete) {
                    std::memcpy(res, base, sizeof res);
                    res_obj = lw >= 0.5f ? lobj : base_obj;
                } else if (s.kind == Kind::Rotation) {
                    // base * (inverse(reference) * value), the difference scaled by the weight from identity.
                    const Quaternion r{-ref[0], -ref[1], -ref[2], ref[3]};
                    const Quaternion q = r * Quaternion{lv[0], lv[1], lv[2], lv[3]};
                    float dq[4] = {q.x * lw, q.y * lw, q.z * lw, (q.w < 0 ? -1.0f : 1.0f) * (1 - lw) + q.w * lw};
                    normalize_quat(dq);
                    const Quaternion o = Quaternion{base[0], base[1], base[2], base[3]} * Quaternion{dq[0], dq[1], dq[2], dq[3]};
                    res[0] = o.x, res[1] = o.y, res[2] = o.z, res[3] = o.w;
                    normalize_quat(res);
                } else {
                    for (int i = 0; i < 4; i++) res[i] = base[i] + (lv[i] - ref[i]) * lw;
                }
            } else {
                if (s.kind == Kind::Rotation) {
                    const float dot = base[0] * lv[0] + base[1] * lv[1] + base[2] * lv[2] + base[3] * lv[3];
                    const float sign = dot < 0 ? -1.0f : 1.0f;
                    for (int i = 0; i < 4; i++) res[i] = base[i] * (1 - lw) + sign * lv[i] * lw;
                    normalize_quat(res);
                } else {
                    for (int i = 0; i < 4; i++) res[i] = base[i] + (lv[i] - base[i]) * lw;
                }
                if (s.discrete) res_obj = lw >= 0.5f ? lobj : base_obj;
            }
            std::memcpy(s.out, res, sizeof res);
            s.out_obj = res_obj;
            s.out_stamp = out_stamp;
        }
    }
    return true;
}

template <class OnSideEffect>
void apply_pose(Animator* a, AnimatorRuntime* rt, float dt, float time_scale, bool unscaled, bool write,
                const PoseOutput& out, OnSideEffect&& on_side_effect) {
    const int32_t id = a->instance_id;
    auto still_ours = [&]() { return find_object(id) == a && a->runtime.get() == rt; };

    // Root motion.
    rt->delta_position = {0, 0, 0};
    rt->velocity = {0, 0, 0};
    if (rt->root_motion && a->game_object) {
        if (Transform* t = a->game_object->transform()) {
            const Vector3 wd = t->transform_vector(out.root_delta);
            rt->delta_position = wd;
            const float ts = unscaled ? 1.0f : time_scale;
            if (dt > 0.0f) rt->velocity = {wd.x / dt * ts, wd.y / dt * ts, wd.z / dt * ts};
        }
    }

    // The scene. Properties no layer animated get what the base layer's states leave them (rest_value).
    if (write) {
        std::vector<int32_t> applied_scripts;
        for (size_t si = 0; si < rt->slots.size(); si++) {
            Slot& s = rt->slots[si];
            if (s.kind == Kind::Root) continue;
            const bool animated = s.out_stamp == out.out_stamp;
            if (!animated && out.base_wd <= 0.0f) continue;
            Object* o = slot_target(s);
            if (!o) continue;
            float v[4];
            int32_t obj;
            if (animated) {
                std::memcpy(v, s.out, sizeof v);
                obj = s.out_obj;
            } else {
                rest_value(s, out.base_wd, v, &obj);
            }
            std::memcpy(s.wrote, v, sizeof s.wrote);
            s.wrote_obj = obj;
            s.has_wrote = true;
            const Kind kind = s.kind;
            const int32_t target = s.target;
            if ((kind == Kind::Active && static_cast<GameObject*>(o)->active_self() != (v[0] > 0.5f)) ||
                (kind == Kind::BehaviourEnabled && static_cast<Behaviour*>(o)->enabled != (v[0] > 0.5f)) ||
                kind == Kind::Registered) {
                on_side_effect();
            }
            const bool changed = write_slot(s, o, v, obj);
            if (changed && (kind == Kind::ManagedValue || kind == Kind::ManagedObject)) applied_scripts.push_back(target);
            // A write may run scripts (OnEnable, OnDisable): the Animator may be gone.
            if (!still_ours()) return;
        }
        // Scripts whose fields were animated hear OnDidApplyAnimationProperties (uGUI's Graphic redraws).
        if (!applied_scripts.empty()) {
            on_side_effect();
            std::sort(applied_scripts.begin(), applied_scripts.end());
            applied_scripts.erase(std::unique(applied_scripts.begin(), applied_scripts.end()), applied_scripts.end());
            for (int32_t sid : applied_scripts) {
                Object* o = find_object(sid);
                Il2CppObject* w = o ? managed::bound_wrapper(o) : nullptr;
                const MethodInfo* m = w ? cached_method(o->managed_class.load(), "OnDidApplyAnimationProperties") : nullptr;
                if (m) managed::invoke(m, w, nullptr, "OnDidApplyAnimationProperties");
                if (!still_ours()) return;
            }
        }
    }

    // OnAnimatorMove, or the motion applied to the Transform.
    if (rt->root_motion && a->game_object) {
        if (rt->has_on_animator_move) {
            on_side_effect();
            std::vector<int32_t> scripts;
            for (Component* c : a->game_object->components)
                if (c && c->class_id == ClassID::MonoBehaviour) scripts.push_back(c->instance_id);
            for (int32_t sid : scripts) {
                auto* mb = dynamic_cast<MonoBehaviour*>(find_object(sid));
                if (!mb || !mb->enabled || !mb->managed_class.load()) continue;
                const MethodInfo* m = cached_method(mb->managed_class.load(), "OnAnimatorMove");
                Il2CppObject* w = m ? managed::bound_wrapper(mb) : nullptr;
                if (w) managed::invoke(m, w, nullptr, "OnAnimatorMove");
                if (!still_ours()) return;
            }
        } else if (a->apply_root_motion) {
            if (Transform* t = a->game_object->transform()) {
                const Vector3 p = t->position();
                t->set_position({p.x + rt->delta_position.x, p.y + rt->delta_position.y, p.z + rt->delta_position.z});
            }
        }
    }

    for (MachineRuntime& m : rt->machines) {
        m.cur.fresh = false;
        m.next.fresh = false;
        m.dropped.clear();
    }

    // Animation events, after the pose is written. Each receiver is looked up again: a handler may destroy the next.
    if (!out.events.empty()) {
        on_side_effect();
        for (const PendingEvent& pe : out.events) {
            auto* go = dynamic_cast<GameObject*>(find_object(pe.go_id));
            if (!go || go->destroying) break;
            const Event& e = pe.data->events[pe.index];
            if (g_event_observer) g_event_observer(go, e);
            send_event(go, *pe.data, e, dynamic_cast<AnimationClip*>(find_object(pe.clip_id)));
        }
    }
}

// One step of one Animator: the state machines, then the scene. `dt` is already the Animator's own time step.
//
// Lifetime: scripts run from here (OnEnable and OnDisable through the writes, OnDidApplyAnimationProperties,
// OnAnimatorMove, events) may destroy the Animator, replace its controller or runtime, or call into it again.
// `hold` keeps the runtime alive for the whole step, slots are walked by index, and after every managed call the
// step goes on only while the Animator is alive (find_object: a destroyed one is retired, its memory kept until the
// frame's flush, core/object.h) and still has this runtime. A nested Update() of the same runtime is ignored.
void evaluate(Animator* a, float dt, float time_scale, bool unscaled) {
    if (!runtime(a)) return;
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (rt->evaluating) return;
    EvaluatingScope scope(rt);
    if (!rt->bound) bind(a, *rt);

    bool write = true;
    if (a->culling_mode != 0 && !animator_visible(*rt)) {
        if (a->culling_mode == 2) return;  // CullCompletely: nothing moves
        write = false;                     // CullUpdateTransforms: the state machines run, nothing is written
    }

    PoseOutput out;
    evaluate_pose(a, *rt, dt, g_anim_scratch[0], out, false);
    apply_pose(a, rt, dt, time_scale, unscaled, write, out, [] {});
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

Il2CppObject* make_event_object(const ClipData& d, const Event& e, const AnimationClip* clip) {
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
    Object* obj = d.resolve(e.object_file_id, e.object_path_id);
    set("m_ObjectReferenceParameter", obj ? managed::wrapper_of(obj) : nullptr, true);
    set("m_FloatParameter", &e.float_param, false);
    set("m_IntParameter", &e.int_param, false);
    set("m_MessageOptions", &e.message_options, false);
    const int32_t source = 2;  // AnimationEventSource.Animator
    set("m_Source", &source, false);
    (void)clip;
    return o;
}

void send_event(GameObject* go, const ClipData& d, const Event& e, const AnimationClip* clip) {
    if (e.function.empty()) return;
    std::vector<int32_t> scripts;
    for (Component* c : go->components)
        if (c && c->class_id == ClassID::MonoBehaviour) scripts.push_back(c->instance_id);
    bool received = false;
    for (int32_t sid : scripts) {
        auto* mb = dynamic_cast<MonoBehaviour*>(find_object(sid));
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
                Object* o = d.resolve(e.object_file_id, e.object_path_id);
                args[0] = o ? managed::wrapper_of(o) : nullptr;
                break;
            }
            case ParamKind::Event: args[0] = make_event_object(d, e, clip); break;
            case ParamKind::Unsupported: continue;
        }
        managed::invoke(r.method, w, r.kind == ParamKind::None ? nullptr : args, "AnimationEvent");
    }
    if (!received && e.message_options == 0) {
        RWARN_ONCE_KEY("anim", e.function.c_str(), "'%s' AnimationEvent '%s' on clip %s has no receiver",
                       go->name.c_str(), e.function.c_str(), clip ? clip->name.c_str() : "?");
    }
}

inline bool animator_runs(const Animator* a) {
    return a && !a->destroying && !a->persistent_asset && a->enabled && a->game_object &&
           !a->game_object->persistent_asset && !a->game_object->destroying && player::active_in_hierarchy(a->game_object);
}

// An Animator that stopped running since the last frame loses its state unless keepAnimatorStateOnDisable is set
// (Unity drops its playables in OnDisable), and writes its defaults first when writeDefaultValuesOnDisable is.
void note_inactive(Animator* a) {
    AnimatorRuntime* raw = a->runtime.get();
    if (!raw || !raw->was_active) return;
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    rt->was_active = false;
    if (a->write_defaults_on_disable) {
        const int32_t id = a->instance_id;
        write_defaults(a);
        // The writes may run OnEnable/OnDisable, which may destroy the Animator or give it another controller (and
        // runtime): then this one is no longer the Animator's to drop or keep.
        if (find_object(id) != a || a->runtime.get() != rt) return;
    }
    if (!a->keep_state_on_disable) a->runtime.reset();
    else rt->bound = false;
}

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
        collect_paths(root, "", rt.paths, 0);
    }

    const uint32_t out_stamp = ++rt.stamp;
    std::vector<float> values;
    for (const std::vector<TimelineSample>& layer : tl->layers) {
        const uint32_t layer_stamp = ++rt.stamp;
        std::vector<int32_t> touched;
        for (const TimelineSample& smp : layer) {
            auto* clip = dynamic_cast<AnimationClip*>(find_object(smp.clip_id));
            if (!clip || clip->destroying || !clip->data || smp.weight <= 0.0f) continue;
            auto cs = rt.clip_slots.find(clip->instance_id);
            if (cs == rt.clip_slots.end()) {
                std::vector<int32_t> per;
                per.reserve(clip->data->bindings.size());
                for (const Binding& b : clip->data->bindings) per.push_back(bind_one(a, rt, *clip->data, b));
                static const bool trace = std::getenv("RADICAL_ANIM_TRACE") != nullptr;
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
                        cached = bind_one(a, rt, d, b);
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
                if (s.layer_stamp != layer_stamp) touched.push_back(si);
                accumulate(s, layer_stamp, v, nullptr, smp.weight, b.is_pptr, obj, 0);
            }
            if (root_ps >= 0) {
                Slot& s = rt.slots[size_t(root_ps)];
                const float v[4] = {root_pos.x, root_pos.y, root_pos.z, 0};
                if (s.layer_stamp != layer_stamp) touched.push_back(root_ps);
                accumulate(s, layer_stamp, v, nullptr, smp.weight, false, 0, 0);
            }
            if (root_qs >= 0) {
                Slot& s = rt.slots[size_t(root_qs)];
                float v[4] = {root_rot.x, root_rot.y, root_rot.z, root_rot.w};
                normalize_quat(v);
                if (s.layer_stamp != layer_stamp) touched.push_back(root_qs);
                accumulate(s, layer_stamp, v, nullptr, smp.weight, false, 0, 0);
            }
        }
        for (int32_t si : touched) {
            Slot& s = rt.slots[size_t(si)];
            float base[4];
            int32_t base_obj;
            if (s.out_stamp == out_stamp) {
                std::memcpy(base, s.out, sizeof base);
                base_obj = s.out_obj;
            } else {
                std::memcpy(base, s.def, sizeof base);
                base_obj = s.def_obj;
            }
            const float w = std::min(1.0f, s.w);
            float res[4];
            int32_t res_obj = base_obj;
            if (s.discrete) {
                std::memcpy(res, base, sizeof res);
                if (w >= 0.5f) {
                    std::memcpy(res, s.acc, sizeof res);
                    res_obj = s.obj;
                }
            } else {
                float lv[4];
                for (int i = 0; i < 4; i++) lv[i] = s.w > 0 ? s.acc[i] / s.w : base[i];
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
            std::memcpy(s.out, res, sizeof res);
            s.out_obj = res_obj;
            s.out_stamp = out_stamp;
        }
    }

    // The scene: every property the tracks' clips bind, the default where no clip animates it now.
    std::vector<int32_t> applied_scripts;
    for (size_t si = 0; si < rt.slots.size(); si++) {
        Slot& s = rt.slots[si];
        if (s.kind == Kind::Root) continue;
        Object* o = slot_target(s);
        if (!o) continue;
        const bool animated = s.out_stamp == out_stamp;
        float v[4];
        std::memcpy(v, animated ? s.out : s.def, sizeof v);
        const int32_t obj = animated ? s.out_obj : s.def_obj;
        const Kind kind = s.kind;
        const int32_t target = s.target;
        const bool changed = write_slot(s, o, v, obj);
        if (changed && (kind == Kind::ManagedValue || kind == Kind::ManagedObject)) applied_scripts.push_back(target);
        if (!still_ours()) return;
    }
    std::sort(applied_scripts.begin(), applied_scripts.end());
    applied_scripts.erase(std::unique(applied_scripts.begin(), applied_scripts.end()), applied_scripts.end());
    for (int32_t sid : applied_scripts) {
        Object* o = find_object(sid);
        Il2CppObject* w = o ? managed::bound_wrapper(o) : nullptr;
        const MethodInfo* m = w ? cached_method(o->managed_class.load(), "OnDidApplyAnimationProperties") : nullptr;
        if (m) managed::invoke(m, w, nullptr, "OnDidApplyAnimationProperties");
        if (!still_ours()) return;
    }
}

bool director_alive(int32_t id) {
    Object* o = find_object(id);
    return o && !o->destroying && o->class_id == ClassID::PlayableDirector;
}

// The Animators directors hold, once the controllers have run: a destroyed director's Animators are let go
// (release_timeline); the others get the pose set for this frame, in creation order.
void apply_timelines() {
    std::vector<int32_t>& reg = timeline_animators();
    if (reg.empty()) return;
    std::vector<Animator*> anims;
    std::vector<std::pair<Animator*, int32_t>> orphaned;
    for (size_t i = 0; i < reg.size();) {
        auto* a = dynamic_cast<Animator*>(find_object(reg[i]));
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
        auto* a = dynamic_cast<Animator*>(find_object(orphan_ids[i]));
        if (a && a->timeline) release_timeline(a, a->timeline->director_id);
    }
    std::sort(anims.begin(), anims.end(), [](const Animator* x, const Animator* y) { return x->creation < y->creation; });
    std::vector<int32_t> ids;
    for (Animator* a : anims) ids.push_back(a->instance_id);
    for (int32_t id : ids) {
        auto* a = dynamic_cast<Animator*>(find_object(id));
        if (!a || a->destroying || !a->timeline) continue;
        if (!animator_runs(a)) {
            a->timeline->pending = false;
            continue;
        }
        apply_timeline(a);
    }
}

// Every Animator by creation, kept until one is made or destroyed (class_generation), so an update doesn't collect and
// sort them all again. A pass holds its list for the whole loop: Animators made during it wait for the next pass, and
// one retired during it is skipped (is_destroyed()); the graveyard keeps its memory until the frame's end, and a
// retirement changes the generation, so no list outlives it into the next frame.
std::shared_ptr<const std::vector<Animator*>> animators_by_creation() {
    static ClassCache<Animator> cache(ClassID::Animator);
    return cache.get_filtered(
        [](const Animator* a) {
            return a && !a->persistent_asset && (!a->game_object || !a->game_object->persistent_asset);
        },
        [](const Animator* x, const Animator* y) { return x->creation < y->creation; });
}

// The controller's first run after a director let go of its Animator (release_timeline): what only the tracks
// animated goes back to its value from before they bound, then the controller writes its own output.
void write_released_defaults(Animator* a) {
    const std::shared_ptr<TimelineRuntime> hold = std::move(a->released_timeline);
    if (!hold || !hold->rt.bound) return;
    const int32_t id = a->instance_id;
    for (const Slot& s : hold->rt.slots) {
        if (s.kind == Kind::Root) continue;
        if (Object* o = slot_target(s)) write_slot(s, o, s.def, s.def_obj);
        if (find_object(id) != a) return;
    }
}

struct MachineUndo {
    Playing cur, next;
    bool in_transition = false;
    float progress = 0;
    float elapsed = 0;
    float duration = 0;
    bool fixed = false;
    int32_t interruption = kInterruptNone;
    bool ordered = true;
    int32_t source_index = -1;
    bool any_state = false;
    uint32_t full_path = 0, name = 0, user_name = 0;
    bool started = false;
    bool entry_pending = false;
};

struct SlotUndo {
    float hold[4];
    int32_t hold_obj;
    bool hold_valid;
    float out[4];
    int32_t out_obj;
    uint32_t out_stamp;
};

struct AnimCandidate {
    Animator* a = nullptr;
    float dt = 0.0f;
    bool unscaled = false;
    bool write = true;
};

struct AnimJob {
    Animator* a = nullptr;
    std::shared_ptr<AnimatorRuntime> hold;
    float dt = 0.0f;
    bool unscaled = false;
    bool write = true;
    bool fallback = false;
    bool restored = false;
    // Snapshot of mutable pre-step state for exact rollback if an earlier Animator triggers side effects.
    uint32_t mach_begin = 0, mach_count = 0;
    uint32_t bval_begin = 0, bval_count = 0;
    uint32_t trig_begin = 0, trig_count = 0;
    uint32_t slot_begin = 0, slot_count = 0;
    uint32_t saved_stamp = 0;
    PoseOutput out;
};

struct AnimBatchState {
    std::vector<AnimCandidate> candidates;
    std::vector<AnimJob> jobs;
    uint32_t job_count = 0;
    std::vector<MachineUndo> undo_machines;
    std::vector<uint8_t> undo_bval;
    std::vector<int32_t> undo_triggers;
    std::vector<SlotUndo> undo_slots;
    bool busy = false;
};

AnimBatchState g_anim_batch;

void restore_anim_job(AnimBatchState& batch, AnimJob& job) {
    if (job.restored || !job.hold) return;
    job.restored = true;
    AnimatorRuntime& rt = *job.hold;
    if (rt.machines.size() == job.mach_count) {
        for (uint32_t i = 0; i < job.mach_count; i++) {
            const MachineUndo& u = batch.undo_machines[job.mach_begin + i];
            MachineRuntime& m = rt.machines[i];
            m.cur = u.cur;
            m.next = u.next;
            m.in_transition = u.in_transition;
            m.progress = u.progress;
            m.elapsed = u.elapsed;
            m.duration = u.duration;
            m.fixed = u.fixed;
            m.interruption = u.interruption;
            m.ordered = u.ordered;
            m.source_index = u.source_index;
            m.any_state = u.any_state;
            m.full_path = u.full_path;
            m.name = u.name;
            m.user_name = u.user_name;
            m.started = u.started;
            m.entry_pending = u.entry_pending;
            m.dropped.clear();
        }
    }
    if (rt.bval.size() == job.bval_count && job.bval_count > 0) {
        std::memcpy(rt.bval.data(), batch.undo_bval.data() + job.bval_begin, job.bval_count);
    }
    rt.fired_triggers.assign(batch.undo_triggers.begin() + job.trig_begin,
                             batch.undo_triggers.begin() + job.trig_begin + job.trig_count);
    // Never rewind rt.stamp: keep stamps strictly monotonic so aborted speculative layer_stamps can never collide
    // with a synchronous replay's layer_stamp / out_stamp.
    if (rt.slots.size() == job.slot_count) {
        for (uint32_t i = 0; i < job.slot_count; i++) {
            Slot& s = rt.slots[i];
            const SlotUndo& u = batch.undo_slots[job.slot_begin + i];
            std::memcpy(s.hold, u.hold, sizeof s.hold);
            s.hold_obj = u.hold_obj;
            s.hold_valid = u.hold_valid;
            std::memcpy(s.out, u.out, sizeof s.out);
            s.out_obj = u.out_obj;
            s.out_stamp = u.out_stamp;
        }
    }
}

void update_mode(int which, float dt, float unscaled_dt, float time_scale) {
    static profile::Counter* const counter = profile::counter("anim: animators");
    profile::Scope timed(counter);
    const std::shared_ptr<const std::vector<Animator*>> anims = animators_by_creation();

    constexpr uint32_t kMinParallelAnimators = 16;
    bool any_released = false;
    if (jobs::worker_count() > 0 && !g_anim_batch.busy && anims->size() >= kMinParallelAnimators) {
        for (Animator* a : *anims) {
            if (a && !a->destroyed && !a->destroying && a->released_timeline) {
                any_released = true;
                break;
            }
        }
    }
    const bool can_parallel =
        jobs::worker_count() > 0 && !g_anim_batch.busy && anims->size() >= kMinParallelAnimators && !any_released;
    if (!can_parallel) {
        for (Animator* a : *anims) {
            if (a->destroyed || a->destroying) continue;
            const bool fixed = a->update_mode == 1;
            if ((which == 1) != fixed) continue;
            if (!animator_runs(a)) {
                note_inactive(a);
                continue;
            }
            AnimatorRuntime* rt = runtime(a);
            if (!rt) continue;
            rt->was_active = true;
            // A director holds it: Timeline's output replaces the controller, which keeps its state meanwhile.
            if (a->timeline) continue;
            if (a->released_timeline) {
                write_released_defaults(a);
                if (a->destroyed || a->destroying || !a->runtime) continue;
            }
            const bool unscaled = a->update_mode == 2;
            evaluate(a, unscaled ? unscaled_dt : dt, time_scale, unscaled);
        }
        return;
    }

    AnimBatchState& batch = g_anim_batch;
    batch.busy = true;
    struct BatchRelease {
        AnimBatchState& b;
        ~BatchRelease() {
            for (uint32_t i = 0; i < b.job_count; i++) b.jobs[i].hold.reset();
            b.job_count = 0;
            b.candidates.clear();
            b.undo_machines.clear();
            b.undo_bval.clear();
            b.undo_triggers.clear();
            b.undo_slots.clear();
            b.busy = false;
        }
    } release{batch};

    // Phase 1a (main thread): collect eligible Animators cheaply without snapshotting yet.
    for (Animator* a : *anims) {
        if (a->destroyed || a->destroying) continue;
        const bool fixed = a->update_mode == 1;
        if ((which == 1) != fixed) continue;
        if (!animator_runs(a)) {
            note_inactive(a);
            continue;
        }
        AnimatorRuntime* rt = runtime(a);
        if (!rt) continue;
        rt->was_active = true;
        if (a->timeline) continue;
        if (a->released_timeline) {
            write_released_defaults(a);
            if (a->destroyed || a->destroying || !a->runtime) continue;
            rt = a->runtime.get();
        }
        if (rt->evaluating) continue;
        if (!rt->bound) bind(a, *rt);
        bool write = true;
        if (a->culling_mode != 0 && !animator_visible(*rt)) {
            if (a->culling_mode == 2) continue;
            write = false;
        }
        const bool unscaled = a->update_mode == 2;
        batch.candidates.push_back({a, unscaled ? unscaled_dt : dt, unscaled, write});
    }

    const uint32_t njobs = uint32_t(batch.candidates.size());
    if (njobs == 0) return;

    // Below threshold: skip snapshot and worker dispatch entirely and evaluate inline.
    if (njobs < kMinParallelAnimators) {
        for (uint32_t i = 0; i < njobs; i++) {
            const AnimCandidate& c = batch.candidates[i];
            if (!c.a || c.a->destroyed || c.a->destroying || !animator_runs(c.a) || c.a->timeline) continue;
            evaluate(c.a, c.dt, time_scale, c.unscaled);
        }
        return;
    }

    // Phase 1b (main thread): snapshot mutable POD state for exact rollback on side effects.
    if (batch.jobs.size() < njobs) batch.jobs.resize(njobs);
    batch.job_count = njobs;
    for (uint32_t i = 0; i < njobs; i++) {
        const AnimCandidate& c = batch.candidates[i];
        Animator* a = c.a;
        AnimatorRuntime* rt = a->runtime.get();
        AnimJob& job = batch.jobs[i];
        job.a = a;
        job.hold = a->runtime;
        job.dt = c.dt;
        job.unscaled = c.unscaled;
        job.write = c.write;
        job.fallback = false;
        job.restored = false;
        job.saved_stamp = rt->stamp;
        job.mach_begin = uint32_t(batch.undo_machines.size());
        job.mach_count = uint32_t(rt->machines.size());
        for (const MachineRuntime& m : rt->machines) {
            batch.undo_machines.push_back({m.cur, m.next, m.in_transition, m.progress, m.elapsed, m.duration, m.fixed,
                                           m.interruption, m.ordered, m.source_index, m.any_state, m.full_path, m.name,
                                           m.user_name, m.started, m.entry_pending});
        }
        job.bval_begin = uint32_t(batch.undo_bval.size());
        job.bval_count = uint32_t(rt->bval.size());
        batch.undo_bval.insert(batch.undo_bval.end(), rt->bval.begin(), rt->bval.end());
        job.trig_begin = uint32_t(batch.undo_triggers.size());
        job.trig_count = uint32_t(rt->fired_triggers.size());
        batch.undo_triggers.insert(batch.undo_triggers.end(), rt->fired_triggers.begin(), rt->fired_triggers.end());
        job.slot_begin = uint32_t(batch.undo_slots.size());
        job.slot_count = uint32_t(rt->slots.size());
        for (const Slot& s : rt->slots) {
            SlotUndo u;
            std::memcpy(u.hold, s.hold, sizeof u.hold);
            u.hold_obj = s.hold_obj;
            u.hold_valid = s.hold_valid;
            std::memcpy(u.out, s.out, sizeof u.out);
            u.out_obj = s.out_obj;
            u.out_stamp = s.out_stamp;
            batch.undo_slots.push_back(u);
        }
    }

    // Phase 2 (parallel): advance state machines and sample/blend clips on worker lanes.
    const uint32_t lanes = jobs::lane_count();
    const uint32_t grain = std::max<uint32_t>(1u, njobs / (lanes * 4u));
    jobs::parallel_for(njobs, grain, [&batch](uint32_t begin, uint32_t end, uint32_t lane) {
        AnimLaneScratch& sc = g_anim_scratch[lane];
        for (uint32_t i = begin; i < end; i++) {
            AnimJob& job = batch.jobs[i];
            if (!evaluate_pose(job.a, *job.hold, job.dt, sc, job.out, true)) {
                job.fallback = true;
            }
        }
    });

    // Phase 3 (main thread, strict creation order): apply poses; if any Animator triggers a script/activity side
    // effect, roll back all subsequent speculative jobs before the callback runs and evaluate the tail synchronously.
    bool invalidated = false;
    auto invalidate_tail = [&](uint32_t from) {
        if (invalidated) return;
        invalidated = true;
        for (uint32_t j = from; j < njobs; j++) restore_anim_job(batch, batch.jobs[j]);
    };

    for (uint32_t i = 0; i < njobs; i++) {
        AnimJob& job = batch.jobs[i];
        if (invalidated) {
            Animator* a = job.a;
            if (!a || a->destroyed || a->destroying) continue;
            if (!animator_runs(a)) {
                note_inactive(a);
                continue;
            }
            if (a->timeline) continue;
            evaluate(a, job.dt, time_scale, job.unscaled);
            continue;
        }
        if (job.fallback) {
            restore_anim_job(batch, job);
            // Any fallback may bind/resolve/fire scripts: restore tail first so scripts see exact pre-step state.
            invalidate_tail(i + 1);
            evaluate(job.a, job.dt, time_scale, job.unscaled);
            continue;
        }
        EvaluatingScope scope(job.hold.get());
        apply_pose(job.a, job.hold.get(), job.dt, time_scale, job.unscaled, job.write, job.out,
                   [&] { invalidate_tail(i + 1); });
    }
}

}  // namespace

// ---- public API ----------------------------------------------------------------------------------------------

void Animator_ensure_initialized(Animator* a) { runtime(a); }

void update(float delta_time, float unscaled_delta_time, float time_scale) {
    update_mode(0, delta_time, unscaled_delta_time, time_scale);
    apply_timelines();
}

void update_fixed(float fixed_delta_time, float time_scale) { update_mode(1, fixed_delta_time, fixed_delta_time, time_scale); }

void update_one(Animator* a, float delta_time) {
    if (!a || !a->game_object || !player::active_in_hierarchy(a->game_object)) return;
    if (a->timeline) return;  // a director holds it (see update_mode)
    if (AnimatorRuntime* rt = runtime(a)) {
        rt->was_active = true;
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
    m->started = true;
    m->entry_pending = false;
    const bool keep = !std::isfinite(time) && m->cur.state == s && !m->in_transition;
    float nt = 0;
    if (std::isfinite(time)) {
        nt = time;
        if (fixed_time)
            if (const State* st = state_at(*sm, s))
                nt = time / state_length(a, *rt, *st, rt->data->layers[size_t(l)].motion_set);
    }
    m->in_transition = false;
    m->next = Playing{};
    m->progress = 0;
    if (keep) return;
    m->cur = {s, nt, nt, true};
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
    m->started = true;
    m->entry_pending = false;
    const uint32_t ms = rt->data->layers[size_t(l)].motion_set;
    float nt = std::isfinite(offset) ? offset : 0.0f;
    if (fixed_time && nt != 0)
        if (const State* st = state_at(*sm, s)) nt /= state_length(a, *rt, *st, ms);
    const float prog = std::isfinite(transition_time) ? std::clamp(transition_time, 0.0f, 1.0f) : 0.0f;
    if (!(duration > 0.0f) || prog >= 1.0f || m->cur.state < 0) {
        m->cur = {s, nt, nt, true};
        m->in_transition = false;
        m->next = Playing{};
        return;
    }
    if (m->in_transition) {
        // Unity freezes the interrupted blend; the destination so far becomes the source here.
        if (m->progress >= 0.5f) m->cur = m->next;
    }
    m->next = {s, nt, nt, true};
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
    a->runtime.reset();
    runtime(a);
}

void write_defaults(Animator* a) {
    if (!a) return;
    // Held across the writes, which may run scripts that replace the runtime (see evaluate()).
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (!rt || !rt->bound) return;
    const int32_t id = a->instance_id;
    for (size_t i = 0; i < rt->slots.size(); i++) {
        const Slot& s = rt->slots[i];
        if (s.kind == Kind::Root) continue;
        if (Object* o = slot_target(s)) write_slot(s, o, s.def, s.def_obj);
        if (find_object(id) != a || a->runtime.get() != rt) return;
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

void rebind(Animator* a) {
    if (!a) return;
    const int32_t id = a->instance_id;
    write_defaults(a);
    if (find_object(id) == a) reset(a);
}

void set_controller(Animator* a, RuntimeAnimatorController* c) {
    if (!a || c == a->controller) return;
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (rt && c && object_from_ptr(reinterpret_cast<intptr_t>(c)) && rt->data && data_of(c) == rt->data) {
        // The same state machines (an AnimatorOverrideController on this controller, or back): the state and the
        // parameters carry over, as in Unity. The new controller's clips bind as they first play.
        a->controller = c;
        rt->controller_id = c->instance_id;
        return;
    }
    const int32_t id = a->instance_id;
    write_defaults(a);
    if (find_object(id) != a) return;
    a->controller = c;
    a->runtime.reset();
    a->ensure_initialized();
}

bool state_info(Animator* a, int32_t layer, bool next, StateInfo* out) {
    std::memset(out, 0, sizeof *out);
    AnimatorRuntime* rt = runtime(a);
    if (!rt) return false;
    MachineRuntime* m = machine_rt(*rt, layer);
    const StateMachine* sm = machine_of(*rt, layer);
    if (!m || !sm) return false;
    if (next && !m->in_transition) return false;
    const Playing& p = next ? m->next : m->cur;
    const State* st = state_at(*sm, p.state);
    if (!st) return false;
    bool loop = false;
    const float len = state_length(a, *rt, *st, rt->data->layers[size_t(layer)].motion_set, &loop);
    out->short_name_hash = int32_t(st->name_hash);
    out->path_hash = int32_t(st->path_hash);
    out->full_path_hash = int32_t(st->full_path_hash);
    out->normalized_time = p.time;
    out->length = len;
    out->speed = st->speed;
    out->speed_multiplier = (st->speed_param != 0xffffffffu && st->speed_param != 0) ? param_float(*rt, st->speed_param) : 1.0f;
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
    AnimatorRuntime* rt = runtime(a);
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
    std::vector<Leaf> leaves;
    state_leaves(*rt, *st, rt->data->layers[size_t(layer)].motion_set, leaves);
    for (const Leaf& l : leaves)
        if (AnimationClip* c = a->controller->resolve_clip(l.clip_index)) out.push_back({c, l.weight * sw});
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
    rt->layer_weights[size_t(layer)] = weight;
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

}  // namespace

bool set_float(Animator* a, int32_t hash, float v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamFloat, "SetFloat");
    if (i < 0) return false;
    rt->fval[size_t(i)] = v;
    return true;
}

bool set_int(Animator* a, int32_t hash, int32_t v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamInt, "SetInteger");
    if (i < 0) return false;
    rt->ival[size_t(i)] = v;
    return true;
}

bool set_bool(Animator* a, int32_t hash, bool v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamBool, "SetBool");
    if (i < 0) return false;
    rt->bval[size_t(i)] = v ? 1 : 0;
    return true;
}

bool set_trigger(Animator* a, int32_t hash, bool v) {
    AnimatorRuntime* rt;
    const int32_t i = param_for(a, rt, hash, kParamTrigger, v ? "SetTrigger" : "ResetTrigger");
    if (i < 0) return false;
    rt->bval[size_t(i)] = v ? 1 : 0;
    return true;
}

float get_float(Animator* a, int32_t hash) {
    AnimatorRuntime* rt = runtime(a);
    return rt ? param_float(*rt, uint32_t(hash)) : 0.0f;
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
    if (i < 0) return;
    float& cur = rt->fval[size_t(i)];
    if (damp_time <= 0.0f || delta_time <= 0.0f) {
        cur = v;
        return;
    }
    // Critically damped towards the target, as Unity's damper does over one step.
    const float k = 1.0f - std::exp(-delta_time / damp_time);
    cur += (v - cur) * k;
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

Vector3 delta_position(Animator* a) {
    const AnimatorRuntime* rt = rt_of(a);
    return rt ? rt->delta_position : Vector3{0, 0, 0};
}

Vector3 velocity(Animator* a) {
    const AnimatorRuntime* rt = rt_of(a);
    return rt ? rt->velocity : Vector3{0, 0, 0};
}

void register_float_property(int32_t class_id, const char* attribute, FloatGetter get, FloatSetter set) {
    properties()[prop_key(class_id, crc32(attribute, std::strlen(attribute)))] = {get, set};
}

void set_event_observer_for_test(EventObserver observer) { g_event_observer = observer; }

}  // namespace radical::anim

void radical::Animator::ensure_initialized() { anim::Animator_ensure_initialized(this); }

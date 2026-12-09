// The Animator's state machines and its evaluation into the scene (animation/animation.h).
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "animation/animation.h"
#include "animation/data.h"
#include "assets/asset_objects.h"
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
    float time = 0;     // state normalized time, unwrapped (advances by |authored speed| * speedMultiplier / len)
    float prev = 0;     // time before this frame's step
    bool fresh = true;  // entered since the last evaluation: events and exit times at `prev` itself fire too
};

Playing make_playing(int32_t state, float nt) { return {state, nt, nt, true}; }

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
    FloatField,  // direct float member at byte offset `offset` from Object*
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
    FloatGetter get = nullptr;
    FloatSetter set = nullptr;
    uint32_t field_offset = 0;
    bool is_field = false;
    bool pure = false;  // true for built-in C++ field accessors that never run scripts or retire objects
};

// Hot per-slot data read by evaluate()'s steady-state write loop (fits in ~2 cache lines on Vita).
// Cold blending / hold / wrote state lives in a parallel SlotBlend array so unanimated WriteDefaults
// slots never touch cold memory once settled.
struct Slot {
    Kind kind = Kind::Position;
    uint8_t width = 1;
    bool discrete = false;
    bool wrote_is_def = false;
    int8_t comp = -1;  // Material: 0..3, -1 a float
    VType vtype = VType::F32;
    int32_t target = 0;
    uint32_t out_stamp = 0;
    Object* target_ptr = nullptr;         // cached main-thread target validated against target_flush_epoch
    uint64_t target_flush_epoch = 0;
    const Property* prop = nullptr;       // Registered
    Il2CppClass* field_class = nullptr;   // ManagedObject: the field's declared class
    int32_t prop_id = -1;                 // Material
    uint32_t offset = 0;                  // FloatField / ManagedValue / ManagedObject
    uint32_t index = 0;                   // MaterialRef
    uint32_t key_attr = 0;                // SlotKey attribute (for lazy slot_keys rebuild on bind-cache hit)
    uint8_t key_custom_type = 0;          // SlotKey custom_type
    float def[4] = {0, 0, 0, 0};
    int32_t def_obj = 0;
};

struct SlotBlend {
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
    uint8_t layer_pulse = 0;  // kPulseNone / kPulseOn / kPulseOffRetrigger
    uint8_t out_pulse = 0;
};

struct Contribution {
    const AnimationClip* clip;
    const ClipData* data;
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

struct Leaf {
    uint32_t clip_index;
    float weight;
    float cycle_offset;
};

struct LayerMotions {
    std::vector<Contribution> list;
    // The weights of the layer's current (0) and next (1) states, and whether each writes defaults.
    float state_weight[2] = {1, 0};
    bool state_wd[2] = {true, true};
    // The part of the layer's weight whose state writes defaults: what properties no state of the layer animates
    // get of their default.
    float wd_weight = 1;
};

struct PendingEvent {
    int32_t go_id;
    std::shared_ptr<const ClipData> data;
    size_t index;
    int32_t clip_id;
};

struct SlotKey {
    int32_t target = 0;
    uint32_t attr = 0;
    uint8_t kind = 0;
    uint8_t custom_type = 0;
    uint16_t pad = 0;

    bool operator==(const SlotKey& o) const {
        return target == o.target && attr == o.attr && kind == o.kind && custom_type == o.custom_type;
    }
};

struct SlotKeyHash {
    size_t operator()(const SlotKey& k) const {
        const uint64_t a = (uint64_t(uint32_t(k.target)) << 32) | uint64_t(k.attr);
        const uint64_t b = (uint64_t(k.kind) << 8) | uint64_t(k.custom_type);
        uint64_t h = a ^ (b * 0x9e3779b97f4a7c15ull);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27;
        return size_t(h);
    }
};

// Generation-stamped open-addressed map from SlotKey -> slot index. Clearing is O(1) and retains
// the backing array across pooled AnimatorRuntime reuse (zero heap allocations per rebind).
struct SlotKeyTable {
    struct Entry {
        SlotKey key;
        int32_t slot = -1;
        uint32_t gen = 0;
    };
    std::vector<Entry> table;
    uint32_t gen = 1;
    size_t count = 0;

    void clear() {
        count = 0;
        if (++gen == 0) {
            for (Entry& e : table) e.gen = 0;
            gen = 1;
        }
    }

    int32_t find(const SlotKey& k) const {
        if (table.empty()) return -1;
        const size_t mask = table.size() - 1;
        size_t i = SlotKeyHash{}(k) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == k) return table[i].slot;
            i = (i + 1) & mask;
        }
        return -1;
    }

    void grow() {
        const size_t new_cap = table.empty() ? 32 : table.size() * 2;
        std::vector<Entry> next(new_cap);
        const size_t mask = new_cap - 1;
        for (const Entry& e : table) {
            if (e.gen != gen) continue;
            size_t i = SlotKeyHash{}(e.key) & mask;
            while (next[i].gen == gen) i = (i + 1) & mask;
            next[i] = e;
        }
        table.swap(next);
    }

    void emplace(const SlotKey& k, int32_t slot) {
        if (count * 2 >= table.size()) grow();
        const size_t mask = table.size() - 1;
        size_t i = SlotKeyHash{}(k) & mask;
        while (table[i].gen == gen) {
            if (table[i].key == k) return;
            i = (i + 1) & mask;
        }
        table[i] = {k, slot, gen};
        count++;
    }
};

// Controller-wide deduplicated binding plan shared by all Animators using a RuntimeAnimatorController
// (including AnimatorOverrideController): collapses identical (path, type, attribute, custom_type, flags,
// script) bindings across all clips once, caches resolved clip pointers and flat clip_index -> unique maps,
// and resolves only the Transform paths the controller actually animates.
struct CompiledControllerBindings {
    struct OverrideChainSig {
        const RuntimeAnimatorController* ctrl = nullptr;
        std::vector<std::pair<AnimationClip*, AnimationClip*>> overrides;
    };
    struct ClipSig {
        AnimationClip* base_raw_clip = nullptr;  // pre-override slot in owner->clips
        AnimationClip* raw_clip = nullptr;       // resolved clip pointer (post-override)
        bool live = false;
        int32_t instance_id = 0;
        const ClipData* data = nullptr;
        size_t binding_count = 0;
    };
    struct UniqueBinding {
        Binding binding;
        Il2CppClass* script_class = nullptr;
        int32_t path_index = -1;  // -1: root (path == 0), else index into unique_paths
    };

    const ControllerData* data = nullptr;
    const RuntimeAnimatorController* owner = nullptr;  // controller that owns `data` and `clips`
    bool is_override = false;
    bool has_material_bindings = false;
    uint64_t clip_gen = 0;
    uint64_t ctrl_retire_epoch = 0;
    std::vector<OverrideChainSig> chain_sigs;
    std::vector<ClipSig> clip_sigs;
    std::vector<AnimationClip*> resolved_clips;              // indexed by clip_index (live clip or null)
    std::vector<std::vector<int32_t>> clip_index_to_unique;  // indexed by clip_index -> unique indices
    std::vector<UniqueBinding> unique;
    std::vector<uint32_t> unique_paths;  // sorted ascending, non-zero path hashes
    uint64_t path_bloom0 = 0;
    uint64_t path_bloom1 = 0;
    std::vector<std::pair<size_t, size_t>> unresolved_scripts;         // (clip_index, binding_index) that returned null
    std::unordered_map<int32_t, std::vector<int32_t>> clip_to_unique;  // clip instance_id -> index into unique
};

struct AnimatorRuntimePathEntry {
    uint32_t hash = 0;
    int32_t transform_id = 0;
};

// Per-Animator structural bind cache preserved across pooled SetActive(false)/SetActive(true) cycles.
// Validated in O(1) against root->subtree_structure_version, controller binding plan, and global epochs so
// pooled GameObject reactivations refresh only bound slot defaults without re-walking the hierarchy or
// re-hashing child paths.
struct AnimatorBindCache {
    struct SlotTemplate {
        Kind kind = Kind::Position;
        uint8_t width = 1;
        bool discrete = false;
        int8_t comp = -1;
        VType vtype = VType::F32;
        int32_t target = 0;
        Object* target_ptr = nullptr;
        const Property* prop = nullptr;
        Il2CppClass* field_class = nullptr;
        int32_t prop_id = -1;
        uint32_t offset = 0;
        uint32_t index = 0;
        uint32_t key_attr = 0;
        uint8_t key_custom_type = 0;
    };
    int32_t controller_id = 0;
    std::shared_ptr<const CompiledControllerBindings> plan;
    int32_t root_transform_id = 0;
    uint32_t root_subtree_version = 0;
    uint64_t id_change_epoch = 0;
    uint64_t managed_class_ep = 0;
    mutable uint64_t name_epoch = 0;
    uint64_t registered_props_ver = 0;
    bool has_empty_child_name = false;
    bool apply_root_motion = false;
    bool has_on_animator_move = false;
    bool root_motion = false;

    std::vector<SlotTemplate> slots;
    std::vector<int32_t> compiled_unique_slots;
    std::vector<int32_t> renderers;
    std::vector<AnimatorRuntimePathEntry> path_snapshot;
    // Retained child (GameObject*, CompactName) pairs for ABA-free pointer-equality verification if an
    // unrelated object rename bumped the global CompactName epoch while subtree_structure_version held.
    std::vector<std::pair<GameObject*, CompactName>> child_names;
};

struct AnimatorRuntime {
    using PathEntry = AnimatorRuntimePathEntry;
    std::shared_ptr<const ControllerData> data;
    int32_t controller_id = 0;
    std::vector<MachineRuntime> machines;
    std::vector<float> layer_weights;
    std::vector<float> fval;
    std::vector<int32_t> ival;
    std::vector<uint8_t> bval;
    std::vector<int32_t> fired_triggers;  // consumed once every layer has been stepped

    bool bound = false;
    bool paths_full = false;
    bool slot_keys_built = false;
    bool evaluating = false;  // evaluate() is running: scripts it calls can't start another on the same runtime
    bool root_motion = false;  // the root position curve moves the Animator instead of being written
    bool has_on_animator_move = false;
    bool was_active = false;
    std::vector<Slot> slots;
    std::vector<SlotBlend> slot_blends;
    std::shared_ptr<const CompiledControllerBindings> compiled_plan;
    std::shared_ptr<const AnimatorBindCache> bind_cache_ref;         // shares renderers/path_snapshot on cache hit
    std::vector<int32_t> compiled_unique_slots;                      // compiled_plan->unique index -> slot index (-1 none)
    std::unordered_map<int32_t, std::vector<int32_t>> clip_slots;    // fallback/override clip id -> slot per binding
    // Per-instance 1-entry cache for clip_to_unique / clip_slots lookup (hits ~98% of frames).
    int32_t last_clip_id = 0;
    const std::vector<int32_t>* last_compiled_map = nullptr;
    const std::vector<int32_t>* last_direct_slots = nullptr;
    // Cached live controller & clip pointers validated against graveyard_flush_epoch() (main thread only).
    RuntimeAnimatorController* cached_controller = nullptr;
    RuntimeAnimatorController* cached_data_owner = nullptr;
    uint64_t cached_controller_epoch = 0;
    struct ClipCacheEntry {
        AnimationClip* clip = nullptr;
        uint64_t epoch = 0;
    };
    std::vector<ClipCacheEntry> clip_cache;
    // Timeline root offsets: per clip, its root position / rotation bindings and their first-frame values (sampled
    // once), and the root Transform's position and rotation slots (-2 not looked up yet, -1 none).
    struct RootClipInfo {
        int32_t pos_bi = -1, rot_bi = -1;
        Vector3 p0{0, 0, 0};
        Quaternion q0{0, 0, 0, 1};
    };
    std::unordered_map<int32_t, RootClipInfo> root_clips;
    int32_t root_pos_slot = -2, root_rot_slot = -2;
    SlotKeyTable slot_keys;                                        // a slot's target and property -> its index
    std::vector<PathEntry> path_snapshot;                          // bind-time DFS (hash, id) for lazy rt.paths fill
    std::unordered_map<uint32_t, int32_t> paths;                   // path hash -> Transform instance id
    std::vector<int32_t> renderers;                                // culling (captured at bind time)
    std::vector<Object*> renderer_ptrs;                            // cached renderer pointers (graveyard_flush_epoch)
    uint64_t renderer_ptrs_epoch = 0;
    uint32_t stamp = 0;

    // Single-layer, single-clip same-(clip, t) evaluation cache (skips sample + binding loop when unchanged).
    const AnimationClip* last_single_clip = nullptr;
    const ClipData* last_single_data = nullptr;
    float last_single_t = -1e30f;
    float last_single_wd = -1.0f;
    uint32_t last_single_out_stamp = 0;
    uint64_t last_single_pptr_epoch = 0;
    bool last_single_has_pptr = false;
    // Slots activated transiently by a missed ON-pulse on the previous evaluation, so a subsequent frame
    // transitioning to a write_defaults=false state that leaves them unanimated still deactivates them.
    std::vector<int32_t> pending_pulse_off;

    Vector3 delta_position{0, 0, 0};
    Vector3 velocity{0, 0, 0};
};

struct PendingPulse {
    uint32_t binding_index = 0;
    uint8_t pulse = 0;
};

// Shared per-evaluation scratch buffers pooled across all Animators so each AnimatorRuntime does not retain
// 8 scratch vectors for its lifetime. Re-entrant evaluations (a script callback stepping another Animator)
// pop a second buffer from the pool or allocate one on demand.
struct EvalScratch {
    std::vector<uint8_t> stepped;
    LayerMotions motions;
    std::vector<Leaf> leaves;
    std::vector<float> values;
    std::vector<float> ref_values;
    std::vector<PendingEvent> events;
    std::vector<int32_t> touched;
    std::vector<int32_t> applied_scripts;
    std::vector<PendingPulse> pulses;
    std::vector<int32_t> prev_pending_pulse_off;
    std::vector<int32_t> next_pending_pulse_off;
};

constexpr size_t kMaxPooledEvalScratch = 4;

std::vector<std::unique_ptr<EvalScratch>>& eval_scratch_pool() {
    static auto* pool = new std::vector<std::unique_ptr<EvalScratch>>();
    return *pool;
}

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

std::atomic<uint64_t> g_registered_props_version{1};

inline void invalidate_single_cache(AnimatorRuntime& rt) { rt.last_single_clip = nullptr; }

inline int32_t round_pptr_index(float f) { return f >= 0.0f ? int32_t(f + 0.5f) : int32_t(f - 0.5f); }

uint64_t prop_key(int32_t class_id, uint32_t attr) { return (uint64_t(uint32_t(class_id)) << 32) | attr; }

EventObserver g_event_observer = nullptr;

constexpr uint8_t kPulseNone = 0;
constexpr uint8_t kPulseOn = 1;            // missed 0->1->0: activate this frame, deactivate next evaluation
constexpr uint8_t kPulseOffRetrigger = 2;  // missed 1->0->1: if currently active, deactivate then reactivate

inline bool is_activation_kind(Kind k) {
    return k == Kind::Active || k == Kind::BehaviourEnabled || k == Kind::RendererEnabled;
}

// 0: uninitialized (read RADICAL_ANIM_PRESERVE_PULSES or platform default), else 1 + uint8_t(DiscretePulseMode).
std::atomic<uint8_t> g_discrete_pulse_mode{0};

DiscretePulseMode resolve_discrete_pulse_mode() {
    const uint8_t raw = g_discrete_pulse_mode.load(std::memory_order_acquire);
    if (raw != 0) return static_cast<DiscretePulseMode>(raw - 1);
#ifdef __vita__
    DiscretePulseMode def = DiscretePulseMode::Always;
#else
    DiscretePulseMode def = DiscretePulseMode::EntryOnly;
#endif
    if (const char* e = std::getenv("RADICAL_ANIM_PRESERVE_PULSES"); e && *e) {
        if (std::strcmp(e, "0") == 0 || std::strcmp(e, "off") == 0 || std::strcmp(e, "OFF") == 0)
            def = DiscretePulseMode::Off;
        else if (std::strcmp(e, "entry") == 0 || std::strcmp(e, "ENTRY") == 0)
            def = DiscretePulseMode::EntryOnly;
        else if (std::strcmp(e, "1") == 0 || std::strcmp(e, "on") == 0 || std::strcmp(e, "ON") == 0 ||
                 std::strcmp(e, "always") == 0 || std::strcmp(e, "ALWAYS") == 0)
            def = DiscretePulseMode::Always;
    }
    uint8_t expected = 0;
    const uint8_t want = uint8_t(def) + 1;
    if (g_discrete_pulse_mode.compare_exchange_strong(expected, want, std::memory_order_acq_rel)) return def;
    return static_cast<DiscretePulseMode>(expected - 1);
}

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

bool controller_live(const Animator* a) {
    return a->controller && object_from_ptr(reinterpret_cast<intptr_t>(a->controller));
}

// ---- parameters ----

inline int32_t resolve_param_index(const ControllerData& data, uint32_t hash, int32_t& cached_idx) {
    if (cached_idx == -2) cached_idx = data.parameter_index(hash);
    return cached_idx;
}

inline bool param_bool_at(const AnimatorRuntime& rt, int32_t i) {
    if (i < 0) return false;
    switch (rt.data->parameters[size_t(i)].type) {
        case kParamFloat: return rt.fval[size_t(i)] != 0.0f;
        case kParamInt: return rt.ival[size_t(i)] != 0;
        default: return rt.bval[size_t(i)] != 0;
    }
}

inline float param_float_at(const AnimatorRuntime& rt, int32_t i) {
    if (i < 0) return 0.0f;
    switch (rt.data->parameters[size_t(i)].type) {
        case kParamFloat: return rt.fval[size_t(i)];
        case kParamInt: return float(rt.ival[size_t(i)]);
        default: return rt.bval[size_t(i)] ? 1.0f : 0.0f;
    }
}

bool param_bool(const AnimatorRuntime& rt, uint32_t hash, bool* found = nullptr) {
    const int32_t i = rt.data->parameter_index(hash);
    if (found) *found = i >= 0;
    return param_bool_at(rt, i);
}

float param_float(const AnimatorRuntime& rt, uint32_t hash) {
    return param_float_at(rt, rt.data->parameter_index(hash));
}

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
    int32_t center = -1;
    for (size_t i = 0; i < k; i++)
        if (std::fabs(n.positions[i].x) < 1e-5f && std::fabs(n.positions[i].y) < 1e-5f) center = int32_t(i);
    const float plen = std::sqrt(px * px + py * py);
    if (plen < 1e-5f) {
        if (center >= 0) w[size_t(center)] = 1.0f;
        else
            for (size_t i = 0; i < k; i++) w[i] = 1.0f / float(k);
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
void blend_weights_freeform(const AnimatorRuntime& rt, const BlendNode& n, float* w, size_t k) {
    for (size_t i = 0; i < k; i++) w[i] = 0.0f;
    if (!k || n.positions.size() != k) {
        if (k) w[0] = 1.0f;
        return;
    }
    const float px = param_float_at(rt, resolve_param_index(*rt.data, n.param_x, n.param_x_index));
    const float py = param_float_at(rt, resolve_param_index(*rt.data, n.param_y, n.param_y_index));
    float sum = 0;
    for (size_t i = 0; i < k; i++) {
        const float dx = px - n.positions[i].x, dy = py - n.positions[i].y;
        const float d2 = dx * dx + dy * dy;
        if (d2 < 1e-8f) {
            for (size_t j = 0; j < k; j++) w[j] = 0.0f;
            w[i] = 1.0f;
            return;
        }
        w[i] = 1.0f / d2;
        sum += w[i];
    }
    for (size_t i = 0; i < k; i++) w[i] /= sum;
}

void collect_leaves(const AnimatorRuntime& rt, const BlendTree& tree, uint32_t node, float weight, int depth,
                    std::vector<Leaf>& out) {
    if (node >= tree.nodes.size() || depth > 16 || weight <= 0.0f) return;
    const BlendNode& n = tree.nodes[node];
    if (n.children.empty()) {
        out.push_back({n.clip_index, weight, n.cycle_offset});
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
                                 uint64_t flush_epoch) {
    if (!ctrl) return nullptr;
    if (ctrl->data && ctrl->overrides.empty()) {
        if (clip_index >= ctrl->clips.size()) return nullptr;
        AnimationClip* raw = ctrl->clips[clip_index];
        if (!raw) return nullptr;
        if (rt && flush_epoch != 0) {
            if (clip_index < rt->clip_cache.size()) {
                const auto& ce = rt->clip_cache[clip_index];
                if (ce.clip == raw && ce.epoch == flush_epoch)
                    return (!raw->destroyed && !raw->destroying) ? raw : nullptr;
            }
            if (object_from_ptr(reinterpret_cast<intptr_t>(raw))) {
                if (rt->clip_cache.size() <= clip_index) rt->clip_cache.resize(ctrl->clips.size());
                rt->clip_cache[clip_index] = {raw, flush_epoch};
                return raw;
            }
            return nullptr;
        }
    } else if (rt && rt->compiled_plan && ctrl->binding_plan.get() == rt->compiled_plan.get()) {
        const CompiledControllerBindings* plan = rt->compiled_plan.get();
        if (plan->is_override && plan->clip_gen == class_generation(ClassID::AnimationClip) &&
            plan->ctrl_retire_epoch == object_retire_epoch() && plan->chain_sigs.size() == 2 &&
            plan->chain_sigs[0].ctrl == ctrl && ctrl->base_controller == plan->chain_sigs[1].ctrl &&
            ctrl->overrides == plan->chain_sigs[0].overrides && plan->owner == ctrl->base_controller &&
            plan->owner->overrides.empty() && clip_index < plan->resolved_clips.size() &&
            clip_index < plan->owner->clips.size() &&
            plan->owner->clips[clip_index] == plan->clip_sigs[clip_index].base_raw_clip) {
            return plan->resolved_clips[clip_index];
        }
    }
    return ctrl->resolve_clip(clip_index);
}

void state_leaves(const AnimatorRuntime& rt, const State& st, uint32_t motion_set, std::vector<Leaf>& out) {
    out.clear();
    if (const BlendTree* t = st.tree(motion_set)) collect_leaves(rt, *t, 0, 1.0f, 0, out);
}

// A state's length in seconds at speed 1: its clip's, or the weighted lengths of its blend tree's clips. Clips of
// length 0 (one pose) count as 1 s, so normalized time still runs.
float state_length(const Animator* a, const AnimatorRuntime& rt, const State& st, uint32_t motion_set,
                   bool* loop = nullptr, uint64_t flush_epoch = 0, std::vector<Leaf>* leaves_scratch = nullptr,
                   AnimatorRuntime* rt_mut = nullptr) {
    const BlendTree* t = st.tree(motion_set);
    if (!t || t->nodes.empty()) {
        if (loop) *loop = false;
        return 1.0f;
    }
    if (t->nodes[0].children.empty()) {
        AnimationClip* c = a->controller ? resolve_clip_fast(a->controller, rt_mut, t->nodes[0].clip_index, flush_epoch)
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
            a->controller ? resolve_clip_fast(a->controller, rt_mut, l.clip_index, flush_epoch) : nullptr;
        if (!c) continue;
        len += l.weight * c->length;
        wsum += l.weight;
        any_loop = any_loop || c->loop_time;
    }
    if (loop) *loop = any_loop;
    if (wsum > 0) len /= wsum;
    return len > 1e-6f ? len : 1.0f;
}

float state_speed_multiplier(const AnimatorRuntime& rt, const State& st) {
    if (st.speed_param != 0xffffffffu && st.speed_param != 0)
        return param_float_at(rt, resolve_param_index(*rt.data, st.speed_param, st.speed_param_index));
    return 1.0f;
}

// Direction a state maps its normalized time into clip space: a state authored with negative speed plays its clip
// backwards from cycleOffset while its own normalizedTime advances positively (signed by speedMultiplier).
float state_clip_dir(const State& st) { return st.speed < 0.0f ? -1.0f : 1.0f; }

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

// Whether the exit time `e` is reached during `prev -> cur`, and where in the step (`*out_at`) it was reached.
// Crossings are checked in the direction of motion: (prev, cur] forward, [cur, prev) backward (inclusive of `prev` on
// a state's first step).
// - Looping states always use crossing semantics: every fractional cycle k + e for e < 1, and a single crossing of e
//   for e >= 1.
// - Non-looping states with e < 1 cross e once.
// - Non-looping states with e >= 1 stay eligible once past e (cur >= e) when `allow_persistent` is true, so a
//   transition whose conditions turn true after a clamped clip finishes (e.g. Enable -> Disable with exitTime 1.0)
//   fires immediately with *out_at = cur (rest = 0). Active Any State transitions pass allow_persistent = false so they
//   require a fresh crossing and cannot restart themselves every frame.
bool exit_time_at(float e, float prev, float cur, bool inclusive, bool looping, bool allow_persistent,
                  float* out_at = nullptr) {
    auto hit = [&](float at) {
        if (out_at) *out_at = at;
        return true;
    };
    const bool backward = cur < prev;
    if (!looping && e >= 1.0f && allow_persistent) {
        if (!backward) {
            if (cur < e) return false;
            return hit(prev >= e ? cur : e);
        }
        if (cur >= e) return hit(cur);
        if (inclusive ? (cur <= e && e <= prev) : (cur <= e && e < prev)) return hit(e);
        return false;
    }
    if (!looping || e >= 1.0f) {
        if (!backward) {
            if (inclusive ? (prev <= e && e <= cur) : (prev < e && e <= cur)) return hit(e);
            return false;
        }
        if (inclusive ? (cur <= e && e <= prev) : (cur <= e && e < prev)) return hit(e);
        return false;
    }
    // Looping with e < 1: first crossing of k + e in the direction of motion.
    if (!backward) {
        const float k = inclusive ? std::ceil(prev - e) : std::floor(prev - e) + 1.0f;
        const float at = k + e;
        if (at <= cur) return hit(at);
        return false;
    }
    const float k = inclusive ? std::floor(prev - e) : std::ceil(prev - e) - 1.0f;
    const float at = k + e;
    if (at >= cur) return hit(at);
    return false;
}

bool state_loops(const Animator* a, const AnimatorRuntime& rt, const StateMachine& sm, uint32_t motion_set,
                 int32_t state, uint64_t flush_epoch = 0, std::vector<Leaf>* leaves_scratch = nullptr,
                 AnimatorRuntime* rt_mut = nullptr) {
    const State* st = state_at(sm, state);
    if (!st) return false;
    bool loop = false;
    state_length(a, rt, *st, motion_set, &loop, flush_epoch, leaves_scratch, rt_mut);
    return loop || st->loop;
}

// Whether transition t may fire now from `from` (avoid_state: a destination it may not take unless it can
// transition to itself; -1 none). When `t.has_exit_time`, `*out_at` receives the point in `from.prev -> from.time`
// where the exit time was reached.
bool transition_fires(AnimatorRuntime& rt, const StateMachine& sm, const Transition& t, const Playing& from,
                      bool looping, int32_t avoid_state, bool allow_persistent, float* out_at = nullptr) {
    if (!t.has_exit_time && t.conditions.empty()) return false;  // Unity ignores such a transition
    float at = from.time;
    if (t.has_exit_time && !exit_time_at(t.exit_time, from.prev, from.time, from.fresh, looping, allow_persistent, &at))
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
                        const Playing& from, bool looping, int32_t avoid_state, float* out_at = nullptr) {
    for (size_t i = 0; i < list.size(); i++)
        if (transition_fires(rt, sm, list[i], from, looping, avoid_state, true, out_at)) return int32_t(i);
    return -1;
}

// A state the machine stops playing in this step: what its last step crossed still fires its events.
void drop(MachineRuntime& m, const Playing& p) {
    if (p.state >= 0) m.dropped.push_back(p);
}

bool advance_playing(const Animator* a, AnimatorRuntime& rt, const StateMachine& sm, uint32_t motion_set,
                     Playing& p, float dt, bool* out_loops = nullptr, uint64_t flush_epoch = 0,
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
                      const Transition& t, bool any_state, int32_t index, uint32_t motion_set, float dt,
                      float exit_at, uint64_t flush_epoch = 0, std::vector<Leaf>* leaves_scratch = nullptr) {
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
    if (t.has_exit_time && span != 0.0f) rest = std::clamp((m.cur.time - exit_at) / span, 0.0f, 1.0f);
    Playing next = make_playing(dest, t.offset);
    if (rest > 0) {
        advance_playing(a, rt, sm, motion_set, next, dt * rest, nullptr, flush_epoch, leaves_scratch);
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

bool advance_playing(const Animator* a, AnimatorRuntime& rt, const StateMachine& sm, uint32_t motion_set,
                     Playing& p, float dt, bool* out_loops, uint64_t flush_epoch, std::vector<Leaf>* leaves_scratch) {
    p.prev = p.time;
    const State* st = state_at(sm, p.state);
    if (!st) {
        if (out_loops) *out_loops = false;
        return true;
    }
    if (st->time_param != 0xffffffffu && st->time_param != 0) {
        p.time = param_float_at(rt, resolve_param_index(*rt.data, st->time_param, st->time_param_index));
        return false;
    }
    bool clip_loop = false;
    const float len = state_length(a, rt, *st, motion_set, out_loops ? &clip_loop : nullptr, flush_epoch,
                                   leaves_scratch, &rt);
    if (out_loops) *out_loops = clip_loop || st->loop;
    const float rate = std::fabs(st->speed) * state_speed_multiplier(rt, *st);
    p.time += dt * rate / len;
    return true;
}

void step_machine(Animator* a, AnimatorRuntime& rt, int32_t layer, float dt, uint64_t flush_epoch = 0,
                  std::vector<Leaf>* leaves_scratch = nullptr) {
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
        if (!m.started || s != m.cur.state) m.cur = make_playing(s, 0);
        m.started = true;
        m.entry_pending = false;
    }
    if (m.cur.state < 0) return;

    bool cur_loops = false;
    if (!advance_playing(a, rt, sm, motion_set, m.cur, dt, &cur_loops, flush_epoch, leaves_scratch))
        cur_loops = state_loops(a, rt, sm, motion_set, m.cur.state, flush_epoch, leaves_scratch, &rt);
    const float progress_before = m.progress;
    bool next_loops = false;
    bool next_loops_known = false;
    if (m.in_transition) {
        next_loops_known = advance_playing(a, rt, sm, motion_set, m.next, dt, &next_loops, flush_epoch, leaves_scratch);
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
        int32_t i = pick_transition(rt, sm, sm.any_state, m.cur, cur_loops, m.cur.state, &exit_at);
        if (i >= 0) {
            begin_transition(a, rt, m, sm, sm.any_state[size_t(i)], true, i, motion_set, dt, exit_at, flush_epoch,
                             leaves_scratch);
        } else if (st && (i = pick_transition(rt, sm, st->transitions, m.cur, cur_loops, -1, &exit_at)) >= 0) {
            begin_transition(a, rt, m, sm, st->transitions[size_t(i)], false, i, motion_set, dt, exit_at, flush_epoch,
                             leaves_scratch);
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
    if (!next_loops_known)
        next_loops = state_loops(a, rt, sm, motion_set, m.next.state, flush_epoch, leaves_scratch, &rt);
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
            float exit_at = from.time;
            if (!(active && src == kCurrent) &&
                transition_fires(rt, sm, list[i], from, looping, src == kAny ? m.next.state : -1, !active, &exit_at)) {
                if (src == kNext) {
                    // The next state's own transition: the blend is over, the next state becomes the source.
                    drop(m, m.cur);
                    m.cur = m.next;
                    m.next = Playing{};
                    m.in_transition = false;
                }
                begin_transition(a, rt, m, sm, list[i], src == kAny, int32_t(i), motion_set, dt, exit_at, flush_epoch,
                                 leaves_scratch);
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

void collect_renderers(Transform* t, std::vector<int32_t>& out, int depth) {
    if (!t || depth > 64 || !t->game_object) return;
    for (Component* c : t->game_object->components)
        if (c && is_renderer(c)) out.push_back(c->instance_id);
    for (Transform* c : t->children) collect_renderers(c, out, depth + 1);
}

void collect_paths_full(Transform* t, uint32_t prefix_crc, bool prefix_nonempty,
                        std::unordered_map<uint32_t, int32_t>& out, int depth) {
    if (!t || depth > 64) return;
    for (Transform* c : t->children) {
        if (!c || c->destroyed || !c->game_object) continue;
        const std::string_view name = c->game_object->name.view();
        uint32_t crc = prefix_crc;
        if (prefix_nonempty) crc = crc32_update(crc, "/", 1);
        if (!name.empty()) crc = crc32_update(crc, name.data(), name.size());
        const bool next_nonempty = prefix_nonempty || !name.empty();
        out.emplace(crc ^ 0xffffffffu, c->instance_id);  // the first of same-named siblings wins, as in Unity
        collect_paths_full(c, crc, next_nonempty, out, depth + 1);
    }
}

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
        if (comp && is_renderer(comp)) renderers.push_back(comp->instance_id);
    for (Transform* c : t->children) {
        if (!c || !c->game_object) continue;
        if (c->destroyed) {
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

struct ClassAnimMethods {
    const MethodInfo* on_animator_move = nullptr;
    const MethodInfo* on_did_apply = nullptr;
    bool has_move = false;
    bool has_did_apply = false;
};

ClassAnimMethods& anim_methods_of(Il2CppClass* k) {
    static std::unordered_map<Il2CppClass*, ClassAnimMethods> cache;
    return cache[k];
}

const MethodInfo* cached_on_animator_move(Il2CppClass* k) {
    if (!k) return nullptr;
    ClassAnimMethods& e = anim_methods_of(k);
    if (!e.has_move) {
        e.on_animator_move = find_method(k, "OnAnimatorMove", 0);
        e.has_move = true;
    }
    return e.on_animator_move;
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
        case Kind::FloatField:
            v[0] = *reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(o) + s.offset);
            break;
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

// Writes a slot's value to the scene when it differs. True when something changed.
bool write_slot(const Slot& s, Object* o, const float* v, int32_t obj, Il2CppObject* pre_wrapper = nullptr) {
    switch (s.kind) {
        case Kind::Position: {
            auto* t = static_cast<Transform*>(o);
            if (t->class_id == ClassID::Transform) {
                const Vector3& p = t->local_position;
                if (p.x == v[0] && p.y == v[1] && p.z == v[2]) return false;
                t->local_position = {v[0], v[1], v[2]};
                t->mark_transform_changed();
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
            t->mark_transform_changed();
            return true;
        }
        case Kind::Scale: {
            auto* t = static_cast<Transform*>(o);
            const Vector3& sc = t->local_scale;
            if (sc.x == v[0] && sc.y == v[1] && sc.z == v[2]) return false;
            t->local_scale = {v[0], v[1], v[2]};
            t->mark_transform_changed();
            return true;
        }
        case Kind::Active: {
            auto* go = static_cast<GameObject*>(o);
            const bool on = v[0] > 0.5f;
            if (go->active_self() == on) return false;
            player::set_active(go, on);
            return true;
        }
        case Kind::BehaviourEnabled: {
            auto* b = static_cast<Behaviour*>(o);
            const bool on = v[0] > 0.5f;
            if (b->enabled == on) return false;
            player::set_behaviour_enabled(b, on);
            return true;
        }
        case Kind::RendererEnabled: {
            auto* r = static_cast<render::Renderer*>(o);
            const bool on = v[0] > 0.5f;
            if (r->enabled == on) return false;
            r->enabled = on;
            return true;
        }
        case Kind::FloatField: {
            float& f = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(o) + s.offset);
            if (f == v[0]) return false;
            f = v[0];
            return true;
        }
        case Kind::Registered: {
            auto* c = static_cast<Component*>(o);
            if (s.prop->get(c) == v[0]) return false;
            s.prop->set(c, v[0]);
            return true;
        }
        case Kind::Material: {
            auto* r = static_cast<render::Renderer*>(o);
            const render::PropertySheet* pb = r->property_block_if_any();
            const render::PropValue* pv = pb ? pb->find(s.prop_id) : nullptr;
            if (!pv)
                if (render::Material* m = r->active_material(0)) pv = m->props.find(s.prop_id);
            const float cur = pv ? pv->vec_component(s.comp < 0 ? 0 : s.comp) : 0.0f;
            if (cur == v[0]) return false;
            if (s.comp < 0) {
                r->edit_property_block().set_float(s.prop_id, v[0]);
            } else {
                float vec[4] = {0, 0, 0, 0};
                if (pv) pv->copy_vec4(vec);
                vec[s.comp] = v[0];
                r->edit_property_block().set_vector(s.prop_id, vec);
            }
            return true;
        }
        case Kind::Sprite: {
            auto* sr = static_cast<render::SpriteRenderer*>(o);
            const int32_t cur_obj = sr->sprite && !sr->sprite->destroyed ? sr->sprite->instance_id : 0;
            if (cur_obj == obj) return false;
            Object* n = obj ? find_object(obj) : nullptr;
            sr->sprite = (n && n->class_id == ClassID::Sprite) ? static_cast<render::Sprite*>(n) : nullptr;
            return true;
        }
        case Kind::MaterialRef: {
            auto* r = static_cast<render::Renderer*>(o);
            render::Material* m = r->shared_material(s.index);
            const int32_t cur_obj = m && !m->destroyed ? m->instance_id : 0;
            if (cur_obj == obj) return false;
            Object* n = obj ? find_object(obj) : nullptr;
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
                    const uint8_t x = v[0] > 0.5f ? 1 : 0;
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

// Managed classes whose enabling a game declares presentation-only (a sound emitter's OnEnable plays its event):
// RADICAL_ANIM_PULSE_SCRIPTS, full class names separated by commas, read once. The engine can't tell what a script's
// OnEnable does, so a script not named here keeps a skipped pulse skipped.
bool pulse_script_allowed(Il2CppClass* klass) {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> out;
        if (const char* e = std::getenv("RADICAL_ANIM_PULSE_SCRIPTS")) {
            std::string_view v(e);
            while (!v.empty()) {
                const size_t comma = v.find(',');
                std::string_view n = v.substr(0, comma);
                while (!n.empty() && n.front() == ' ') n.remove_prefix(1);
                while (!n.empty() && n.back() == ' ') n.remove_suffix(1);
                if (!n.empty()) out.emplace_back(n);
                if (comma == std::string_view::npos) break;
                v.remove_prefix(comma + 1);
            }
        }
        return out;
    }();
    if (!klass || names.empty()) return false;
    static std::unordered_map<Il2CppClass*, bool> cache;  // main thread only, like every Animator write
    auto it = cache.find(klass);
    if (it != cache.end()) return it->second;
    const std::string full = managed::class_full_name(klass);
    const bool ok = std::find(names.begin(), names.end(), full) != names.end();
    cache.emplace(klass, ok);
    return ok;
}

// A component whose enabling only presents: Transforms, renderers, particles, audio, and the scripts a game named.
// Everything else (colliders, rigidbodies, joints, Animators, directors, cameras, canvases, unmodelled natives,
// other scripts) may drive gameplay.
bool presentation_only(const Component* c) {
    const ClassID id = c->class_id;
    if (id == ClassID::Transform || id == ClassID::RectTransform || id == ClassID::MeshFilter ||
        id == ClassID::ParticleSystem || id == ClassID::AudioSource || class_is_renderer_base(id))
        return true;
    if (id != ClassID::MonoBehaviour) return false;
    Il2CppObject* w = managed::bound_wrapper(c);
    return w && pulse_script_allowed(il2cpp::il2cpp_object_get_class(w));
}

// Whether a pulse a long step skipped on this activation slot may be replayed (collect_missed_pulses). Replaying
// can't be allowed to change gameplay, so only emitters are: every component in the target GameObject's subtree
// (which the activation enables with it), or the enabled component itself, must be presentation_only, and a subtree
// of bare Transforms (a state flag scripts read through activeSelf) is never replayed. A collider here would exist
// for a whole later frame a long step skipped (a hitbox could hit where sampling the step's end wouldn't), and a
// script's OnEnable may spawn one (a pooled projectile), so either keeps the pulse as sampled.
// Called only on a frame that replays a pulse, so the subtree walk is off the per-frame path.
bool pulse_replay_allowed(const Slot& s) {
    Object* o = slot_target(s);
    if (!o) return false;
    if (s.kind != Kind::Active) return presentation_only(static_cast<const Component*>(o));
    bool payload = false;
    std::vector<GameObject*> stack{static_cast<GameObject*>(o)};
    while (!stack.empty()) {
        GameObject* g = stack.back();
        stack.pop_back();
        for (Component* c : g->components) {
            if (!c || c->destroying) continue;
            if (!presentation_only(c)) return false;
            if (c->class_id != ClassID::Transform && c->class_id != ClassID::RectTransform) payload = true;
        }
        if (Transform* t = g->transform())
            for (Transform* child : t->children)
                if (child && child->game_object) stack.push_back(child->game_object);
    }
    return payload;
}

inline Object* slot_target_fast(Slot& s, uint64_t flush_epoch) {
    if (s.target == 0) return nullptr;
    if (s.target_ptr && s.target_flush_epoch == flush_epoch) {
        Object* o = s.target_ptr;
        if (!o->destroyed && !o->destroying && o->instance_id == s.target) return o;
        s.target_ptr = nullptr;
    }
    Object* o = find_object(s.target);
    if (o && !o->destroying) {
        s.target_ptr = o;
        s.target_flush_epoch = flush_epoch;
        return o;
    }
    s.target_ptr = nullptr;
    return nullptr;
}

// Finds (or makes) the slot a binding drives on a resolved Transform, -1 when it binds to nothing.
int32_t bind_one_resolved(AnimatorRuntime& rt, Transform* t, const Binding& b, Il2CppClass* script_class) {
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
            Il2CppClass* sk = script_class;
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
                if (it2->second.is_field) {
                    s.kind = Kind::FloatField;
                    s.offset = it2->second.field_offset;
                } else {
                    s.kind = Kind::Registered;
                    s.prop = &it2->second;
                }
            } else {
                log_unbound(b, "a property this engine doesn't animate");
                return -1;
            }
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
    s.target_ptr = target;
    s.target_flush_epoch = graveyard_flush_epoch();
    s.key_attr = attr;
    s.key_custom_type = b.custom_type;
    const SlotKey key{s.target, attr, uint8_t(s.kind), b.custom_type, 0};
    const int32_t existing = rt.slot_keys.find(key);
    if (existing >= 0) return existing;
    read_slot(s, target, s.def, &s.def_obj);
    rt.slots.push_back(s);
    rt.slot_blends.emplace_back();
    const int32_t index = int32_t(rt.slots.size() - 1);
    rt.slot_keys.emplace(key, index);
    return index;
}

// Finds (or makes) the slot a binding drives, -1 when it binds to nothing.
int32_t bind_one(Animator* a, AnimatorRuntime& rt, const ClipData& clip, size_t binding_index, const Binding& b) {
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
    Il2CppClass* sk = b.type_id == 114 ? clip.resolve_binding_script(binding_index) : nullptr;
    return bind_one_resolved(rt, t, b, sk);
}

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
    const uint64_t cur_retire_epoch = object_retire_epoch();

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
                        cached->chain_sigs[size_t(i)].overrides != chain[i]->overrides) {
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
                    const ClipData* cd = raw->data.get();
                    if (raw->instance_id != sig.instance_id || cd != sig.data ||
                        (cd && cd->bindings.size() != sig.binding_count)) {
                        match = false;
                        break;
                    }
                }
            }
            if (match && !cached->unresolved_scripts.empty()) {
                for (const auto& [ci, bi] : cached->unresolved_scripts) {
                    AnimationClip* raw = cached->resolved_clips[ci];
                    if (raw && raw->data && raw->data->resolve_binding_script(bi) != nullptr) {
                        match = false;
                        break;
                    }
                }
            }
            if (match) {
                if (gen_changed) cached->clip_gen = cur_clip_gen;
                cached->ctrl_retire_epoch = cur_retire_epoch;
                return ctrl->binding_plan;
            }
        }
    }

    auto plan = std::make_shared<CompiledControllerBindings>();
    plan->data = owner->data.get();
    plan->owner = owner;
    plan->is_override = is_override;
    plan->clip_gen = cur_clip_gen;
    plan->ctrl_retire_epoch = cur_retire_epoch;
    if (is_override) {
        plan->chain_sigs.reserve(size_t(chain_len));
        for (int i = 0; i < chain_len; i++) plan->chain_sigs.push_back({chain[i], chain[i]->overrides});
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
        const ClipData* cd = live ? raw->data.get() : nullptr;
        plan->clip_sigs.push_back({base_raw, raw, live, live ? raw->instance_id : 0, cd, cd ? cd->bindings.size() : 0});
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

void bind(Animator* a, AnimatorRuntime& rt) {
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
    rt.clip_cache.clear();
    rt.path_snapshot.clear();
    rt.paths.clear();
    rt.renderers.clear();
    rt.renderer_ptrs.clear();
    rt.renderer_ptrs_epoch = 0;
    rt.pending_pulse_off.clear();
    invalidate_single_cache(rt);
    Transform* root = a->game_object ? a->game_object->transform() : nullptr;
    if (!root || !controller_live(a)) return;

    auto plan = compiled_controller_bindings(a->controller);
    const uint64_t cur_id_ep = instance_id_change_epoch();
    const uint64_t cur_mc_ep = managed_class_epoch();
    const uint64_t cur_props_ver = g_registered_props_version.load(std::memory_order_relaxed);
    const uint64_t cur_flush_ep = graveyard_flush_epoch();

    // Fast path: reuse per-Animator structural bind cache across pooled SetActive(false)/SetActive(true) cycles
    // when hierarchy structure, controller plan, and global epochs are unchanged.
    if (plan && !plan->has_material_bindings && a->bind_cache) {
        const AnimatorBindCache& bc = *a->bind_cache;
        if (bc.controller_id == a->controller->instance_id && bc.plan.get() == plan.get() &&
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
                    s.target = st.target;
                    s.target_ptr = st.target_ptr;
                    s.target_flush_epoch = cur_flush_ep;
                    s.prop = st.prop;
                    s.field_class = st.field_class;
                    s.prop_id = st.prop_id;
                    s.offset = st.offset;
                    s.index = st.index;
                    s.key_attr = st.key_attr;
                    s.key_custom_type = st.key_custom_type;
                    if (s.target_ptr && !s.target_ptr->destroyed && !s.target_ptr->destroying)
                        read_slot(s, s.target_ptr, s.def, &s.def_obj);
                }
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
        rt.compiled_unique_slots.reserve(plan->unique.size());
        for (const auto& ub : plan->unique) {
            Transform* t = ub.path_index < 0 ? root : resolved[size_t(ub.path_index)];
            rt.compiled_unique_slots.push_back(t ? bind_one_resolved(rt, t, ub.binding, ub.script_class) : -1);
        }
        rt.compiled_plan = plan;

        if (!plan->has_material_bindings) {
            auto bc = std::make_shared<AnimatorBindCache>();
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
            bc->slots.reserve(rt.slots.size());
            for (const Slot& s : rt.slots) {
                bc->slots.push_back({s.kind, s.width, s.discrete, s.comp, s.vtype, s.target, s.target_ptr,
                                     s.prop, s.field_class, s.prop_id, s.offset, s.index, s.key_attr,
                                     s.key_custom_type});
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
        collect_paths_full(root, 0xffffffffu, false, rt.paths, 0);
        rt.paths_full = true;
        for (AnimationClip* c : a->controller->all_clips()) {
            if (!c || !c->data || rt.clip_slots.count(c->instance_id)) continue;
            std::vector<int32_t> per;
            per.reserve(c->data->bindings.size());
            for (size_t bi = 0; bi < c->data->bindings.size(); bi++)
                per.push_back(bind_one(a, rt, *c->data, bi, c->data->bindings[bi]));
            rt.clip_slots.emplace(c->instance_id, std::move(per));
        }
    }

    static const bool trace = std::getenv("RADICAL_ANIM_TRACE") != nullptr;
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
            rt->fired_triggers.clear();
            rt->bound = false;
            rt->paths_full = false;
            rt->slot_keys_built = false;
            rt->root_motion = false;
            rt->has_on_animator_move = false;
            rt->was_active = false;
            rt->slots.clear();
            rt->slot_blends.clear();
            rt->compiled_plan.reset();
            rt->bind_cache_ref.reset();
            rt->compiled_unique_slots.clear();
            rt->clip_slots.clear();
            rt->last_clip_id = 0;
            rt->last_compiled_map = nullptr;
            rt->last_direct_slots = nullptr;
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
            rt->stamp = 0;
            rt->pending_pulse_off.clear();
            invalidate_single_cache(*rt);
            rt->delta_position = {0, 0, 0};
            rt->velocity = {0, 0, 0};
            pool.push_back(std::move(rt));
            return;
        }
    }
}

// A replayed ON pulse is written OFF at the Animator's next evaluation (pending_pulse_off). When the Animator stops,
// rebinds or swaps its runtime first, nothing would write that OFF if the state it resumes doesn't animate the
// binding, and the target would stay on for good: write it here, before the bookkeeping goes. `rt` is a->runtime,
// which the caller holds. False when a script the writes ran destroyed the Animator or replaced its runtime.
bool finish_pulse_offs(Animator* a, AnimatorRuntime* rt) {
    if (!rt || rt->pending_pulse_off.empty()) return true;
    std::vector<int32_t> pending;
    pending.swap(rt->pending_pulse_off);
    const int32_t id = a->instance_id;
    const float off[4] = {0, 0, 0, 0};
    for (int32_t si : pending) {
        if (si < 0 || size_t(si) >= rt->slots.size()) continue;
        const Slot& s = rt->slots[size_t(si)];
        if (!is_activation_kind(s.kind)) continue;
        Object* o = slot_target(s);
        if (!o) continue;
        if (write_slot(s, o, off, 0) && (find_object(id) != a || a->runtime.get() != rt)) return false;
    }
    return true;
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
        rt->machines[m].cur = make_playing(entry_state(*rt, m, false), 0);
    }
    a->runtime = std::move(rt);
}

AnimatorRuntime* runtime_fast(Animator* a, uint64_t flush_epoch) {
    if (!a) return nullptr;
    AnimatorRuntime* rt = a->runtime.get();
    if (rt && flush_epoch != 0 && a->controller && a->controller == rt->cached_controller &&
        rt->cached_controller_epoch == flush_epoch && !a->controller->destroyed && !a->controller->destroying &&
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
        if (a->runtime) drop_runtime(a->runtime);
        return nullptr;
    }
    if (rt && (rt->controller_id != a->controller->instance_id || rt->data.get() != data_ptr_of(a->controller))) {
        drop_runtime(a->runtime);
        rt = nullptr;
    }
    if (!rt) {
        init_runtime(a);
        rt = a->runtime.get();
    }
    if (rt && flush_epoch != 0 && a->controller) {
        if (a->controller->data) {
            rt->cached_controller = a->controller;
            rt->cached_data_owner = nullptr;
            rt->cached_controller_epoch = flush_epoch;
        } else if (a->controller->base_controller &&
                   object_from_ptr(reinterpret_cast<intptr_t>(a->controller->base_controller)) &&
                   a->controller->base_controller->data) {
            rt->cached_controller = a->controller;
            rt->cached_data_owner = a->controller->base_controller;
            rt->cached_controller_epoch = flush_epoch;
        }
    }
    return rt;
}

AnimatorRuntime* runtime(Animator* a) { return runtime_fast(a, 0); }

// ---- evaluation ----

void gather(Animator* a, AnimatorRuntime& rt, int32_t layer, LayerMotions& out, std::vector<Leaf>& leaves,
            uint64_t flush_epoch = 0) {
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
        if (!tree || tree->nodes.empty()) return;
        float offset = st->cycle_offset;
        if (st->cycle_offset_param != 0xffffffffu && st->cycle_offset_param != 0)
            offset = param_float_at(rt, resolve_param_index(*rt.data, st->cycle_offset_param, st->cycle_offset_param_index));
        const float dir = state_clip_dir(*st);
        const float prev_nt = dir * p.prev;
        const float nt = dir * p.time;
        const bool events_only = sw <= 0.0f;
        if (tree->nodes[0].children.empty()) {
            const BlendNode& leaf = tree->nodes[0];
            AnimationClip* c = resolve_clip_fast(a->controller, &rt, leaf.clip_index, flush_epoch);
            if (!c || !c->data) return;
            if (events_only && c->data->events.empty()) return;
            out.list.push_back({c, c->data.get(), events_only ? 0.0f : sw, prev_nt, nt, p.fresh, c->loop_time,
                                c->length, offset + leaf.cycle_offset, which, events_only});
            return;
        }
        leaves.clear();
        collect_leaves(rt, *tree, 0, 1.0f, 0, leaves);
        for (const Leaf& l : leaves) {
            AnimationClip* c = resolve_clip_fast(a->controller, &rt, l.clip_index, flush_epoch);
            if (!c || !c->data || l.weight <= 0.0f) continue;
            if (events_only && c->data->events.empty()) continue;
            out.list.push_back({c, c->data.get(), events_only ? 0.0f : sw * l.weight, prev_nt, nt, p.fresh, c->loop_time,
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

void collect_events(const Animator* a, const Contribution& c, std::vector<PendingEvent>& out) {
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
                    out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id});
            }
            return;
        }
        const float k0 = std::floor(lo), k1 = std::floor(hi);
        for (float k = k0; k >= k1 && k >= k0 - 4.0f; k -= 1.0f) {
            for (size_t i = d.events.size(); i-- > 0;) {
                const float e = k + d.events[i].time / c.length;
                if (e >= hi && (inclusive ? e <= lo : e < lo))
                    out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id});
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
            if ((inclusive ? e >= lo : e > lo) && e <= hi) out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id});
        }
        return;
    }
    // Looping: every crossing of k + e in (lo, hi], at most a few loops in one step.
    const float k0 = std::floor(lo), k1 = std::floor(hi);
    for (float k = k0; k <= k1 && k <= k0 + 4; k += 1.0f) {
        for (size_t i = 0; i < d.events.size(); i++) {
            const float e = k + d.events[i].time / c.length;
            if ((inclusive ? e >= lo : e > lo) && e <= hi) out.push_back({a->game_object->instance_id, c.clip->data, i, c.clip->instance_id});
        }
    }
}

// Finds discrete m_IsActive / m_Enabled pulses completely skipped over during [prev_nt, nt] whose value differs
// from the curve's sampled value at `nt`. Results are emitted in ascending binding_index order (deduplicated).
void collect_missed_pulses(const ClipData& d, float prev_nt, float nt, float cycle_offset, float length, bool loop,
                           bool fresh, DiscretePulseMode mode, const float* vals, std::vector<PendingPulse>& out) {
    out.clear();
    if (mode == DiscretePulseMode::Off || length <= 0.0f || !d.has_pulses()) return;
    float lo = prev_nt + cycle_offset, hi = nt + cycle_offset;
    if (!loop) {
        lo = std::clamp(lo, 0.0f, 1.0f);
        hi = std::clamp(hi, 0.0f, 1.0f);
    }
    if (lo == hi) return;
    const bool forward = hi > lo;
    const bool entry_only = mode == DiscretePulseMode::EntryOnly;
    if (entry_only && !fresh) return;
    const float inv_len = 1.0f / length;
    const size_t nbind = d.bindings.size();
    for (const DiscretePulse& p : d.pulses) {
        const uint32_t bi = p.binding_index;
        if (bi >= nbind) continue;
        const bool cur_on = vals[d.bindings[bi].first_curve] > 0.5f;
        if (p.value == cur_on) continue;  // current sample already matches the pulse's state
        const float p0 = p.t_start * inv_len;
        const float p1 = p.t_end * inv_len;
        bool missed = false;
        if (!loop) {
            if (forward) {
                missed = entry_only ? (fresh && lo >= p0 && lo < p1 && hi >= p1)
                                    : ((fresh ? (lo < p1) : (lo < p0)) && hi >= p1);
            } else {
                missed = entry_only ? (fresh && lo >= p0 && lo < p1 && hi < p0)
                                    : ((fresh ? (lo >= p0) : (lo >= p1)) && hi < p0);
            }
        } else if (forward) {
            const float k0 = std::floor(lo);
            const float k1 = std::min(std::floor(hi) + 1.0f, k0 + 5.0f);
            for (float k = k0; k <= k1; k += 1.0f) {
                const float a = k + p0, b = k + p1;
                if (entry_only ? (fresh && lo >= a && lo < b && hi >= b)
                               : ((fresh ? (lo < b) : (lo < a)) && hi >= b)) {
                    missed = true;
                    break;
                }
            }
        } else {
            const float k0 = std::floor(lo) + 1.0f;
            const float k1 = std::max(std::floor(hi), k0 - 5.0f);
            for (float k = k0; k >= k1; k -= 1.0f) {
                const float a = k + p0, b = k + p1;
                if (entry_only ? (fresh && lo >= a && lo < b && hi < a)
                               : ((fresh ? (lo >= a) : (lo >= b)) && hi < a)) {
                    missed = true;
                    break;
                }
            }
        }
        if (missed && (out.empty() || out.back().binding_index != bi)) {
            out.push_back({bi, p.value ? kPulseOn : kPulseOffRetrigger});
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
void accumulate(const Slot& s, SlotBlend& sb, uint32_t stamp, const float* v, const float* ref, float w,
                bool discrete_obj, int32_t obj, uint8_t state, uint8_t pulse = kPulseNone) {
    if (sb.layer_stamp != stamp) {
        sb.layer_stamp = stamp;
        sb.acc[0] = sb.acc[1] = sb.acc[2] = sb.acc[3] = 0;
        sb.ref_acc[0] = sb.ref_acc[1] = sb.ref_acc[2] = sb.ref_acc[3] = 0;
        sb.w = 0;
        sb.w_state[0] = sb.w_state[1] = 0;
        sb.obj = 0;
        sb.obj_w = -1;
        sb.layer_pulse = kPulseNone;
    }
    if (state < 2) sb.w_state[state] += w;
    if (discrete_obj || s.discrete) {
        if (w > sb.obj_w) {
            sb.obj_w = w;
            sb.obj = obj;
            sb.layer_pulse = pulse;
            std::memcpy(sb.acc, v, sizeof(float) * s.width);
        }
        sb.w += w;
        return;
    }
    if (is_activation_kind(s.kind) && w > sb.obj_w) {
        sb.obj_w = w;
        sb.layer_pulse = pulse;
    }
    add_weighted(s, sb.acc, sb.w > 0, v, w);
    if (ref) add_weighted(s, sb.ref_acc, sb.w > 0, ref, w);
    sb.w += w;
}

void normalize_quat(float* q) {
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 1e-8f)
        for (int i = 0; i < 4; i++) q[i] /= n;
    else
        q[0] = q[1] = q[2] = 0, q[3] = 1;
}

struct CullingCache {
    bool valid = false;
    uint64_t cam_gen = ~uint64_t(0);
    uint64_t flush_epoch = 0;
    std::vector<Camera*> cams;
};

bool renderer_visible(Object* o, const std::vector<Camera*>& cams) {
    auto* r = static_cast<render::Renderer*>(o);
    if (!r->enabled || !r->game_object || !player::active_in_hierarchy(r->game_object)) return false;
    Vector3 c, e;
    r->compute_world_bounds(c, e);
    const uint32_t layer_bit = 1u << (r->game_object->layer & 31);
    const float sw = float(player::state.screen_width);
    const float sh = float(player::state.screen_height);
    for (Camera* cam : cams) {
        if (!cam || cam->destroyed || cam->destroying || !cam->enabled || !cam->game_object ||
            !player::active_in_hierarchy(cam->game_object))
            continue;
        if (!(cam->culling_mask & layer_bit)) continue;
        if (!cam->orthographic) return true;
        Transform* ct = cam->game_object->transform();
        if (!ct) return true;
        const Vector3 cp = ct->position();
        const float aspect =
            (sh > 0.0f && cam->rect.height > 0.0f) ? (sw * cam->rect.width) / (sh * cam->rect.height) : 1.0f;
        const float hh = cam->orthographic_size;
        const float hw = hh * aspect;
        if (std::fabs(c.x - cp.x) <= hw + e.x && std::fabs(c.y - cp.y) <= hh + e.y) return true;
    }
    return false;
}

bool animator_visible(AnimatorRuntime& rt, CullingCache* cache, uint64_t flush_epoch) {
    const std::vector<int32_t>& rends = rt.bind_cache_ref ? rt.bind_cache_ref->renderers : rt.renderers;
    if (rends.empty()) return false;
    std::vector<Camera*> local_cams;
    const std::vector<Camera*>* cams = nullptr;
    if (cache) {
        const uint64_t gen = class_generation(ClassID::Camera);
        if (!cache->valid || cache->cam_gen != gen || (flush_epoch != 0 && cache->flush_epoch != flush_epoch)) {
            cache->cams = player::cameras();
            cache->cam_gen = gen;
            cache->flush_epoch = flush_epoch;
            cache->valid = true;
        }
        cams = &cache->cams;
    } else {
        local_cams = player::cameras();
        cams = &local_cams;
    }
    if (cams->empty()) return false;
    if (flush_epoch != 0 && rt.renderer_ptrs_epoch != flush_epoch) {
        rt.renderer_ptrs.assign(rends.size(), nullptr);
        for (size_t i = 0; i < rends.size(); i++) {
            Object* o = find_object(rends[i]);
            if (o && !o->destroying) rt.renderer_ptrs[i] = o;
        }
        rt.renderer_ptrs_epoch = flush_epoch;
    }
    if (flush_epoch != 0 && rt.renderer_ptrs.size() == rends.size()) {
        for (size_t i = 0; i < rends.size(); i++) {
            Object* o = rt.renderer_ptrs[i];
            if (o && !o->destroyed && !o->destroying && o->instance_id == rends[i]) {
                if (renderer_visible(o, *cams)) return true;
            } else if (o) {
                Object* fresh = find_object(rends[i]);
                rt.renderer_ptrs[i] = (fresh && !fresh->destroying) ? fresh : nullptr;
                if (rt.renderer_ptrs[i] && renderer_visible(rt.renderer_ptrs[i], *cams)) return true;
            }
        }
        return false;
    }
    for (int32_t id : rends) {
        Object* o = find_object(id);
        if (o && !o->destroying && renderer_visible(o, *cams)) return true;
    }
    return false;
}

void send_event(GameObject* go, const ClipData& d, const Event& e, const AnimationClip* clip);

// Whether the scene's value of a slot is still the one this Animator last wrote there (as the scene stores it: a
// bool as on/off, an integer field rounded).
bool scene_is_ours(const Slot& s, const SlotBlend& sb, const float* cur, int32_t cur_obj) {
    if (!sb.has_wrote) return false;
    switch (s.kind) {
        case Kind::Active:
        case Kind::BehaviourEnabled:
        case Kind::RendererEnabled: return (cur[0] > 0.5f) == (sb.wrote[0] > 0.5f);
        case Kind::Sprite:
        case Kind::MaterialRef:
        case Kind::ManagedObject: return cur_obj == sb.wrote_obj;
        case Kind::ManagedValue:
            if (s.vtype == VType::Bool) return (cur[0] > 0.5f) == (sb.wrote[0] > 0.5f);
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
    if (Object* o = pre_target ? pre_target : (flush_epoch ? slot_target_fast(s, flush_epoch) : slot_target(s))) {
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
    for (int i = 0; i < 4; i++) v[i] += (s.def[i] - v[i]) * wd;
    if (s.kind == Kind::Rotation) normalize_quat(v);
}

inline bool slot_may_run_scripts(Kind kind, const Property* prop = nullptr) {
    return kind == Kind::Active || kind == Kind::BehaviourEnabled ||
           (kind == Kind::Registered && (!prop || !prop->pure));
}

// Marks a runtime as evaluating for the scope and borrows a shared EvalScratch from the pool.
// Clears scratch vectors holding ClipData shared_ptrs on exit so clips are never retained past the step.
struct EvaluatingScope {
    AnimatorRuntime* rt;
    std::unique_ptr<EvalScratch> scratch;
    explicit EvaluatingScope(AnimatorRuntime* r) : rt(r) {
        // The scratch pool is a plain global: Animators evaluate on the main thread only. A worker that
        // evaluated them (parked #313) would need its own pool; thread_local is emulated TLS on MinGW
        // and vitasdk, too slow here.
        assert(!profile::detail::g_main_set.load(std::memory_order_relaxed) || profile::on_main());
        rt->evaluating = true;
        auto& pool = eval_scratch_pool();
        if (!pool.empty()) {
            scratch = std::move(pool.back());
            pool.pop_back();
        } else {
            scratch = std::make_unique<EvalScratch>();
        }
    }
    ~EvaluatingScope() {
        scratch->motions.list.clear();
        scratch->events.clear();
        auto& pool = eval_scratch_pool();
        if (pool.size() < kMaxPooledEvalScratch) pool.push_back(std::move(scratch));
        rt->evaluating = false;
    }
};

// One step of one Animator: the state machines, then the scene. `dt` is already the Animator's own time step.
// Returns true if any managed script or registered property setter may have executed (so callers invalidate caches).
//
// Lifetime: scripts run from here (OnEnable and OnDisable through the writes, OnDidApplyAnimationProperties,
// OnAnimatorMove, events) may destroy the Animator, replace its controller or runtime, or call into it again.
// `hold` keeps the runtime alive for the whole step, slots are walked by index, and after every managed call the
// step goes on only while the Animator is alive (find_object: a destroyed one is retired, its memory kept until the
// frame's flush, core/object.h) and still has this runtime. A nested Update() of the same runtime is ignored.
bool evaluate(Animator* a, float dt, float time_scale, bool unscaled, CullingCache* culling = nullptr,
              bool runtime_validated = false, uint64_t flush_epoch = 0) {
    if (flush_epoch == 0) flush_epoch = graveyard_flush_epoch();
    if (!runtime_validated && !runtime_fast(a, flush_epoch)) return false;
    const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
    AnimatorRuntime* rt = hold.get();
    if (!rt || rt->evaluating) return false;
    EvaluatingScope scope(rt);
    bool ran_scripts = false;
    const int32_t id = a->instance_id;
    auto still_ours = [&]() { return find_object(id) == a && a->runtime.get() == rt; };
    const float step = dt * a->speed;
    if (!rt->bound) {
        if (!finish_pulse_offs(a, rt)) return true;  // bind() drops the queue with the old slots
        bind(a, *rt);
        flush_epoch = graveyard_flush_epoch();
    }

    bool write = true;
    if (a->culling_mode != 0 && !animator_visible(*rt, culling, flush_epoch)) {
        if (a->culling_mode == 2) return false;  // CullCompletely: nothing moves
        write = false;                           // CullUpdateTransforms: the state machines run, nothing is written
    }

    const size_t nlayers = rt->data->layers.size();
    std::vector<uint8_t>& stepped = scope.scratch->stepped;
    stepped.assign(rt->machines.size(), 0);
    for (size_t l = 0; l < nlayers; l++) {
        const uint32_t m = rt->data->layers[l].state_machine;
        if (m >= stepped.size() || stepped[m]) continue;
        stepped[m] = 1;
        step_machine(a, *rt, int32_t(l), step, flush_epoch, &scope.scratch->leaves);
    }
    // Every layer has seen this step's triggers: those a transition took are reset now.
    flush_triggers(*rt);

    // Motions of every layer, blended into the slots.
    // Stamps mark which pass last touched a slot: one for the frame's result, one per layer pass, never reused.
    const bool track_hold = rt->data->needs_hold_tracking;
    const DiscretePulseMode pulse_mode = resolve_discrete_pulse_mode();
    bool frame_has_pulse = false;
    uint32_t out_stamp = 0;
    LayerMotions& motions = scope.scratch->motions;
    std::vector<float>& values = scope.scratch->values;
    std::vector<float>& ref_values = scope.scratch->ref_values;
    std::vector<PendingEvent>& events = scope.scratch->events;
    events.clear();
    std::vector<int32_t>& touched = scope.scratch->touched;
    std::vector<PendingPulse>& pending_pulses = scope.scratch->pulses;
    Vector3 root_delta{0, 0, 0};
    float base_wd = 1;  // the base layer's write-defaults weight

    auto lookup_clip_slots = [&](const AnimationClip* clip, const ClipData& d, uint32_t clip_index,
                                 const std::vector<int32_t>*& compiled_map,
                                 const std::vector<int32_t>*& direct_slots) {
        const int32_t cid = clip->instance_id;
        if (cid == rt->last_clip_id && (rt->last_compiled_map || rt->last_direct_slots)) {
            compiled_map = rt->last_compiled_map;
            direct_slots = rt->last_direct_slots;
            return;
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
                // A clip not seen at bind time (an override set later): bind against the bind-time path snapshot.
                materialize_path_snapshot(*rt);
                std::vector<int32_t> per;
                per.reserve(d.bindings.size());
                for (size_t bi = 0; bi < d.bindings.size(); bi++)
                    per.push_back(bind_one(a, *rt, d, bi, d.bindings[bi]));
                cs = rt->clip_slots.emplace(cid, std::move(per)).first;
            }
            direct_slots = &cs->second;
        }
        rt->last_clip_id = cid;
        rt->last_compiled_map = compiled_map;
        rt->last_direct_slots = direct_slots;
    };

    // Fast path: single-layer, non-transitioning, single-leaf state without root motion.
    // Bypasses gather()/LayerMotions and skips ClipData::sample() + binding loop when (clip, t, wd) matches
    // the previous evaluation.
    bool used_single_fast_path = false;
    if (nlayers == 1 && !rt->root_motion) {
        const StateMachine* sm = machine_of(*rt, 0);
        const MachineRuntime* mr = machine_rt(*rt, 0);
        if (sm && mr && !mr->in_transition) {
            const State* cur_st = state_at(*sm, mr->cur.state);
            const uint32_t motion_set = rt->data->layers[0].motion_set;
            const BlendTree* tree = cur_st ? cur_st->tree(motion_set) : nullptr;
            if (!tree || tree->nodes.empty() || tree->nodes[0].children.empty()) {
                used_single_fast_path = true;
                base_wd = (cur_st ? cur_st->write_defaults : true) ? 1.0f : 0.0f;
                if (a->fire_events && !mr->dropped.empty()) {
                    for (const Playing& dp : mr->dropped) {
                        const State* dst = state_at(*sm, dp.state);
                        const BlendTree* dtree = dst ? dst->tree(motion_set) : nullptr;
                        if (!dtree || dtree->nodes.empty()) continue;
                        float doff = dst->cycle_offset;
                        if (dst->cycle_offset_param != 0xffffffffu && dst->cycle_offset_param != 0)
                            doff = param_float_at(*rt, resolve_param_index(*rt->data, dst->cycle_offset_param,
                                                                           dst->cycle_offset_param_index));
                        const float ddir = state_clip_dir(*dst);
                        if (dtree->nodes[0].children.empty()) {
                            const BlendNode& dl = dtree->nodes[0];
                            AnimationClip* dc =
                                resolve_clip_fast(a->controller, rt, dl.clip_index, flush_epoch);
                            if (dc && dc->data && !dc->data->events.empty()) {
                                const Contribution dcon{dc, dc->data.get(), 0.0f, ddir * dp.prev, ddir * dp.time,
                                                        dp.fresh, dc->loop_time, dc->length, doff + dl.cycle_offset, 2,
                                                        true};
                                collect_events(a, dcon, events);
                            }
                        } else {
                            scope.scratch->leaves.clear();
                            collect_leaves(*rt, *dtree, 0, 1.0f, 0, scope.scratch->leaves);
                            for (const Leaf& dl : scope.scratch->leaves) {
                                AnimationClip* dc =
                                    resolve_clip_fast(a->controller, rt, dl.clip_index, flush_epoch);
                                if (dc && dc->data && dl.weight > 0.0f && !dc->data->events.empty()) {
                                    const Contribution dcon{dc, dc->data.get(), 0.0f, ddir * dp.prev, ddir * dp.time,
                                                            dp.fresh, dc->loop_time, dc->length,
                                                            doff + dl.cycle_offset, 2, true};
                                    collect_events(a, dcon, events);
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
                    clip = resolve_clip_fast(a->controller, rt, clip_index, flush_epoch);
                }
                if (clip && clip->data && !clip->data->bindings.empty()) {
                    const ClipData& d = *clip->data;
                    float offset = cur_st->cycle_offset;
                    if (cur_st->cycle_offset_param != 0xffffffffu && cur_st->cycle_offset_param != 0)
                        offset = param_float_at(*rt, resolve_param_index(*rt->data, cur_st->cycle_offset_param,
                                                                         cur_st->cycle_offset_param_index));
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
                    const bool may_cross_pulse =
                        pulse_mode != DiscretePulseMode::Off && d.has_pulses() &&
                        (mr->cur.fresh ||
                         (pulse_mode == DiscretePulseMode::Always && prev_nt != nt &&
                          (clip->loop_time ||
                           (std::min(prev_nt, nt) + total_offset < 1.0f &&
                            std::max(prev_nt, nt) + total_offset > 0.0f))));
                    const uint64_t cur_retire_ep = object_retire_epoch();
                    if (!may_cross_pulse && rt->last_single_clip == clip && rt->last_single_data == &d &&
                        rt->last_single_t == t && rt->last_single_wd == base_wd &&
                        rt->last_single_out_stamp == rt->stamp &&
                        (!rt->last_single_has_pptr || rt->last_single_pptr_epoch == cur_retire_ep)) {
                        out_stamp = rt->last_single_out_stamp;
                    } else {
                        out_stamp = ++rt->stamp;
                        const std::vector<int32_t>* compiled_map = nullptr;
                        const std::vector<int32_t>* direct_slots = nullptr;
                        lookup_clip_slots(clip, d, clip_index, compiled_map, direct_slots);
                        values.resize(d.curve_count());
                        d.sample(t, values.data());
                        const float* vals = values.data();
                        const size_t nbind =
                            std::min(d.bindings.size(), compiled_map ? compiled_map->size() : direct_slots->size());
                        const int32_t* unique_slots = compiled_map ? rt->compiled_unique_slots.data() : nullptr;
                        const int32_t* map_data = compiled_map ? compiled_map->data() : direct_slots->data();
                        Slot* slot_data = rt->slots.data();
                        SlotBlend* blend_data = rt->slot_blends.data();
                        bool had_pptr = false;
                        for (size_t bi = 0; bi < nbind; bi++) {
                            const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                            if (si < 0) continue;
                            Slot& s = slot_data[size_t(si)];
                            if (s.kind == Kind::Root) continue;
                            SlotBlend& sb = blend_data[size_t(si)];
                            const Binding& b = d.bindings[bi];
                            if (b.is_pptr) {
                                had_pptr = true;
                                sb.out[0] = sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                                sb.out_obj = d.resolve_pptr_id_fast(round_pptr_index(vals[b.first_curve]), flush_epoch);
                            } else {
                                sb.out_obj = 0;
                                if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                                    const Quaternion q = euler_to_quat(vals[b.first_curve], vals[b.first_curve + 1],
                                                                       vals[b.first_curve + 2]);
                                    sb.out[0] = q.x, sb.out[1] = q.y, sb.out[2] = q.z, sb.out[3] = q.w;
                                } else {
                                    sb.out[0] = vals[b.first_curve];
                                    if (b.curves == 3) {
                                        sb.out[1] = vals[b.first_curve + 1];
                                        sb.out[2] = vals[b.first_curve + 2];
                                        sb.out[3] = 0.0f;
                                    } else if (b.curves == 4) {
                                        sb.out[1] = vals[b.first_curve + 1];
                                        sb.out[2] = vals[b.first_curve + 2];
                                        sb.out[3] = vals[b.first_curve + 3];
                                        if (s.kind == Kind::Rotation) normalize_quat(sb.out);
                                    } else {
                                        sb.out[1] = sb.out[2] = sb.out[3] = 0.0f;
                                    }
                                }
                            }
                            if (track_hold) set_hold(s, sb, sb.out, sb.out_obj);
                            s.out_stamp = out_stamp;
                        }
                        if (may_cross_pulse) {
                            collect_missed_pulses(d, prev_nt, nt, total_offset, clip->length, clip->loop_time,
                                                  mr->cur.fresh, pulse_mode, vals, pending_pulses);
                            for (const PendingPulse& pp : pending_pulses) {
                                if (pp.binding_index >= nbind) continue;
                                const int32_t si = compiled_map ? unique_slots[size_t(map_data[pp.binding_index])]
                                                                : map_data[pp.binding_index];
                                if (si < 0 || !is_activation_kind(slot_data[size_t(si)].kind) ||
                                    !pulse_replay_allowed(slot_data[size_t(si)]))
                                    continue;
                                SlotBlend& sb = blend_data[size_t(si)];
                                if (pp.pulse == kPulseOn) sb.out[0] = 1.0f;
                                sb.out_pulse = pp.pulse;
                                frame_has_pulse = true;
                            }
                        }
                        if (frame_has_pulse) {
                            invalidate_single_cache(*rt);
                        } else {
                            rt->last_single_clip = clip;
                            rt->last_single_data = &d;
                            rt->last_single_t = t;
                            rt->last_single_wd = base_wd;
                            rt->last_single_out_stamp = out_stamp;
                            rt->last_single_has_pptr = had_pptr;
                            rt->last_single_pptr_epoch = had_pptr ? object_retire_epoch() : cur_retire_ep;
                        }
                    }
                } else {
                    if (clip && clip->data && a->fire_events && !clip->data->events.empty()) {
                        float offset = cur_st->cycle_offset;
                        if (cur_st->cycle_offset_param != 0xffffffffu && cur_st->cycle_offset_param != 0)
                            offset = param_float_at(*rt, resolve_param_index(*rt->data, cur_st->cycle_offset_param,
                                                                             cur_st->cycle_offset_param_index));
                        const float dir = state_clip_dir(*cur_st);
                        const Contribution con{clip, clip->data.get(), 1.0f, dir * mr->cur.prev, dir * mr->cur.time,
                                               mr->cur.fresh, clip->loop_time, clip->length, offset + leaf_cycle_offset,
                                               0, false};
                        collect_events(a, con, events);
                    }
                    out_stamp = ++rt->stamp;
                    invalidate_single_cache(*rt);
                }
            }
        }
    }

    if (!used_single_fast_path) {
        out_stamp = ++rt->stamp;
        invalidate_single_cache(*rt);
    }

    for (size_t l = 0; !used_single_fast_path && l < nlayers; l++) {
        const float lw = rt->layer_weights[l];
        gather(a, *rt, int32_t(l), motions, scope.scratch->leaves, flush_epoch);
        if (l == 0) base_wd = motions.wd_weight;
        const bool composes = l == 0 || lw > 0.0f;  // a layer at weight 0 changes nothing
        // Fast path: single-layer, single full-weight clip (e.g. root motion).
        if (nlayers == 1 && motions.list.size() == 1 && composes) {
            const Contribution& c = motions.list[0];
            if (!c.events_only && c.weight == 1.0f && motions.state_weight[0] == 1.0f &&
                motions.state_weight[1] == 0.0f) {
                if (a->fire_events) collect_events(a, c, events);
                const std::vector<int32_t>* compiled_map = nullptr;
                const std::vector<int32_t>* direct_slots = nullptr;
                lookup_clip_slots(c.clip, *c.data, 0xffffffffu, compiled_map, direct_slots);
                const ClipData& d = *c.data;
                if (!d.bindings.empty()) {
                    values.resize(d.curve_count());
                    const float t = clip_time(c, c.nt);
                    d.sample(t, values.data());
                    const size_t nbind =
                        std::min(d.bindings.size(), compiled_map ? compiled_map->size() : direct_slots->size());
                    const int32_t* unique_slots = compiled_map ? rt->compiled_unique_slots.data() : nullptr;
                    const int32_t* map_data = compiled_map ? compiled_map->data() : direct_slots->data();
                    for (size_t bi = 0; bi < nbind; bi++) {
                        const int32_t si = compiled_map ? unique_slots[size_t(map_data[bi])] : map_data[bi];
                        if (si < 0) continue;
                        Slot& s = rt->slots[size_t(si)];
                        const Binding& b = d.bindings[bi];
                        if (s.kind == Kind::Root) {
                            const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                            const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                            root_delta.x += p1.x - p0.x;
                            root_delta.y += p1.y - p0.y;
                            root_delta.z += p1.z - p0.z;
                            continue;
                        }
                        SlotBlend& sb = rt->slot_blends[size_t(si)];
                        float v[4] = {0, 0, 0, 0};
                        int32_t obj = 0;
                        if (b.is_pptr) {
                            obj = d.resolve_pptr_id_fast(round_pptr_index(values[b.first_curve]), flush_epoch);
                        } else if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                            const Quaternion q = euler_to_quat(values[b.first_curve], values[b.first_curve + 1],
                                                               values[b.first_curve + 2]);
                            v[0] = q.x, v[1] = q.y, v[2] = q.z, v[3] = q.w;
                        } else {
                            for (int k = 0; k < b.curves && k < 4; k++) v[k] = values[b.first_curve + uint32_t(k)];
                            if (s.kind == Kind::Rotation) normalize_quat(v);
                        }
                        std::memcpy(sb.out, v, sizeof sb.out);
                        sb.out_obj = obj;
                        if (track_hold) set_hold(s, sb, v, obj);
                        s.out_stamp = out_stamp;
                    }
                    if (pulse_mode != DiscretePulseMode::Off && d.has_pulses()) {
                        collect_missed_pulses(d, c.prev_nt, c.nt, c.cycle_offset, c.length, c.loop, c.fresh,
                                              pulse_mode, values.data(), pending_pulses);
                        for (const PendingPulse& pp : pending_pulses) {
                            if (pp.binding_index >= nbind) continue;
                            const int32_t si = compiled_map ? unique_slots[size_t(map_data[pp.binding_index])]
                                                            : map_data[pp.binding_index];
                            if (si < 0 || !is_activation_kind(rt->slots[size_t(si)].kind) ||
                                !pulse_replay_allowed(rt->slots[size_t(si)]))
                                continue;
                            SlotBlend& sb = rt->slot_blends[size_t(si)];
                            if (pp.pulse == kPulseOn) sb.out[0] = 1.0f;
                            sb.out_pulse = pp.pulse;
                            frame_has_pulse = true;
                        }
                    }
                }
                break;
            }
        }
        const uint32_t layer_stamp = ++rt->stamp;
        touched.clear();
        for (const Contribution& c : motions.list) {
            if (a->fire_events && composes) collect_events(a, c, events);
            if (c.events_only || !composes) continue;
            const std::vector<int32_t>* compiled_map = nullptr;
            const std::vector<int32_t>* direct_slots = nullptr;
            lookup_clip_slots(c.clip, *c.data, 0xffffffffu, compiled_map, direct_slots);
            const ClipData& d = *c.data;
            if (d.bindings.empty()) continue;
            values.resize(d.curve_count());
            const float t = clip_time(c, c.nt);
            d.sample(t, values.data());
            // An additive layer adds each clip's difference from its reference pose, its first frame (Unity's default
            // additive reference pose).
            const bool additive = l > 0 && rt->data->layers[l].blending == kLayerAdditive;
            if (additive) {
                ref_values.resize(d.curve_count());
                d.sample(0.0f, ref_values.data());
            }
            const size_t nbind = std::min(d.bindings.size(), compiled_map ? compiled_map->size() : direct_slots->size());
            collect_missed_pulses(d, c.prev_nt, c.nt, c.cycle_offset, c.length, c.loop, c.fresh, pulse_mode,
                                  values.data(), pending_pulses);
            size_t pi = 0;
            for (size_t bi = 0; bi < nbind; bi++) {
                uint8_t bpulse = kPulseNone;
                if (pi < pending_pulses.size() && pending_pulses[pi].binding_index == bi)
                    bpulse = pending_pulses[pi++].pulse;
                const int32_t si =
                    compiled_map ? rt->compiled_unique_slots[size_t((*compiled_map)[bi])] : (*direct_slots)[bi];
                if (si < 0) continue;
                Slot& s = rt->slots[size_t(si)];
                const Binding& b = d.bindings[bi];
                if (s.kind == Kind::Root) {
                    const Vector3 p0 = root_at(c, b.first_curve, c.prev_nt);
                    const Vector3 p1 = root_at(c, b.first_curve, c.nt);
                    const float w = c.weight * (l == 0 ? 1.0f : lw);
                    root_delta.x += (p1.x - p0.x) * w;
                    root_delta.y += (p1.y - p0.y) * w;
                    root_delta.z += (p1.z - p0.z) * w;
                    continue;
                }
                if (bpulse != kPulseNone && (!is_activation_kind(s.kind) || !pulse_replay_allowed(s))) bpulse = kPulseNone;
                float v[4] = {0, 0, 0, 0}, ref[4] = {0, 0, 0, 0};
                int32_t obj = 0;
                auto value_of = [&](const std::vector<float>& vals, float* out) {
                    if (b.type_id == 4 && b.attribute == kTransformEuler && s.kind == Kind::Rotation) {
                        const Quaternion q = euler_to_quat(vals[b.first_curve], vals[b.first_curve + 1],
                                                           vals[b.first_curve + 2]);
                        out[0] = q.x, out[1] = q.y, out[2] = q.z, out[3] = q.w;
                    } else {
                        for (int k = 0; k < b.curves && k < 4; k++) out[k] = vals[b.first_curve + uint32_t(k)];
                        if (s.kind == Kind::Rotation) normalize_quat(out);
                    }
                };
                if (b.is_pptr) {
                    obj = d.resolve_pptr_id_fast(int32_t(std::lround(values[b.first_curve])), flush_epoch);
                } else {
                    value_of(values, v);
                    if (bpulse == kPulseOn) v[0] = 1.0f;
                    if (additive) value_of(ref_values, ref);
                }
                SlotBlend& sb = rt->slot_blends[size_t(si)];
                if (sb.layer_stamp != layer_stamp) touched.push_back(si);
                accumulate(s, sb, layer_stamp, v, additive && !b.is_pptr ? ref : nullptr, c.weight, b.is_pptr, obj,
                           c.state, bpulse);
            }
        }
        // This layer's values over the layers below.
        for (int32_t si : touched) {
            Slot& s = rt->slots[size_t(si)];
            SlotBlend& sb = rt->slot_blends[size_t(si)];
            // The weight the layer's states leave to the default: what each state that writes defaults doesn't
            // animate of this property. A state that doesn't write defaults leaves its part to the others.
            float wd_rest = 0;
            for (int k = 0; k < 2; k++)
                if (motions.state_wd[k]) wd_rest += std::max(0.0f, motions.state_weight[k] - sb.w_state[k]);
            // The layer's value from an accumulation: the weighted values, plus the default for wd_rest.
            auto layer_value = [&](const float* acc, float* out) {
                const float total = sb.w + wd_rest;
                if (s.kind == Kind::Rotation) {
                    const float dot = acc[0] * s.def[0] + acc[1] * s.def[1] + acc[2] * s.def[2] + acc[3] * s.def[3];
                    const float sign = dot < 0 ? -1.0f : 1.0f;
                    for (int i = 0; i < 4; i++) out[i] = acc[i] + sign * wd_rest * s.def[i];
                } else {
                    for (int i = 0; i < 4; i++) out[i] = acc[i] + wd_rest * s.def[i];
                }
                if (total > 0)
                    for (int i = 0; i < 4; i++) out[i] /= total;
                else
                    std::memcpy(out, s.def, sizeof s.def);
                if (s.kind == Kind::Rotation) normalize_quat(out);
            };
            const bool additive = l > 0 && rt->data->layers[l].blending == kLayerAdditive;
            float lv[4], ref[4];
            int32_t lobj = sb.obj;
            uint8_t lpulse = sb.layer_pulse;
            if (s.discrete) {
                std::memcpy(lv, sb.acc, sizeof lv);
                if (wd_rest > sb.w) {
                    std::memcpy(lv, s.def, sizeof lv);
                    lobj = s.def_obj;
                    lpulse = kPulseNone;
                }
                std::memcpy(ref, lv, sizeof ref);
            } else {
                layer_value(sb.acc, lv);
                if (additive) layer_value(sb.ref_acc, ref);
                if (!is_activation_kind(s.kind) || wd_rest > sb.w || lv[0] <= 0.5f) lpulse = kPulseNone;
            }
            const bool below = s.out_stamp == out_stamp;
            float base[4];
            int32_t base_obj;
            const uint8_t base_pulse = below ? sb.out_pulse : kPulseNone;
            if (below) {
                std::memcpy(base, sb.out, sizeof base);
                base_obj = sb.out_obj;
            } else if (l > 0) {
                rest_value(s, sb, base_wd, base, &base_obj, nullptr, flush_epoch);  // what the base layer leaves there
            } else {
                std::memcpy(base, s.def, sizeof base);
                base_obj = s.def_obj;
            }
            if (l == 0) {
                if (lpulse == kPulseOn) {
                    const float off_v[4] = {0, 0, 0, 0};
                    set_hold(s, sb, off_v, lobj);
                } else {
                    set_hold(s, sb, lv, lobj);
                }
            }
            float res[4];
            int32_t res_obj = lobj;
            uint8_t res_pulse = lpulse;
            if (l == 0 || (lw >= 1.0f && rt->data->layers[l].blending == kLayerOverride)) {
                std::memcpy(res, lv, sizeof res);
            } else if (additive) {
                if (s.discrete) {
                    std::memcpy(res, base, sizeof res);
                    res_obj = lw >= 0.5f ? lobj : base_obj;
                    res_pulse = lw >= 0.5f ? lpulse : base_pulse;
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
                if (s.discrete) {
                    res_obj = lw >= 0.5f ? lobj : base_obj;
                    res_pulse = lw >= 0.5f ? lpulse : base_pulse;
                } else if (is_activation_kind(s.kind)) {
                    res_pulse = res[0] > 0.5f ? (lw >= 0.5f ? lpulse : base_pulse) : kPulseNone;
                }
            }
            std::memcpy(sb.out, res, sizeof res);
            sb.out_obj = res_obj;
            sb.out_pulse = res_pulse;
            if (res_pulse != kPulseNone) frame_has_pulse = true;
            s.out_stamp = out_stamp;
        }
    }

    // Root motion.
    rt->delta_position = {0, 0, 0};
    rt->velocity = {0, 0, 0};
    if (rt->root_motion && a->game_object) {
        if (Transform* t = a->game_object->transform()) {
            const Vector3 wd = t->transform_vector(root_delta);
            rt->delta_position = wd;
            const float ts = unscaled ? 1.0f : time_scale;
            if (dt > 0.0f) rt->velocity = {wd.x / dt * ts, wd.y / dt * ts, wd.z / dt * ts};
        }
    }

    // The scene. Properties no layer animated get what the base layer's states leave them (rest_value).
    if (write) {
        std::vector<int32_t>& applied_scripts = scope.scratch->applied_scripts;
        applied_scripts.clear();
        std::vector<int32_t>& prev_pending_off = scope.scratch->prev_pending_pulse_off;
        std::vector<int32_t>& next_pending_off = scope.scratch->next_pending_pulse_off;
        prev_pending_off.clear();
        next_pending_off.clear();
        if (!rt->pending_pulse_off.empty()) prev_pending_off.swap(rt->pending_pulse_off);
        const bool had_pending_off = !prev_pending_off.empty();
        Object* last_wrap_obj = nullptr;
        Il2CppObject* last_wrap = nullptr;
        const size_t nslots = rt->slots.size();
        Slot* slot_data = rt->slots.data();
        SlotBlend* blend_data = rt->slot_blends.data();
        for (size_t si = 0; si < nslots; si++) {
            Slot& s = slot_data[si];
            if (s.kind == Kind::Root) continue;
            const bool animated = s.out_stamp == out_stamp;
            bool force_pulse_off = false;
            if (!animated && base_wd <= 0.0f) {
                if (!had_pending_off) continue;
                for (int32_t psi : prev_pending_off) {
                    if (psi == int32_t(si)) {
                        force_pulse_off = true;
                        break;
                    }
                }
                if (!force_pulse_off) continue;
            }
            Object* o = slot_target_fast(s, flush_epoch);
            if (!o) {
                if (frame_has_pulse && animated) blend_data[si].out_pulse = kPulseNone;
                continue;
            }
            float v_buf[4] = {0, 0, 0, 0};
            const float* v = nullptr;
            int32_t obj = 0;
            uint8_t slot_pulse = kPulseNone;
            if (animated) {
                SlotBlend& sb = blend_data[si];
                v = sb.out;
                obj = sb.out_obj;
                if (frame_has_pulse) {
                    slot_pulse = sb.out_pulse;
                    sb.out_pulse = kPulseNone;
                }
                if (track_hold) {
                    std::memcpy(sb.wrote, v, sizeof sb.wrote);
                    sb.wrote_obj = obj;
                    sb.has_wrote = true;
                    s.wrote_is_def = false;
                }
                if (slot_pulse == kPulseOn) next_pending_off.push_back(int32_t(si));
            } else if (force_pulse_off) {
                v = v_buf;  // {0, 0, 0, 0}: finish previous frame's transient ON-pulse
                if (track_hold) {
                    SlotBlend& sb = blend_data[si];
                    std::memcpy(sb.wrote, v, sizeof sb.wrote);
                    sb.wrote_obj = 0;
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
                SlotBlend& sb = blend_data[si];
                rest_value(s, sb, base_wd, v_buf, &obj, o, flush_epoch);
                v = v_buf;
                std::memcpy(sb.wrote, v, sizeof sb.wrote);
                sb.wrote_obj = obj;
                sb.has_wrote = true;
                s.wrote_is_def = false;
            }
            const Kind kind = s.kind;
            const Property* prop = s.prop;
            const int32_t target = s.target;
            // Missed OFF-pulse (1->0->1): if target is already active/enabled, deactivate first so OnDisable -> OnEnable fire.
            if (slot_pulse == kPulseOffRetrigger && v[0] > 0.5f) {
                bool pre_toggled = false;
                if (kind == Kind::Active) {
                    auto* go = static_cast<GameObject*>(o);
                    if (go->active_self()) {
                        player::set_active(go, false);
                        pre_toggled = true;
                    }
                } else if (kind == Kind::BehaviourEnabled) {
                    auto* b = static_cast<Behaviour*>(o);
                    if (b->enabled) {
                        player::set_behaviour_enabled(b, false);
                        pre_toggled = true;
                    }
                }
                if (pre_toggled) {
                    ran_scripts = true;
                    if (!still_ours()) return true;
                    flush_epoch = graveyard_flush_epoch();
                    last_wrap_obj = nullptr;
                    last_wrap = nullptr;
                    slot_data = rt->slots.data();
                    blend_data = rt->slot_blends.data();
                    o = slot_target_fast(slot_data[si], flush_epoch);
                    if (!o) continue;
                }
            }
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
            const bool changed = write_slot(slot_data[si], o, v, obj, pre_wrap);
            // Non-pure registered getters/setters may invoke arbitrary callbacks even when the value compares equal.
            if (kind == Kind::Registered && (!prop || !prop->pure)) {
                flush_epoch = graveyard_flush_epoch();
                last_wrap_obj = nullptr;
                last_wrap = nullptr;
            }
            if (changed) {
                if (kind == Kind::ManagedValue || kind == Kind::ManagedObject) applied_scripts.push_back(target);
                // Only Active/BehaviourEnabled/non-pure Registered writes can run scripts (OnEnable, OnDisable).
                if (slot_may_run_scripts(kind, prop)) {
                    ran_scripts = true;
                    if (!still_ours()) return true;
                    flush_epoch = graveyard_flush_epoch();
                    last_wrap_obj = nullptr;
                    last_wrap = nullptr;
                    slot_data = rt->slots.data();
                    blend_data = rt->slot_blends.data();
                }
            }
        }
        if (!next_pending_off.empty()) rt->pending_pulse_off.swap(next_pending_off);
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
    } else if (frame_has_pulse) {
        for (SlotBlend& sb : rt->slot_blends) sb.out_pulse = kPulseNone;
    }

    // OnAnimatorMove, or the motion applied to the Transform.
    if (rt->root_motion && a->game_object) {
        if (rt->has_on_animator_move) {
            std::vector<int32_t> scripts;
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
    if (!events.empty()) {
        ran_scripts = true;
        for (const PendingEvent& pe : events) {
            Object* go_obj = find_object(pe.go_id);
            auto* go = (go_obj && go_obj->class_id == ClassID::GameObject) ? static_cast<GameObject*>(go_obj) : nullptr;
            if (!go || go->destroying) break;
            const Event& e = pe.data->events[pe.index];
            if (g_event_observer) g_event_observer(go, e);
            Object* clip_obj = find_object(pe.clip_id);
            auto* clip = (clip_obj && clip_obj->class_id == ClassID::AnimationClip)
                             ? static_cast<AnimationClip*>(clip_obj)
                             : nullptr;
            send_event(go, *pe.data, e, clip);
        }
    }
    return ran_scripts;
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
    raw->was_active = false;
    if (!raw->pending_pulse_off.empty()) {
        const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
        if (!finish_pulse_offs(a, raw)) return;
    }
    if (a->write_defaults_on_disable) {
        std::shared_ptr<AnimatorRuntime> hold = a->runtime;
        AnimatorRuntime* rt = hold.get();
        const int32_t id = a->instance_id;
        write_defaults(a);
        // The writes may run OnEnable/OnDisable, which may destroy the Animator or give it another controller (and
        // runtime): then this one is no longer the Animator's to drop or keep.
        if (find_object(id) != a || a->runtime.get() != rt) return;
        hold.reset();
    }
    if (!a->keep_state_on_disable) drop_runtime(a->runtime);
    else raw->bound = false;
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
        rt.slot_keys_built = true;
        rt.paths.clear();
        collect_paths_full(root, 0xffffffffu, false, rt.paths, 0);
        rt.paths_full = true;
    }

    const uint32_t out_stamp = ++rt.stamp;
    const DiscretePulseMode pulse_mode = resolve_discrete_pulse_mode();
    bool frame_has_pulse = false;
    std::vector<float>& values = scope.scratch->values;
    std::vector<int32_t>& touched = scope.scratch->touched;
    std::vector<PendingPulse>& pending_pulses = scope.scratch->pulses;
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
                    per.push_back(bind_one(a, rt, *clip->data, bi, clip->data->bindings[bi]));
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
                        cached = bind_one_resolved(rt, root, b, nullptr);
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
            if (smp.has_interval) {
                collect_missed_pulses(d, smp.prev_nt, smp.cur_nt, 0.0f, clip->length, smp.loops, smp.fresh, pulse_mode,
                                      values.data(), pending_pulses);
            } else {
                pending_pulses.clear();
            }
            size_t pi = 0;
            for (size_t bi = 0; bi < d.bindings.size() && bi < cs->second.size(); bi++) {
                uint8_t bpulse = kPulseNone;
                if (pi < pending_pulses.size() && pending_pulses[pi].binding_index == bi)
                    bpulse = pending_pulses[pi++].pulse;
                const int32_t si = cs->second[bi];
                if (si < 0) continue;
                Slot& s = rt.slots[size_t(si)];
                if (s.kind == Kind::Root) continue;
                if (bpulse != kPulseNone && (!is_activation_kind(s.kind) || !pulse_replay_allowed(s))) bpulse = kPulseNone;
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
                    if (bpulse == kPulseOn) v[0] = 1.0f;
                    if (s.kind == Kind::Rotation) normalize_quat(v);
                }
                SlotBlend& sb = rt.slot_blends[size_t(si)];
                if (sb.layer_stamp != layer_stamp) touched.push_back(si);
                accumulate(s, sb, layer_stamp, v, nullptr, smp.weight, b.is_pptr, obj, 0, bpulse);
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
            const bool below = s.out_stamp == out_stamp;
            const uint8_t base_pulse = below ? sb.out_pulse : kPulseNone;
            if (below) {
                std::memcpy(base, sb.out, sizeof base);
                base_obj = sb.out_obj;
            } else {
                std::memcpy(base, s.def, sizeof base);
                base_obj = s.def_obj;
            }
            const float w = std::min(1.0f, sb.w);
            float res[4];
            int32_t res_obj = base_obj;
            uint8_t res_pulse = base_pulse;
            if (s.discrete) {
                std::memcpy(res, base, sizeof res);
                if (w >= 0.5f) {
                    std::memcpy(res, sb.acc, sizeof res);
                    res_obj = sb.obj;
                    res_pulse = sb.layer_pulse;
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
                res_pulse = (is_activation_kind(s.kind) && res[0] > 0.5f) ? (w >= 0.5f ? sb.layer_pulse : base_pulse)
                                                                          : kPulseNone;
            }
            std::memcpy(sb.out, res, sizeof res);
            sb.out_obj = res_obj;
            sb.out_pulse = res_pulse;
            if (res_pulse != kPulseNone) frame_has_pulse = true;
            s.out_stamp = out_stamp;
        }
    }

    // The scene: every property the tracks' clips bind, the default where no clip animates it now.
    std::vector<int32_t>& applied_scripts = scope.scratch->applied_scripts;
    applied_scripts.clear();
    for (size_t si = 0; si < rt.slots.size(); si++) {
        Slot& s = rt.slots[si];
        if (s.kind == Kind::Root) continue;
        const bool animated = s.out_stamp == out_stamp;
        SlotBlend& sb = rt.slot_blends[si];
        uint8_t slot_pulse = kPulseNone;
        if (frame_has_pulse && animated) {
            slot_pulse = sb.out_pulse;
            sb.out_pulse = kPulseNone;
        }
        Object* o = slot_target(s);
        if (!o) continue;
        float v[4];
        std::memcpy(v, animated ? sb.out : s.def, sizeof v);
        const int32_t obj = animated ? sb.out_obj : s.def_obj;
        const Kind kind = s.kind;
        const Property* prop = s.prop;
        const int32_t target = s.target;
        if (slot_pulse == kPulseOffRetrigger && v[0] > 0.5f) {
            bool pre_toggled = false;
            if (kind == Kind::Active) {
                auto* go = static_cast<GameObject*>(o);
                if (go->active_self()) {
                    player::set_active(go, false);
                    pre_toggled = true;
                }
            } else if (kind == Kind::BehaviourEnabled) {
                auto* b = static_cast<Behaviour*>(o);
                if (b->enabled) {
                    player::set_behaviour_enabled(b, false);
                    pre_toggled = true;
                }
            }
            if (pre_toggled) {
                if (!still_ours()) return;
                o = slot_target(rt.slots[si]);
                if (!o) continue;
            }
        }
        const bool changed = write_slot(rt.slots[si], o, v, obj);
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

// Active-Animator index maintained by GameObject/Component activity and Behaviour.enabled hooks
// (modeled on render/sprite.cpp's ActiveSpriteTable). Keeps update_mode() O(active) instead of
// scanning thousands of inactive pooled Animators every tick while preserving exact ascending
// creation-order evaluation, mid-pass activation semantics, and note_inactive() timing.
struct ActiveAnimatorTable {
    std::mutex mutex;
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
        // creation order on its matching update_mode pass (preserving write_defaults_on_disable timing).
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
        a->active_is_fixed = is_fixed;
        if (is_fixed) fixed_entries.fetch_add(1, std::memory_order_relaxed);
        entries.push_back(a);
        version.fetch_add(1, std::memory_order_release);
        insert_version.fetch_add(1, std::memory_order_release);
    }

    void sync(Animator* a) {
        if (!a) return;
        std::lock_guard<std::mutex> lock(mutex);
        sync_locked(a);
    }

    uint32_t fixed_count() const { return fixed_entries.load(std::memory_order_acquire); }

    uint64_t insert_version_relaxed() const { return insert_version.load(std::memory_order_acquire); }

    std::shared_ptr<const std::vector<Animator*>> snapshot(uint64_t& out_insert_version,
                                                           uint64_t* out_version = nullptr) {
        std::lock_guard<std::mutex> lock(mutex);
        const uint64_t v = version.load(std::memory_order_relaxed);
        if (sorted_version != v) {
            auto next = std::make_shared<std::vector<Animator*>>(entries);
            std::sort(next->begin(), next->end(),
                      [](const Animator* x, const Animator* y) { return x->creation < y->creation; });
            sorted_cache = std::move(next);
            sorted_version = v;
        }
        out_insert_version = insert_version.load(std::memory_order_relaxed);
        if (out_version) *out_version = sorted_version;
        return sorted_cache;
    }

    size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return entries.size();
    }
};

ActiveAnimatorTable g_active_animators;

void on_animator_game_object_activity_changed(GameObject* go) {
    if (!go) return;
    std::lock_guard<std::mutex> lock(g_active_animators.mutex);
    for (Component* c : go->components) {
        if (c && c->class_id == ClassID::Animator)
            g_active_animators.sync_locked(static_cast<Animator*>(c));
    }
}

void on_animator_component_changed(Component* c) {
    if (!c || c->class_id != ClassID::Animator) return;
    std::lock_guard<std::mutex> lock(g_active_animators.mutex);
    g_active_animators.sync_locked(static_cast<Animator*>(c));
}

void ensure_animator_hooks() {
    static const bool installed = []() {
        add_game_object_activity_hook(on_animator_game_object_activity_changed);
        add_component_attach_hook(on_animator_component_changed);
        std::lock_guard<std::mutex> lock(g_active_animators.mutex);
        for (Object* o : objects_of_class_raw(ClassID::Animator)) {
            if (o) g_active_animators.sync_locked(static_cast<Animator*>(o));
        }
        return true;
    }();
    (void)installed;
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

void update_mode(int which, float dt, float unscaled_dt, float time_scale) {
    static profile::Counter* const counter = profile::counter("anim: animators");
    profile::Scope timed(counter);
    ensure_animator_hooks();
    if (which == 1 && g_active_animators.fixed_count() == 0) return;
    const uint32_t start_creation = next_object_creation();
    // Main-thread snapshot cache: avoids mutex lock when ActiveAnimatorTable::version is unchanged.
    static std::shared_ptr<const std::vector<Animator*>> s_snap;
    static uint64_t s_snap_ver = ~uint64_t(0);
    static uint64_t s_snap_insert_ver = 0;
    const uint64_t cur_ver = g_active_animators.version.load(std::memory_order_acquire);
    if (s_snap_ver != cur_ver || !s_snap) {
        s_snap = g_active_animators.snapshot(s_snap_insert_ver, &s_snap_ver);
    }
    uint64_t snap_insert_ver = s_snap_insert_ver;
    std::shared_ptr<const std::vector<Animator*>> anims = s_snap;
    if (anims->empty()) return;
    static CullingCache s_culling;
    s_culling.valid = false;
    uint64_t flush_epoch = graveyard_flush_epoch();
    size_t idx = 0;
    uint32_t last_creation = 0;
    bool have_last = false;
    while (idx < anims->size()) {
        Animator* a = (*anims)[idx++];
        if (!a || a->creation >= start_creation) break;
        last_creation = a->creation;
        have_last = true;
        if (a->destroyed || a->destroying) continue;
        const bool fixed = a->update_mode == 1;
        if ((which == 1) != fixed) continue;
        if (!animator_runs(a)) {
            note_inactive(a);
            s_culling.valid = false;
            flush_epoch = graveyard_flush_epoch();
            g_active_animators.sync(a);
        } else {
            AnimatorRuntime* rt = runtime_fast(a, flush_epoch);
            if (rt) {
                rt->was_active = true;
                // A director holds it: Timeline's output replaces the controller, which keeps its state meanwhile.
                if (!a->timeline) {
                    bool ok = true;
                    bool rt_valid = true;
                    if (a->released_timeline) {
                        write_released_defaults(a);
                        s_culling.valid = false;
                        flush_epoch = graveyard_flush_epoch();
                        ok = !a->destroyed && !a->destroying && a->runtime != nullptr;
                        rt_valid = false;
                    }
                    if (ok) {
                        const bool unscaled = a->update_mode == 2;
                        if (evaluate(a, unscaled ? unscaled_dt : dt, time_scale, unscaled, &s_culling, rt_valid,
                                     flush_epoch)) {
                            s_culling.valid = false;
                            flush_epoch = graveyard_flush_epoch();
                        }
                    }
                }
            }
        }
        // Only insertions (mid-pass activation/attach of another Animator) require re-snapshotting
        // and advancing past last_creation so existing later-creation Animators activated mid-pass
        // still evaluate on this frame in strict creation order. Removals (including bulk
        // note_inactive evictions after SetActive(false) on a subtree) only shrink entries for the
        // next frame, avoiding O(N^2 log N) re-copy/re-sort passes.
        if (g_active_animators.insert_version_relaxed() != snap_insert_ver) {
            s_snap = g_active_animators.snapshot(s_snap_insert_ver, &s_snap_ver);
            snap_insert_ver = s_snap_insert_ver;
            anims = s_snap;
            if (have_last) {
                auto it = std::upper_bound(anims->begin(), anims->end(), last_creation,
                                           [](uint32_t c, const Animator* x) { return c < x->creation; });
                idx = size_t(it - anims->begin());
            } else {
                idx = 0;
            }
        }
    }
}

}  // namespace

// ---- public API ----------------------------------------------------------------------------------------------

void Animator_ensure_initialized(Animator* a) { runtime(a); }

void behaviour_enabled_changed(Behaviour* b) {
    if (!b || b->class_id != ClassID::Animator) return;
    ensure_animator_hooks();
    g_active_animators.sync(static_cast<Animator*>(b));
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
    update_mode(0, delta_time, unscaled_delta_time, time_scale);
    apply_timelines();
}

void update_fixed(float fixed_delta_time, float time_scale) { update_mode(1, fixed_delta_time, fixed_delta_time, time_scale); }

void update_one(Animator* a, float delta_time) {
    if (!a || !a->game_object || !player::active_in_hierarchy(a->game_object)) return;
    if (a->timeline) return;  // a director holds it (see update_mode)
    if (AnimatorRuntime* rt = runtime(a)) {
        rt->was_active = true;
        ensure_animator_hooks();
        g_active_animators.sync(a);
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
    m->cur = make_playing(s, nt);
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
        m->cur = make_playing(s, nt);
        m->in_transition = false;
        m->next = Playing{};
        return;
    }
    if (m->in_transition) {
        // Unity freezes the interrupted blend; the destination so far becomes the source here.
        if (m->progress >= 0.5f) m->cur = m->next;
    }
    m->next = make_playing(s, nt);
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
    if (a->runtime && !a->runtime->pending_pulse_off.empty()) {
        const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
        if (!finish_pulse_offs(a, hold.get())) return;
    }
    drop_runtime(a->runtime);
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
        Slot& s = rt->slots[i];
        if (s.kind == Kind::Root) continue;
        s.wrote_is_def = false;
        if (Object* o = slot_target(s)) {
            if (write_slot(s, o, s.def, s.def_obj) && slot_may_run_scripts(s.kind, s.prop) &&
                (find_object(id) != a || a->runtime.get() != rt))
                return;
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

void rebind(Animator* a) {
    if (!a) return;
    a->bind_cache.reset();
    const int32_t id = a->instance_id;
    if (a->runtime && !a->runtime->pending_pulse_off.empty()) {
        const std::shared_ptr<AnimatorRuntime> hold = a->runtime;
        if (!finish_pulse_offs(a, hold.get())) return;
    }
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
        rt->controller_id = c->instance_id;
        rt->cached_controller = nullptr;
        rt->cached_data_owner = nullptr;
        rt->cached_controller_epoch = 0;
        rt->clip_cache.clear();
        rt->last_clip_id = 0;
        rt->last_compiled_map = nullptr;
        rt->last_direct_slots = nullptr;
        invalidate_single_cache(*rt);
        return;
    }
    a->bind_cache.reset();
    const int32_t id = a->instance_id;
    if (!finish_pulse_offs(a, rt)) return;
    write_defaults(a);
    if (find_object(id) != a) return;
    hold.reset();
    a->controller = c;
    drop_runtime(a->runtime);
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
    out->speed_multiplier = state_speed_multiplier(*rt, *st);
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
    const BlendTree* tree = st->tree(rt->data->layers[size_t(layer)].motion_set);
    if (!tree || tree->nodes.empty()) return;
    if (tree->nodes[0].children.empty()) {
        if (AnimationClip* c = a->controller->resolve_clip(tree->nodes[0].clip_index)) out.push_back({c, sw});
        return;
    }
    std::vector<Leaf> leaves;
    collect_leaves(*rt, *tree, 0, 1.0f, 0, leaves);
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

void for_each_saved_asset_id(const Animator* a, void (*visit)(int32_t, void*), void* ctx) {
    if (!a || !visit) return;
    auto visit_rt = [&](const AnimatorRuntime& rt) {
        if (rt.controller_id != 0) visit(rt.controller_id, ctx);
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
    if (a->released_timeline) visit_tl(*a->released_timeline);
}

void register_float_property(int32_t class_id, const char* attribute, FloatGetter get, FloatSetter set, bool pure) {
    properties()[prop_key(class_id, crc32(attribute, std::strlen(attribute)))] = {get, set, 0, false, pure};
    g_registered_props_version.fetch_add(1, std::memory_order_release);
}

void register_float_field(int32_t class_id, const char* attribute, uint32_t byte_offset) {
    properties()[prop_key(class_id, crc32(attribute, std::strlen(attribute)))] = {nullptr, nullptr, byte_offset, true,
                                                                                  true};
    g_registered_props_version.fetch_add(1, std::memory_order_release);
}

void set_discrete_pulse_mode(DiscretePulseMode mode) {
    g_discrete_pulse_mode.store(uint8_t(mode) + 1, std::memory_order_release);
}

DiscretePulseMode discrete_pulse_mode() { return resolve_discrete_pulse_mode(); }

void set_event_observer_for_test(EventObserver observer) { g_event_observer = observer; }

}  // namespace radical::anim

void radical::Animator::ensure_initialized() { anim::Animator_ensure_initialized(this); }

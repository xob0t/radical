// The Animator's runtime state and the helpers its translation units share (animator.cpp: the runtime's lifetime,
// evaluation, events, the update and the public API; animator_state_machine.cpp: parameters, motions and the state
// machines; animator_binding.cpp: binding to the scene; animator_timeline.cpp: Timeline's AnimationTracks). Private
// to runtime/animation: everything else goes through animation/animation.h.
#pragma once

#include <cassert>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "core/math.h"
#include "core/object.h"
#include "core/profile.h"
#include "player/active.h"
#include "player/player.h"
#include "scripting/il2cpp_api.h"

namespace radical { class Avatar; }

namespace radical::render {
class Mesh;
class Sprite;
}

namespace radical::anim {

// ---- the runtime an Animator holds ----------------------------------------------------------------------------

struct Playing {
    int32_t state = -1;
    float time = 0;     // state normalized time, unwrapped (advances by |authored speed| * speedMultiplier / len)
    float prev = 0;     // time before this frame's step
    bool fresh = true;  // entered since the last evaluation: events and exit times at `prev` itself fire too
    // Entered by a script (Play, CrossFade) since the last step: that step samples the entry time and leaves time
    // where it is, and the state advances from the step after. Unity applies Play() and CrossFade() at the
    // Animator's next update without moving the entered state (measured on Rubinite: a Play()-entered state reads
    // t = 0 on its entry frame and k * dt after; a CrossFadeInFixedTime destination reads t = 0 while the blend
    // already reads dt / duration). Not set for the other ways in, which Unity advances on their first update
    // and Radical already matches: a default state entered when the Animator starts (reads dt), a controller
    // transition's destination (its offset plus the part of the step after the exit time).
    bool hold_entry = false;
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
    // Cached state/param_version where no non-time transition fired while !in_transition.
    int32_t no_trans_state = -1;
    uint64_t no_trans_param_ver = 0;
    // States this step left (a transition completed or was interrupted): their last step's events still fire.
    std::vector<Playing> dropped;

    void copy_from(const MachineRuntime& o) {
        cur = o.cur;
        next = o.next;
        in_transition = o.in_transition;
        progress = o.progress;
        elapsed = o.elapsed;
        duration = o.duration;
        fixed = o.fixed;
        interruption = o.interruption;
        ordered = o.ordered;
        source_index = o.source_index;
        any_state = o.any_state;
        full_path = o.full_path;
        name = o.name;
        user_name = o.user_name;
        started = o.started;
        entry_pending = o.entry_pending;
        no_trans_state = o.no_trans_state;
        no_trans_param_ver = o.no_trans_param_ver;
        dropped.assign(o.dropped.begin(), o.dropped.end());
    }
};

enum class Kind : uint8_t {
    Position,
    Rotation,  // quaternion and Euler curves both land here
    Scale,
    Active,
    BehaviourEnabled,
    RendererEnabled,
    Human,
    AnimatorFloat,  // clip-driven float parameter at `index`
    FloatField,  // direct float member at byte offset `offset` from Object*
    Registered,
    Material,
    Sprite,
    MaterialRef,
    ManagedValue,
    ManagedObject,
    Root,  // the root position curve, when it is root motion
};
static_assert(uint8_t(Kind::Position) == 0 && uint8_t(Kind::Rotation) == 1 && uint8_t(Kind::Scale) == 2,
              "Transform TRS kinds must be 0, 1, 2 for TransformClaimTable indexing");

enum class VType : uint8_t { F32, F64, I32, U32, I16, U16, I8, U8, Bool };

struct Property {
    FloatGetter get = nullptr;
    FloatSetter set = nullptr;
    uint32_t field_offset = 0;
    bool is_field = false;
    bool pure = false;  // true for built-in C++ field accessors that never run scripts or retire objects
    uint8_t write_domain = kAnimWriteDomainNone;
};

// Hot per-slot data read by evaluate()'s steady-state write loop (fits in ~2 cache lines on Vita).
// Cold blending / hold / wrote state lives in a parallel SlotBlend array so unanimated WriteDefaults
// slots never touch cold memory once settled.
struct Slot {
    Kind kind = Kind::Position;
    uint8_t width = 1;
    bool human_rotation() const { return kind == Kind::Human && width == 4; }
    bool rotation() const { return kind == Kind::Rotation || human_rotation(); }
    bool discrete = false;
    bool wrote_is_def = false;
    int8_t comp = -1;  // Material: 0..3, -1 a float
    VType vtype = VType::F32;
    uint8_t write_domain = kAnimWriteDomainNone;
    bool wrote_valid = false;
    int32_t target = 0;
    uint32_t out_stamp = 0;
    Object* target_ptr = nullptr;         // cached main-thread target validated against target_flush_epoch
    uint64_t target_flush_epoch = 0;
    const Property* prop = nullptr;       // Registered
    Il2CppClass* field_class = nullptr;   // ManagedObject: the field's declared class
    int32_t prop_id = -1;                 // Material
    int32_t st_base_prop_id = -1;         // Material: base texture prop_id for implicit _<Tex>_ST fallback
    uint32_t offset = 0;                  // FloatField / ManagedValue / ManagedObject
    uint32_t index = 0;                   // MaterialRef slot, or Material source instance ID
    uint32_t key_attr = 0;                // SlotKey attribute (for lazy slot_keys rebuild on bind-cache hit)
    uint16_t material_index = 0;          // Material: matched material slot on Renderer
    uint8_t key_custom_type = 0;          // SlotKey custom_type
    bool culled_offscreen = false;        // CullUpdateTransforms: skipped when all renderers are off-screen
    bool last_write_was_def = false;
    bool retired = false;                 // Timeline slot retired mid-apply_layered_pose; compacted on exit
    float def[4] = {0, 0, 0, 0};
    int32_t def_obj = 0;
};

struct SlotBlend {
    // Hot per-layer accumulation and final composed pose packed into the first cache line.
    uint32_t layer_stamp = 0;
    float w = 0;
    float w_state[2] = {0, 0};  // the part of w from the layer's current (0) and next (1) state
    float acc[4] = {0, 0, 0, 0};
    float out[4] = {0, 0, 0, 0};
    // Last value written/verified by this Animator for unchanged-write skipping (hot alongside out[] in commit_pose).
    float last_v[4] = {0, 0, 0, 0};
    int32_t out_obj = 0;
    int32_t last_obj = 0;
    // Cold additive / hold / write-skip / object-reference fields.
    float ref_acc[4] = {0, 0, 0, 0};  // additive layers: the clips' reference poses (their first frames), weighted
    // What the scene holds under this Animator's layers where its base layer leaves a property alone (a state
    // without write defaults): captured from the scene only when something else changed it since this Animator's
    // last write (`wrote`), so upper layers never compose over their own previous result.
    float hold[4] = {0, 0, 0, 0};
    int32_t hold_obj = 0;
    bool hold_valid = false;
    bool additive_euler = false;  // Euler contribution to this layer's rotation delta
    float wrote[4] = {0, 0, 0, 0};
    int32_t wrote_obj = 0;
    bool has_wrote = false;
    int32_t obj = 0;
    Object* obj_ptr = nullptr;
    float obj_w = -1;
    Object* out_obj_ptr = nullptr;
    uint64_t out_obj_flush_epoch = 0;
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
    uint32_t clip_index = 0xffffffffu;
};

struct Leaf {
    uint32_t clip_index;
    float weight;
    float cycle_offset;
    float duration_scale;  // signed reciprocal playback rate

    float sample_time(float normalized) const { return duration_scale < 0 ? 1.0f - normalized : normalized; }
};

struct LayerWeights {
    // The weights of the layer's current (0) and next (1) states, and whether each writes defaults.
    float state_weight[2] = {1, 0};
    bool state_wd[2] = {true, true};
    // The part of the layer's weight whose state writes defaults: what properties no state of the layer animates
    // get of their default.
    float wd_weight = 1;
};

struct LayerMotions : LayerWeights {
    std::vector<Contribution> list;
};

struct PendingEvent {
    int32_t go_id;
    std::shared_ptr<const ClipData> data;
    size_t index;
    int32_t clip_id;
    std::string legacy_state_name;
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
        uint64_t override_version = 0;
    };
    struct ClipSig {
        AnimationClip* base_raw_clip = nullptr;  // pre-override slot in owner->clips
        AnimationClip* raw_clip = nullptr;       // resolved clip pointer (post-override)
        bool live = false;
        int32_t instance_id = 0;
        const ClipData* data = nullptr;
        uint64_t data_version = 0;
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
    uint64_t anim_asset_epoch = 0;
    uint64_t clip_mutation_epoch = 0;
    std::vector<OverrideChainSig> chain_sigs;
    std::vector<ClipSig> clip_sigs;
    std::vector<AnimationClip*> resolved_clips;              // indexed by clip_index (live clip or null)
    std::vector<std::vector<int32_t>> clip_index_to_unique;  // indexed by clip_index -> unique indices
    std::vector<UniqueBinding> unique;
    std::vector<uint8_t> curve_parameters;  // indexed like ControllerData::parameters, empty if none
    bool controls(size_t i) const { return i < curve_parameters.size() && curve_parameters[i]; }
    std::vector<uint32_t> unique_paths;  // sorted ascending, non-zero path hashes
    uint64_t path_bloom0 = 0;
    uint64_t path_bloom1 = 0;
    std::vector<std::pair<size_t, size_t>> unresolved_scripts;         // (clip_index, binding_index) that returned null
    std::unordered_map<int32_t, std::vector<int32_t>> clip_to_unique;  // clip instance_id -> index into unique
};

// Lightweight Tier-1 parameter-curve plan shared by all Animators using a RuntimeAnimatorController
// (including arbitrary-depth AnimatorOverrideController chains). Built purely from AnimationClip's
// Tier-1 param_curve_hashes (or already-resident ClipData::bindings for synthetic/runtime clips)
// without ever triggering Tier-2a AnimationClip::ensure_bindings() on unplayed clips.
struct ParameterCurvePlan {
    struct OverrideChainSig {
        const RuntimeAnimatorController* ctrl = nullptr;
        uint64_t override_version = 0;
    };
    struct ClipSig {
        AnimationClip* base_raw_clip = nullptr;  // pre-override slot in owner->clips
        AnimationClip* raw_clip = nullptr;       // resolved clip pointer (post-override)
        bool live = false;
        int32_t instance_id = 0;
        const ClipData* data = nullptr;          // tracked when !hashes_loaded && data != nullptr
        uint64_t data_version = 0;
        size_t binding_count = 0;                // tracked when !hashes_loaded && data != nullptr
        bool hashes_loaded = false;
    };

    const ControllerData* data = nullptr;
    const RuntimeAnimatorController* owner = nullptr;
    bool is_override = false;
    uint64_t clip_gen = 0;
    uint64_t anim_asset_epoch = 0;
    uint64_t clip_mutation_epoch = 0;
    std::vector<OverrideChainSig> chain_sigs;
    std::vector<ClipSig> clip_sigs;
    std::vector<uint8_t> curve_parameters;  // indexed like ControllerData::parameters, empty if none
    bool controls(size_t i) const { return i < curve_parameters.size() && curve_parameters[i]; }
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
        int32_t st_base_prop_id = -1;
        uint32_t offset = 0;
        uint32_t index = 0;
        uint32_t key_attr = 0;
        uint16_t material_index = 0;
        uint8_t key_custom_type = 0;
        uint8_t write_domain = kAnimWriteDomainNone;
        bool culled_offscreen = false;
    };
    int32_t avatar_id = 0;
    uint32_t avatar_creation = 0;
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
    uint16_t skippable_domain_mask = 0;
    bool has_script_non_skippable = false;
    bool has_callback_capable_slot = false;
    bool has_unculled_slots = false;
    bool has_root_slots = false;
    bool has_root_translation = false;

    std::vector<SlotTemplate> slots;
    std::vector<int32_t> non_skippable_slots;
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
    uint64_t param_version = 1;
    std::vector<int32_t> fired_triggers;  // consumed once every layer has been stepped

    // Per-layer cached state_length() and BlendTree leaves for current (slot[0]) and next (slot[1]) states.
    struct StateLengthCacheEntry {
        struct CachedParam {
            int32_t index = -1;
            float value = 0.0f;
        };
        int32_t state = -1;
        const RuntimeAnimatorController* controller = nullptr;
        const RuntimeAnimatorController* base_controller = nullptr;
        const AnimationClip* single_base_raw_clip = nullptr;
        uint32_t single_clip_index = 0xffffffffu;
        std::vector<std::pair<uint32_t, const AnimationClip*>> bt_raw_clips;
        std::vector<CachedParam> bt_params;
        std::vector<Leaf> bt_leaves;
        uint64_t override_version = 0;
        uint64_t asset_epoch = 0;
        uint64_t param_version = 0;
        float length = 1.0f;
        bool clip_loop = false;
        bool is_blend_tree = false;
        bool bt_leaves_valid = false;
    };
    struct LayerLengthCache {
        StateLengthCacheEntry slot[2];
    };
    std::vector<LayerLengthCache> layer_len_cache;
    // Per-Animator streamed-curve segment cursors & active interval caches indexed by controller clip_index,
    // avoiding shared ClipData::seg_cursor thrashing when multiple Animators play the same clip at different phases.
    std::vector<ClipData::StreamedCursor> clip_cursors;

    bool bound = false;
    bool paths_full = false;
    bool slot_keys_built = false;
    bool evaluating = false;  // evaluate() is running: scripts it calls can't start another on the same runtime
    bool pending_timeline_release = false;  // release_timeline() ran during evaluate(): run resume_binding on exit
    bool root_motion = false;  // the root position curve moves the Animator instead of being written
    bool has_on_animator_move = false;
    bool was_active = false;
    // Set only when prebind_runnable_animators() bound an unbound runtime at the start of its
    // evaluation pass ahead of evaluate(); cleared on evaluate().
    bool prebound_only = false;
    // Pre-Timeline scene defaults snapshotted for exact slots a manual/cross-mode Timeline overwrote
    // while this Animator was unbound or sleeping; applied and cleared on next bind()/resume_binding()
    // without mutating `bound`, `slots`, or `revalidate` ahead of evaluation.
    std::vector<Slot> prebound_defs;
    // Kept with keepAnimatorStateOnDisable through a stretch of not running: the next step checks the binding still
    // fits the hierarchy (bound_root_*) before using it, and binds again when it doesn't.
    bool revalidate = false;
    bool bound_apply_root_motion = false;
    int32_t bound_avatar_id = 0;
    uint32_t bound_avatar_creation = 0;
    int32_t bound_root_id = 0;
    uint32_t bound_root_version = 0;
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
    // Compact per-clip resolved binding list eliminating double-indirection and Slot/Binding reads
    // inside evaluate()'s hot non-additive accumulation and direct-write loops.
    struct FastBind {
        static constexpr uint8_t kRotQuat = 0;
        static constexpr uint8_t kRotQuatUnitConst = 1;
        static constexpr uint8_t kPosOrScale = 2;
        static constexpr uint8_t kFloat1 = 3;
        static constexpr uint8_t kRotEuler = 4;
        static constexpr uint8_t kFallback = 5;
        int32_t slot_idx;   // >= 0 direct index into slots / slot_blends
        uint32_t src_off;   // offset into vals (if !is_const) or const_data (if is_const)
        uint16_t bind_idx;  // index in ClipData::bindings (for loop_deltas / fallback)
        uint8_t mode;
        uint8_t flags;
        static constexpr uint8_t kFlagConst = 1u << 0;
        static constexpr uint8_t kFlagHasLoopDelta = 1u << 4;
        static uint8_t pack(bool constant, uint8_t order, bool has_loop_delta = false) {
            return uint8_t((constant ? kFlagConst : 0u) |
                           (((order < 6 ? order : 4) & 0x7u) << 1) |
                           (has_loop_delta ? kFlagHasLoopDelta : 0u));
        }
        bool is_const() const { return (flags & kFlagConst) != 0; }
        uint8_t euler_order() const { return (flags >> 1) & 0x7u; }
        bool has_loop_delta() const { return (flags & kFlagHasLoopDelta) != 0; }
    };
    static_assert(sizeof(FastBind) == 12);
    struct FastConstBind {
        int32_t slot_idx;
        float single_val[4];
        float layer_val[4];
    };
    // Pre-evaluated constant bindings for multi-clip layer accumulation (single-normalized,
    // exact match to PoseSampler::layer() non-additive accumulation). Split by slot kind so
    // BlendTree/transition accumulation runs branchless loops without mode/const/loop-delta checks.
    struct FastConstAccumBind {
        int32_t slot_idx;
        float val[4];
    };
    struct FastConstFloatBind {
        int32_t slot_idx;
        float val;
    };
    struct FastClipMap {
        const ClipData* data = nullptr;
        const std::vector<int32_t>* map_ptr = nullptr;
        uint64_t data_version = 0;
        size_t loop_deltas_size = 0;
        bool has_root = false;
        bool has_dynamic = false;
        bool has_any_loop_delta = false;
        bool all_unique_slots = true;
        std::vector<uint32_t> root_first_curves;
        std::vector<FastBind> binds;
        std::vector<FastConstBind> const_binds;
        std::vector<FastConstAccumBind> const_rot_binds;
        std::vector<FastConstAccumBind> const_vec3_binds;
        std::vector<FastConstFloatBind> const_f1_binds;
        std::vector<FastBind> dyn_binds;
    };
    std::unordered_map<int32_t, FastClipMap> fast_clip_maps;
    int32_t last_fast_clip_id = 0;
    const FastClipMap* last_fast_clip = nullptr;
    // Cached live controller & clip pointers validated against anim_asset_retire_epoch() (main thread only).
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
    struct RendererBoundCache {
        struct SpriteMeta {
            uint32_t creation = 0;
            uint32_t bounds_ver = 0;
        };
        Object* obj = nullptr;
        const Transform* tf = nullptr;
        union {
            const render::Mesh* mesh = nullptr;
            const render::Sprite* sprite;
        };
        uint64_t cull_retire_epoch = 0;
        uint64_t tgen = 0;
        uint64_t ui_tgen = 0;
        uint64_t tf_chain_hash = 0;
        union {
            uint64_t mesh_cull_epoch = 0;
            uint64_t sprite_bounds_epoch;
        };
        uint64_t mf_class_gen = 0;
        union {
            uint64_t mesh_rev = 0;
            SpriteMeta sprite_meta;
        };
        uint32_t tf_creation = 0;
        uint32_t quiet_tgen = 0;
        int32_t aux_id = 0;  // batch_root_id (MeshRenderer), root_bone_id (SkinnedMeshRenderer), draw_mode (SpriteRenderer)
        uint16_t first_submesh = 0;
        uint16_t batch_count = 0;
        uint8_t flip_bits = 0;
        bool has_custom_bounds = false;
        bool mesh_is_dynamic = false;
        bool valid = false;
        Vector3 lc{0, 0, 0};  // custom local bounds center (SkinnedMeshRenderer); lc.x/y = cached_size (SpriteRenderer)
        Vector3 le{0, 0, 0};
        Vector3 c{0, 0, 0};
        Vector3 e{0, 0, 0};
    };
    std::vector<int32_t> renderers;                                // culling (captured at bind time)
    std::vector<Object*> renderer_ptrs;                            // cached renderer pointers (cull_retire_epoch + id_epoch)
    std::vector<RendererBoundCache> renderer_bounds;               // cached world bounds per renderer for animator_visible()
    uint64_t renderer_ptrs_epoch = 0;
    uint64_t renderer_ptrs_id_epoch = 0;
    uint32_t last_visible_renderer = 0;
    uint32_t stamp = 0;
    uint64_t state_version = 0;  // bumped on non-parameter state mutations (Play, CrossFade, layer weights, serial eval)

    // Single-layer (or layer-0-only active), single-clip same-(clip, t) evaluation cache (skips sample + binding loop when unchanged).
    static constexpr uint8_t kSinglePptrNone = 0;
    static constexpr uint8_t kSinglePptrSprite = 1;
    static constexpr uint8_t kSinglePptrAny = 2;
    const AnimationClip* last_single_clip = nullptr;
    const ClipData* last_single_data = nullptr;
    uint64_t last_single_data_version = 0;
    float last_single_t = -1e30f;
    float last_single_wd = -1.0f;
    uint32_t last_single_out_stamp = 0;
    uint64_t last_single_pptr_epoch = 0;
    uint8_t last_single_pptr_kind = kSinglePptrNone;
    bool last_single_time_invariant = false;

    // Inline zero-overhead multi-layer unchanged-pose snapshot (hits on dt==0 / stationary poses without
    // pre-gathering layers or allocating a global hash map on moving frames).
    struct MultiPoseSnap {
        struct MachineSnap {
            int32_t cur_state = -1;
            int32_t next_state = -1;
            float cur_time = 0.0f;
            float next_time = 0.0f;
            float progress = 0.0f;
            bool in_transition = false;
        };
        bool valid = false;
        uint32_t out_stamp = 0;
        uint32_t end_stamp = 0;
        float base_wd = 1.0f;
        uint8_t pptr_kind = kSinglePptrNone;
        uint64_t pptr_epoch = 0;
        uint64_t param_version = 0;
        uint64_t asset_epoch = 0;
        uint64_t override_version = 0;
        const RuntimeAnimatorController* controller = nullptr;
        const RuntimeAnimatorController* base_controller = nullptr;
        const CompiledControllerBindings* plan = nullptr;
        std::vector<MachineSnap> machines;
        std::vector<float> layer_weights;
    } multi_pose;

    // Armed only after a settled zero step commits. Scene writes are covered by
    // written_epochs below and, for mapped joints, HumanRig::write_epoch.
    struct PausedPose {
        uint64_t params = 0, assets = 0, mutation = 0, ids = 0, objects = 0;
        uint64_t overrides = 0, classes = 0, avatar_sig = 0;
        bool valid = false;
    } paused;

    // Unchanged-write skip state (RADICAL_ANIM_SKIP_UNCHANGED).
    uint16_t skippable_domain_mask = 0;
    bool has_script_non_skippable = false;
    bool has_callback_capable_slot = false;
    bool has_unculled_slots = false;
    bool has_root_slots = false;
    bool has_root_translation = false;
    bool written_valid = false;
    bool slots_out_synced = true;
    std::vector<int32_t> non_skippable_slots;
    uint64_t written_epochs[kAnimWriteDomainCount] = {};
    uint64_t written_retire_epoch = 0;
    uint32_t written_out_stamp = 0;
    float written_base_wd = -1.0f;

    Quaternion delta_rotation{0, 0, 0, 1};
    Vector3 delta_position{0, 0, 0};
    Vector3 velocity{0, 0, 0};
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
    std::vector<int32_t> receivers;
    std::vector<Slot> previous_slots;
};

constexpr size_t kMaxPooledEvalScratch = 4;

std::vector<std::unique_ptr<EvalScratch>>& eval_scratch_pool();


// What a PlayableDirector's AnimationTracks drive on an Animator: the bindings of their clips (an AnimatorRuntime
// without a controller) and the pose the director set for this frame.
struct TimelineRuntime {
    AnimatorRuntime rt;
    int32_t director_id = 0;
    std::vector<std::vector<TimelineSample>> layers;
    std::unordered_map<int32_t, uint64_t> legacy_clip_versions;
    bool pending = false;
    bool pending_prune = false;
    uint64_t prune_epoch = 0;
    TimelinePruneSpec pending_prune_spec;
};

// ---- shared by the Animator's translation units ----------------------------------------------------------------

void apply_layered_pose(Component* owner, const std::shared_ptr<TimelineRuntime>& pose, int prebind_which = -2);

// animator.cpp
void collect_events(const Component* a, const Contribution& c, std::vector<PendingEvent>& out);
void dispatch_events(const std::vector<PendingEvent>& events, int32_t legacy_id = 0);
void add_relative_rotation(float* out, const float* base, const float* value, const float* ref, float weight,
                           bool spherical = false);
Quaternion euler_to_quat(uint8_t order, float x, float y, float z);
void accumulate(const Slot& s, SlotBlend& sb, uint32_t stamp, const float* v, const float* ref, float w,
                bool discrete_obj, int32_t obj, uint8_t state, Object* obj_ptr = nullptr);
void normalize_quat(float* q);
void prebind_runnable_animators(int which = -1);
void prebind_for_timeline_writes(int which, const Transform* scope_root, const std::vector<const Slot*>& written_slots);
bool allow_controller_transform_write(Transform* target, Kind kind, uint16_t writer_depth, bool is_root);
void record_timeline_transform_write(Transform* target, Kind kind, uint16_t writer_depth);
bool slot_matches_timeline_write(const Slot& cs, const Slot& ts);
void refresh_binding_defaults(AnimatorRuntime& rt);
void resume_binding(AnimatorRuntime& rt);

// animator_binding.cpp
Avatar* live_avatar(const Animator* a);
void collect_animator_paths(const Avatar* avatar, Transform* root, std::unordered_map<uint32_t, int32_t>& out);
void collect_paths_full(Transform* t, uint32_t prefix_crc, bool prefix_nonempty,
                        std::unordered_map<uint32_t, int32_t>& out, int depth);
void materialize_path_snapshot(AnimatorRuntime& rt);
const MethodInfo* cached_on_animator_move(Il2CppClass* k);
const MethodInfo* cached_on_animator_ik(Il2CppClass* k);
const MethodInfo* cached_on_did_apply(Il2CppClass* k);
bool go_has_on_animator_move(GameObject* go);
void read_slot(const Slot& s, Object* o, float v[4], int32_t* obj);
bool write_slot(const Slot& s, Object* o, const float* v, int32_t obj, Il2CppObject* pre_wrapper = nullptr,
                bool from_animator = false, Object* pre_obj = nullptr, bool animated = false);
void register_bound_target(uint32_t owner_anim_creation, Object* target, AnimWriteDomain domain);
int32_t bind_one_resolved(AnimatorRuntime& rt, Transform* t, const Binding& b, Il2CppClass* script_class,
                          uint32_t owner_anim_creation, Transform* root = nullptr);
int32_t bind_one(Component* a, AnimatorRuntime& rt, const ClipData& clip, size_t binding_index, const Binding& b,
                 uint32_t owner_anim_creation);
int32_t find_bound_slot(Component* a, const AnimatorRuntime& rt, const ClipData& clip, size_t binding_index,
                        const Binding& b, uint32_t owner_anim_creation);
std::shared_ptr<const CompiledControllerBindings> compiled_controller_bindings(const RuntimeAnimatorController* ctrl);
std::shared_ptr<const ParameterCurvePlan> parameter_curve_plan(const RuntimeAnimatorController* ctrl);
uint64_t clip_data_mutation_epoch() noexcept;
uint64_t bump_clip_data_mutation_epoch() noexcept;
void bind(Animator* a, AnimatorRuntime& rt);
void rebind_kept(Animator* a, AnimatorRuntime& rt, std::vector<Slot>& previous);

// animator_state_machine.cpp
const StateMachine* machine_of(const AnimatorRuntime& rt, int32_t layer);
MachineRuntime* machine_rt(AnimatorRuntime& rt, int32_t layer);
void collect_leaves(const AnimatorRuntime& rt, const BlendTree& tree, uint32_t node, float weight, int depth,
                    std::vector<Leaf>& out);
AnimationClip* resolve_clip_fast(const RuntimeAnimatorController* ctrl, AnimatorRuntime* rt, uint32_t clip_index,
                                 uint64_t asset_epoch = 0);
float state_length(const Animator* a, const AnimatorRuntime& rt, const State& st, uint32_t motion_set,
                   bool* loop = nullptr, uint64_t asset_epoch = 0, std::vector<Leaf>* leaves_scratch = nullptr,
                   AnimatorRuntime* rt_mut = nullptr);
float state_length_cached(const Animator* a, AnimatorRuntime& rt, int32_t layer, int slot_idx, int32_t state_idx,
                          const State& st, uint32_t motion_set, bool* loop = nullptr, uint64_t asset_epoch = 0,
                          std::vector<Leaf>* leaves_scratch = nullptr);
const std::vector<Leaf>* cached_blend_leaves(AnimatorRuntime& rt, int32_t layer, int slot_idx, int32_t state_idx,
                                             const RuntimeAnimatorController* ctrl);
// The owner is absent for preview lookups. A managed callback can invalidate the runtime.
bool machine_enter(Animator* a, AnimatorRuntime& rt, int32_t layer, uint32_t path, bool& ran_scripts);
int32_t entry_state(AnimatorRuntime& rt, uint32_t machine, bool consume, Animator* owner = nullptr,
                    bool* ran_scripts = nullptr, bool* speculative_abort = nullptr);
void step_machine(Animator* a, AnimatorRuntime& rt, int32_t layer, float dt, bool& ran_scripts, uint64_t asset_epoch = 0,
                  std::vector<Leaf>* leaves_scratch = nullptr, bool* speculative_abort = nullptr);

// animator_timeline.cpp
void apply_timelines();

// Reserve ordered versions once per uninterrupted pose write. An observer or a
// script can edit transforms itself, so discard unused versions at every barrier.
class TransformWriteBatch {
    uint64_t next_ = 0;
    size_t remaining_ = 0;
    const size_t capacity_;
public:
    explicit TransformWriteBatch(size_t capacity) : capacity_(capacity ? capacity : 1) {}
    void barrier() { remaining_ = 0; }
    void mark(Transform* t) {
        if (!remaining_) {
            next_ = reserve_transform_versions(capacity_);
            remaining_ = capacity_;
        }
        --remaining_;
        t->mark_transform_changed_impl(t->anim_shared, next_++);
    }
};

inline uint16_t transform_depth(const Transform* t) noexcept {
    uint16_t d = 0;
    for (const Transform* p = t ? t->parent : nullptr; p && d < 0xfffeu; p = p->parent) ++d;
    return d;
}

// ---- parameters and states (animator_state_machine.cpp has the rest) ----

inline Playing make_playing(int32_t state, float nt) { return {state, nt, nt, true, false}; }
inline Playing make_script_entry(int32_t state, float nt) { return {state, nt, nt, true, true}; }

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

inline bool param_bool(const AnimatorRuntime& rt, uint32_t hash, bool* found = nullptr) {
    const int32_t i = rt.data->parameter_index(hash);
    if (found) *found = i >= 0;
    return param_bool_at(rt, i);
}

inline float param_float(const AnimatorRuntime& rt, uint32_t hash) {
    return param_float_at(rt, rt.data->parameter_index(hash));
}

inline void flush_triggers(AnimatorRuntime& rt) {
    if (rt.fired_triggers.empty()) return;
    for (int32_t i : rt.fired_triggers) rt.bval[size_t(i)] = 0;
    rt.fired_triggers.clear();
    rt.param_version++;
}

inline const State* state_at(const StateMachine& sm, int32_t i) {
    return i >= 0 && size_t(i) < sm.states.size() ? &sm.states[size_t(i)] : nullptr;
}

inline float state_speed_multiplier(const AnimatorRuntime& rt, const State& st) {
    if (st.speed_param != 0xffffffffu && st.speed_param != 0) {
        const int32_t idx = resolve_param_index(*rt.data, st.speed_param, st.speed_param_index);
        if (idx >= 0) return param_float_at(rt, idx);
    }
    return 1.0f;
}

inline float state_cycle_offset(const AnimatorRuntime& rt, const State& st) {
    if (st.cycle_offset_param != 0xffffffffu && st.cycle_offset_param != 0) {
        const int32_t idx = resolve_param_index(*rt.data, st.cycle_offset_param, st.cycle_offset_param_index);
        if (idx >= 0) return param_float_at(rt, idx);
    }
    return st.cycle_offset;
}

// Direction a state maps its normalized time into clip space: a state authored with negative speed plays its clip
// backwards from cycleOffset while its own normalizedTime advances positively (signed by speedMultiplier).
inline float state_clip_dir(const State& st) { return st.speed < 0.0f ? -1.0f : 1.0f; }

inline bool controller_live(const Animator* a) {
    return a->controller && object_from_ptr(reinterpret_cast<intptr_t>(a->controller));
}

inline void invalidate_single_cache(AnimatorRuntime& rt) {
    rt.last_single_clip = nullptr;
    rt.last_single_pptr_kind = AnimatorRuntime::kSinglePptrNone;
    rt.last_single_time_invariant = false;
    rt.multi_pose.valid = false;
}

inline Object* slot_target(const Slot& s) {
    Object* o = s.target ? find_object(s.target) : nullptr;
    return o && !o->destroying ? o : nullptr;
}

inline Object* slot_target_fast(Slot& s, uint64_t retire_epoch) {
    if (s.target == 0) return nullptr;
    if (s.target_ptr && s.target_flush_epoch == retire_epoch) {
        Object* o = s.target_ptr;
        if (!o->destroyed && !o->destroying && o->instance_id == s.target) return o;
        s.target_ptr = nullptr;
    }
    Object* o = find_object(s.target);
    if (o && !o->destroying) {
        o->mark_cull_bound();
        s.target_ptr = o;
        s.target_flush_epoch = retire_epoch;
        return o;
    }
    s.target_ptr = nullptr;
    return nullptr;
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
        // Only preparation and commit borrow from this pool. Frame workers use their own scratch.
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
        if (rt->pending_timeline_release) {
            rt->pending_timeline_release = false;
            resume_binding(*rt);
        }
    }
};

inline bool animator_runs(const Animator* a) {
    return a && !a->destroying && !a->persistent_asset && a->enabled && a->game_object &&
           !a->game_object->persistent_asset && !a->game_object->destroying && player::active_in_hierarchy(a->game_object);
}

}  // namespace radical::anim

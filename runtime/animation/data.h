// What an AnimationClip and an AnimatorController hold once loaded: Unity's runtime ("muscle clip" and "controller
// constant") layouts, flattened for evaluation. The serialized layouts (6000.0 and 6000.3 are the same here) are in
// work/typetrees; animation/load.cpp reads them.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/math.h"
#include "core/mutex.h"

struct Il2CppClass;

namespace radical {
class Object;
namespace serialize {
class SerializedFile;
}
}  // namespace radical

namespace radical::anim {

// Unity's property hashes: CRC-32 (zlib's) of the UTF-8 name. Animator.StringToHash, the binding paths
// ("Child/Grandchild") and attributes ("m_Color.a") all use it.
// Incremental CRC32 (matches Unity's Animator.StringToHash): start with 0xffffffffu, finish with ^ 0xffffffffu.
uint32_t crc32_update(uint32_t crc, const char* s, size_t n);
uint32_t crc32(const char* s, size_t n);
// Streams UTF-16 code units directly into UTF-8 bytes for CRC32 without heap allocation.
// Bit-for-bit identical to crc32(managed::utf16_to_utf8(s, n)) for all UTF-16 sequences.
uint32_t crc32_utf16(const uint16_t* s, size_t n);
inline uint32_t crc32(const std::string& s) { return crc32(s.data(), s.size()); }

// ---- AnimationClip -------------------------------------------------------------------------------------------

// GenericBinding.customType, as Unity 6 numbers it (BindingCustomType).
enum CustomType : uint8_t {
    kCustomNone = 0,
    kCustomTransform = 4,
    kCustomAnimatorMuscle = 8,
    kCustomBlendShape = 20,
    kCustomRenderer = 21,
    kCustomRendererMaterial = 22,
    kCustomSpriteRenderer = 23,
    kCustomMonoBehaviour = 24,
    kCustomLight = 25,
    kCustomRendererShadows = 26,
    kCustomParticleSystem = 27,
    kCustomRectTransform = 28,
};

// Transform attributes of a GenericBinding with typeID 4.
enum TransformAttr : uint32_t { kTransformPosition = 1, kTransformRotation = 2, kTransformScale = 3, kTransformEuler = 4 };

struct Binding {
    uint32_t path = 0;       // crc32 of the path from the Animator's GameObject ("" = 0)
    uint32_t attribute = 0;  // crc32 of the property, a TransformAttr, or a custom encoding
    int32_t type_id = 0;     // Unity class id of the target component (1 = the GameObject itself)
    uint8_t custom_type = 0;
    bool is_pptr = false;
    bool is_int = false;
    uint8_t curves = 1;      // curves it takes: 3 for position/scale/euler, 4 for a quaternion
    uint32_t first_curve = 0;
    int32_t script_file_id = 0;  // MonoBehaviour bindings: the script (PPtr<MonoScript>)
    int64_t script_path_id = 0;
};

// One piece of a streamed curve: from `time` on (until the curve's next key) the value is
// ((a * dt + b) * dt + c) * dt + d with dt = t - time. The first key of each curve is at -FLT_MAX.
struct Segment {
    float time, a, b, c, d;
};

struct Event {
    float time = 0;
    std::string function;
    std::string string_param;
    int32_t object_file_id = 0;
    int64_t object_path_id = 0;
    int32_t object_instance_id = 0;  // runtime AnimationClip.AddEvent / set_events
    float float_param = 0;
    int32_t int_param = 0;
    int32_t message_options = 0;  // SendMessageOptions: 0 RequireReceiver, 1 DontRequireReceiver
};

struct CurveEndpoints {
    float start, stop;
};

struct ClipData;

struct ClipData {
    // Compact curve subset for AvatarMask-filtered clips: samples only curves belonging to active bindings.
    struct CurveSubset {
        std::vector<uint32_t> streamed_cont;
        std::vector<uint32_t> streamed_disc;
        std::vector<uint32_t> dense_idx;
        std::vector<uint32_t> const_idx;
    };
    // Per-clip chunked streamed-curve segment cursor & SoA active-segment cache: curves are partitioned into
    // fixed chunks of kChunkSize with independent [valid_lo, valid_hi) intervals so a keyframe crossing on
    // one bone only refreshes expired lanes in its chunk. Chunk hits evaluate directly
    // from chunk-interleaved contiguous SoA coefficients ([chunk][5][len] + disc_d tail) in a single flat
    // buffer without per-curve segment gathers, sentinel branches, or multi-vector L1D set aliasing.
    struct StreamedCursor {
        static constexpr uint32_t kChunkSize = 4;
        struct ChunkRange {
            float valid_lo = 1.0f;
            float valid_hi = -1.0f;
        };
        std::vector<uint16_t> offsets;
        std::vector<ChunkRange> chunks;  // continuous chunks, followed by discrete chunks
        // Flat coefficient store: 5 * cont_count chunk-interleaved floats ([t, a, b, c, d] per chunk),
        // followed by disc_count discrete values.
        std::vector<float> coeffs;
        const ClipData* clip = nullptr;
        const CurveSubset* subset = nullptr;
        uint32_t cont_count = 0;
        uint32_t disc_count = 0;
        void reset() {
            clip = nullptr;
            subset = nullptr;
            cont_count = 0;
            disc_count = 0;
            for (ChunkRange& ch : chunks) ch = {1.0f, -1.0f};
        }
    };

    float start = 0, stop = 0;  // the muscle clip's time range (seconds)
    bool loop_time = false;
    bool loop_blend = false;
    // Root Transform settings (Bake Into Pose). Motion and body tracks have independent bindings.
    bool bake_xz = true, bake_y = true, bake_rotation = true;
    bool extracted_root_curves = false;  // Original RootT/Q channels routed to MotionT/Q.
    // A humanoid quaternion can span streamed, dense and constant scalar bindings, in any order.
    struct HumanRotation {
        int32_t first = -1, binding[4] = {-1, -1, -1, -1};
    };
    mutable std::vector<HumanRotation> human_rotations;
    bool read_human_rotation(size_t bi, const float* dynamic, float phase, float* out) const;
    mutable int32_t motion_curves[7] = {-1, -1, -1, -1, -1, -1, -1};
    bool streamed_branchless = false;  // true when all segments have finite times in (-1e30f, 1e30f]
    // False while only bindings/events/pptrs are loaded (Tier 2a); true once curve arrays are populated (Tier 2b)
    // or for synthetic/legacy/mutated clips.
    std::atomic<bool> curves_loaded{true};
    // Curve index space: [streamed continuous][streamed discrete][dense][constant], in binding order.
    uint32_t streamed_count = 0;  // continuous + discrete
    uint32_t continuous_streamed_count = 0xffffffffu;  // 0xffffffffu: treat all streamed_count as continuous
    std::vector<uint32_t> seg_begin;  // per streamed curve, into segs; seg_begin[streamed_count] = segs.size()
    std::vector<Segment> segs;
    mutable StreamedCursor seg_cursor;  // fallback per-clip cursor when caller supplies none (main thread)
    void normalize_streamed_sentinels();
    uint32_t dense_count = 0;
    int32_t dense_frames = 0;
    float dense_rate = 0, dense_begin = 0;
    std::vector<float> dense;  // dense_frames x dense_count samples
    std::vector<float> constants;
    std::vector<Binding> bindings;
    std::vector<Event> events;
    // Loop Pose stores one end-to-start correction per binding, after Euler conversion.
    std::vector<Vector4> loop_deltas;
    bool has_root_curve = false;  // a position curve on the Animator's own Transform (generic root motion)
    int32_t root_binding = -1;
    // Precomputed evaluation hints (populated at load time, or lazily on first evaluate for synthetic clips):
    // - all_const_quats_unit: every constant Transform rotation quaternion is already unit-length (skips sqrt+div).
    // - has_duplicate_slot_keys: true if two bindings could target the same (path, type_id, canonical attribute).
    mutable uint32_t pptr_count = 0;
    mutable bool meta_ready = false;
    mutable bool all_const_quats_unit = false;
    mutable bool has_duplicate_slot_keys = false;
    // Single-layer writes and weighted accumulation use the Euler product as-is. Direct
    // multi-layer writes normalize it first. Keep both to preserve the rounding of each path.
    struct ConstantEuler {
        float product[4], normalized[4];
    };
    mutable std::vector<ConstantEuler> constant_eulers;
    mutable std::vector<uint32_t> euler_index;  // binding -> constant_eulers, absent on clips without constant Euler
    void read_euler(size_t bi, uint8_t order, const float* src, float* out, bool normalize = false) const;
    void ensure_meta() const;

    // pptrCurveMapping: PPtr curve values are indices into it. Resolved on first use (instance ids, 0 = none).
    serialize::SerializedFile* file = nullptr;
    struct PPtrRef {
        int32_t file_id = 0;
        int64_t path_id = 0;
    };
    std::vector<PPtrRef> pptrs;
    mutable platform::Mutex resolve_mutex;
    mutable std::vector<int32_t> pptr_ids;       // instance ids once resolved (0: names nothing)
    mutable std::vector<uint8_t> pptr_resolved;  // whether pptr_ids[i] has been looked up
    mutable std::vector<Object*> pptr_ptrs;      // main-thread cached Object* validated by pptr_flush_epoch
    mutable std::vector<uint64_t> pptr_epochs;   // graveyard_flush_epoch() when pptr_ptrs[i] was stored
    mutable std::vector<Il2CppClass*> binding_scripts;    // resolved MonoScript::script_class per binding
    mutable std::vector<uint8_t> binding_script_resolved;  // whether binding_scripts[i] has been looked up

    uint32_t curve_count() const { return streamed_count + dense_count + uint32_t(constants.size()); }
    // Values of every curve at clip-local time t (seconds from `start`), into out[curve_count()].
    // Passing a per-instance cursor avoids shared cursor thrashing when multiple Animators sample one clip.
    void sample(float t, float* out, StreamedCursor* cursor = nullptr) const;
    // Samples only dynamic (streamed + dense) curves into out[0..const_base), plus up to 3 leading
    // constant floats at out[const_base..const_base+3) in case a multi-channel binding straddles const_base.
    // Callers read constant curves (fc >= const_base) directly from constants[fc - const_base].
    void sample_dynamic(float t, float* out, StreamedCursor* cursor = nullptr) const;
    void build_curve_subset(const std::vector<uint32_t>& binding_indices, CurveSubset& out) const;
    void sample_subset(float t, float* out, const CurveSubset& subset, StreamedCursor* cursor = nullptr) const;
    void sample_subset_dynamic(float t, float* out, const CurveSubset& subset,
                               StreamedCursor* cursor = nullptr) const;
    // Pose sampling uses clip-local time after wrapping. Root motion still reads the raw curves.
    void prepare_loop_pose(const std::vector<CurveEndpoints>& endpoints);
    float loop_phase(float t) const { return (loop_deltas.empty() || !(stop > start)) ? 0.0f : t / (stop - start); }
    void apply_loop_pose(size_t binding, float phase, float* value) const;
    // One curve's value at time t.
    float sample_curve(uint32_t curve, float t) const;
    // The object pptrCurveMapping[index] names (loaded on first use), or null.
    Object* resolve_pptr(int32_t index) const;
    // Fast main-thread PPtr Object* (and optional instance_id) lookup validated against `flush_epoch` (graveyard_flush_epoch()).
    Object* resolve_pptr_fast(int32_t index, uint64_t flush_epoch, int32_t* out_id = nullptr) const;
    // The Il2CppClass* of bindings[binding_index]'s MonoScript (cached on first use), or null.
    Il2CppClass* resolve_binding_script(size_t binding_index) const;
    // An object a PPtr of the clip's file names (event object parameters, binding scripts), or null.
    Object* resolve(int32_t file_id, int64_t path_id) const;
};

// ---- AnimatorController ------------------------------------------------------------------------------------

// AnimatorControllerParameterType.
enum ParamType : uint32_t { kParamFloat = 1, kParamInt = 3, kParamBool = 4, kParamTrigger = 9 };

struct Parameter {
    uint32_t hash = 0;
    uint32_t type = kParamFloat;
    float default_float = 0;
    int32_t default_int = 0;
    bool default_bool = false;
};

// AnimatorConditionMode.
enum ConditionMode : uint32_t { kIf = 1, kIfNot = 2, kGreater = 3, kLess = 4, kExitTime = 5, kEquals = 6, kNotEqual = 7 };

struct Condition {
    uint32_t mode = kIf;
    uint32_t param = 0;  // parameter hash
    float threshold = 0;
    float exit_time = 0;
    mutable int32_t param_index = -2;  // -2 unresolved, -1 missing, >=0 index into ControllerData::parameters
};

// TransitionInterruptionSource.
enum Interruption : int32_t { kInterruptNone = 0, kInterruptSource = 1, kInterruptDestination = 2,
                              kInterruptSourceThenDestination = 3, kInterruptDestinationThenSource = 4 };

constexpr uint32_t kSelectorBase = 30000;  // destinations at or above it are selectors (sub-state machine entry/exit)

struct Transition {
    std::vector<Condition> conditions;
    uint32_t destination = 0;
    uint32_t full_path_hash = 0;
    uint32_t name_hash = 0;  // m_ID
    uint32_t user_name_hash = 0;  // m_UserID
    float duration = 0;
    float offset = 0;
    float exit_time = 0;
    bool has_exit_time = false;
    bool fixed_duration = false;
    bool ordered_interruption = true;
    bool can_transition_to_self = true;
    int32_t interruption = kInterruptNone;
};

struct SelectorTransition {
    uint32_t destination = 0;
    std::vector<Condition> conditions;
};

struct Selector {
    std::vector<SelectorTransition> transitions;
    uint32_t full_path_hash = 0;
    bool is_entry = false;
};

// BlendTreeType.
enum BlendType : uint32_t { kBlend1D = 0, kBlendSimpleDirectional2D = 1, kBlendFreeformDirectional2D = 2,
                            kBlendFreeformCartesian2D = 3, kBlendDirect = 4 };

struct BlendBand {
    uint32_t neighbor;
    Vector2 delta;  // Cartesian displacement, or signed angle and relative radius change
    float inverse;  // inverse squared distance, or inverse mean radius
};

struct FreeformChild {
    float radius = 0;
    std::vector<BlendBand> bands;
};

struct BlendNode {
    uint32_t type = kBlend1D;
    uint32_t param_x = 0xffffffffu, param_y = 0xffffffffu;  // parameter hashes
    mutable int32_t param_x_index = -2, param_y_index = -2;
    std::vector<uint32_t> children;  // node indices; empty for a leaf
    std::vector<float> thresholds;   // 1D
    std::vector<Vector2> positions;  // 2D
    std::vector<FreeformChild> freeform;
    std::vector<float> simple2d_angles;  // precomputed detmath::atan2(pos.y, pos.x) in finalize() for Simple2D
    int32_t simple2d_center = -2;        // -2 uncomputed, -1 none, >=0 center child index
    std::vector<uint32_t> direct_params;  // Direct: a weight parameter per child
    uint32_t clip_index = 0xffffffffu;    // leaf: index into the controller's clips (m_AnimationClips)
    float duration = 0;
    float cycle_offset = 0;
};

struct BlendTree {
    std::vector<BlendNode> nodes;  // node 0 is the root
};

struct State {
    uint32_t name_hash = 0, path_hash = 0, full_path_hash = 0, tag_hash = 0;
    uint32_t speed_param = 0xffffffffu, time_param = 0xffffffffu, cycle_offset_param = 0xffffffffu;
    mutable int32_t speed_param_index = -2, time_param_index = -2, cycle_offset_param_index = -2;
    float speed = 1;
    float cycle_offset = 0;
    bool loop = false;
    bool write_defaults = true;
    std::vector<int32_t> blend_tree_index;  // per motion set (layer m_StateMachineSynchronizedLayerIndex)
    std::vector<BlendTree> blend_trees;
    std::vector<Transition> transitions;
    // Indices into `transitions` that depend on state normalized time (has_exit_time or kExitTime condition).
    std::vector<uint32_t> time_trans_indices;

    // The motion of a motion set, or null.
    const BlendTree* tree(uint32_t motion_set) const {
        if (motion_set >= blend_tree_index.size()) return nullptr;
        int32_t i = blend_tree_index[motion_set];
        return i >= 0 && size_t(i) < blend_trees.size() ? &blend_trees[size_t(i)] : nullptr;
    }
};

struct StateMachine {
    std::vector<State> states;
    std::vector<Transition> any_state;
    std::vector<Selector> selectors;
    uint32_t default_state = 0;
    // Indices into `any_state` that depend on state normalized time (has_exit_time or kExitTime condition).
    std::vector<uint32_t> any_time_indices;
    bool selectors_have_exit_time = false;
};

// AnimatorLayerBlendingMode.
enum LayerBlending : int32_t { kLayerOverride = 0, kLayerAdditive = 1 };

struct Layer {
    uint32_t state_machine = 0;
    uint32_t motion_set = 0;  // m_StateMachineSynchronizedLayerIndex: which motion of each state this layer plays
    uint32_t name_hash = 0;   // m_Binding
    int32_t blending = kLayerOverride;
    float default_weight = 1;
    bool synced_affects_timing = false;
    // Sorted active Transform path hashes. A mask can exclude every path.
    std::optional<std::vector<uint32_t>> skeleton_mask;
    uint32_t body_mask[3] = {~0u, ~0u, ~0u};
    bool ik_pass = false;
};

struct ControllerData {
    struct ParamHashEntry {
        uint32_t hash = 0;
        int32_t index = -1;
    };
    std::vector<Layer> layers;
    std::vector<StateMachine> state_machines;
    std::vector<Parameter> parameters;
    std::vector<int32_t> behaviour_ids;  // m_StateMachineBehaviours, in controller order
    std::unordered_map<uint32_t, std::string> names;  // m_TOS: hash -> name (state paths, layers, parameters)
    std::vector<ParamHashEntry> param_hash_table;     // flat open-addressed lookup table built in finalize()
    size_t param_hash_built_count = 0;
    uint32_t param_hash_mask = 0;
    uint8_t param_hash_shift = 0;
    bool needs_hold_tracking = true;  // false iff layer 0's states all have write_defaults == true
    bool finalized = false;

    struct BehaviourBinding {
        uint32_t path;
        int32_t layer;
        int32_t source;
    };
    std::vector<BehaviourBinding> behaviour_bindings;

    void finalize();

    int32_t parameter_index(uint32_t hash) const {
        const size_t n = parameters.size();
        if (n == 0) return -1;
        if (!param_hash_table.empty() && param_hash_built_count == n) {
            const uint32_t mask = param_hash_mask;
            uint32_t slot = uint32_t((uint32_t(hash * 2654435761u)) >> param_hash_shift) & mask;
            const ParamHashEntry* tbl = param_hash_table.data();
            for (;;) {
                const ParamHashEntry& e = tbl[slot];
                if (e.index < 0) return -1;
                if (e.hash == hash) return e.index;
                slot = (slot + 1u) & mask;
            }
        }
        for (size_t i = 0; i < n; i++)
            if (parameters[i].hash == hash) return int32_t(i);
        return -1;
    }
    const Parameter* parameter(uint32_t hash) const {
        const int32_t i = parameter_index(hash);
        return i >= 0 ? &parameters[size_t(i)] : nullptr;
    }
};

}  // namespace radical::anim

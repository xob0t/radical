// Engine icalls of UnityEngine.Animator, AnimationClip, RuntimeAnimatorController and AnimatorOverrideController
// (Unity 6 injected and Unity 2020 direct). The Animator itself is animation/animator.cpp.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/humanoid.h"
#include "animation/objects.h"
#include "bindings/direct.h"
#include "bindings/managed_list.h"
#include "bindings/marshal.h"
#include "core/animation_curve.h"
#include "core/log.h"
#include "core/object.h"
#include "player/active.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using managed::ManagedSpanWrapper;

namespace {

int32_t hash_of(ManagedSpanWrapper* name) {
    static_assert(sizeof(Il2CppChar) == sizeof(uint16_t), "Il2CppChar must be 16-bit UTF-16");
    if (!name || !name->begin || name->length <= 0) return 0;
    return int32_t(anim::crc32_utf16(static_cast<const uint16_t*>(name->begin), size_t(name->length)));
}

Animator* animator(intptr_t self) { return object_cast<Animator>(self); }

struct ManagedClipInfo {
    int32_t clip_instance_id;
    float weight;
};
static_assert(sizeof(ManagedClipInfo) == 8, "UnityEngine.AnimatorClipInfo layout");

Il2CppClass* clip_info_class() {
    static Il2CppClass* k = managed::find_class("UnityEngine", "AnimatorClipInfo");
    return k;
}

}  // namespace

// --- hashes and parameters ---------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Animator::StringToHash_Injected(UnityEngine.Bindings.ManagedSpanWrapper&)", int32_t,
              animator_string_to_hash, (ManagedSpanWrapper* name)) {
    return hash_of(name);
}

RADICAL_ICALL("UnityEngine.Animator::SetFloatString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single)",
              void, animator_set_float_s, (intptr_t self, ManagedSpanWrapper* name, float v)) {
    anim::set_float(animator(self), hash_of(name), v);
}
RADICAL_ICALL("UnityEngine.Animator::SetFloatID_Injected(System.IntPtr,System.Int32,System.Single)", void,
              animator_set_float_id, (intptr_t self, int32_t id, float v)) {
    anim::set_float(animator(self), id, v);
}
RADICAL_ICALL("UnityEngine.Animator::SetFloatStringDamp_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Single,System.Single,System.Single)",
              void, animator_set_float_s_damp, (intptr_t self, ManagedSpanWrapper* name, float v, float damp, float dt)) {
    anim::set_float_damp(animator(self), hash_of(name), v, damp, dt);
}
RADICAL_ICALL("UnityEngine.Animator::SetFloatIDDamp_Injected(System.IntPtr,System.Int32,System.Single,System.Single,System.Single)",
              void, animator_set_float_id_damp, (intptr_t self, int32_t id, float v, float damp, float dt)) {
    anim::set_float_damp(animator(self), id, v, damp, dt);
}
RADICAL_ICALL("UnityEngine.Animator::GetFloatString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", float,
              animator_get_float_s, (intptr_t self, ManagedSpanWrapper* name)) {
    return anim::get_float(animator(self), hash_of(name));
}
RADICAL_ICALL("UnityEngine.Animator::GetFloatID_Injected(System.IntPtr,System.Int32)", float, animator_get_float_id,
              (intptr_t self, int32_t id)) {
    return anim::get_float(animator(self), id);
}
RADICAL_ICALL("UnityEngine.Animator::SetBoolString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean)",
              void, animator_set_bool_s, (intptr_t self, ManagedSpanWrapper* name, bool v)) {
    anim::set_bool(animator(self), hash_of(name), v);
}
RADICAL_ICALL("UnityEngine.Animator::SetBoolID_Injected(System.IntPtr,System.Int32,System.Boolean)", void,
              animator_set_bool_id, (intptr_t self, int32_t id, bool v)) {
    anim::set_bool(animator(self), id, v);
}
RADICAL_ICALL("UnityEngine.Animator::GetBoolString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", bool,
              animator_get_bool_s, (intptr_t self, ManagedSpanWrapper* name)) {
    return anim::get_bool(animator(self), hash_of(name));
}
RADICAL_ICALL("UnityEngine.Animator::GetBoolID_Injected(System.IntPtr,System.Int32)", bool, animator_get_bool_id,
              (intptr_t self, int32_t id)) {
    return anim::get_bool(animator(self), id);
}
RADICAL_ICALL("UnityEngine.Animator::SetIntegerString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Int32)",
              void, animator_set_int_s, (intptr_t self, ManagedSpanWrapper* name, int32_t v)) {
    anim::set_int(animator(self), hash_of(name), v);
}
RADICAL_ICALL("UnityEngine.Animator::SetIntegerID_Injected(System.IntPtr,System.Int32,System.Int32)", void,
              animator_set_int_id, (intptr_t self, int32_t id, int32_t v)) {
    anim::set_int(animator(self), id, v);
}
RADICAL_ICALL("UnityEngine.Animator::GetIntegerString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, animator_get_int_s, (intptr_t self, ManagedSpanWrapper* name)) {
    return anim::get_int(animator(self), hash_of(name));
}
RADICAL_ICALL("UnityEngine.Animator::GetIntegerID_Injected(System.IntPtr,System.Int32)", int32_t, animator_get_int_id,
              (intptr_t self, int32_t id)) {
    return anim::get_int(animator(self), id);
}
RADICAL_ICALL("UnityEngine.Animator::SetTriggerString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)", void,
              animator_set_trigger_s, (intptr_t self, ManagedSpanWrapper* name)) {
    anim::set_trigger(animator(self), hash_of(name), true);
}
RADICAL_ICALL("UnityEngine.Animator::SetTriggerID_Injected(System.IntPtr,System.Int32)", void, animator_set_trigger_id,
              (intptr_t self, int32_t id)) {
    anim::set_trigger(animator(self), id, true);
}
RADICAL_ICALL("UnityEngine.Animator::ResetTriggerString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, animator_reset_trigger_s, (intptr_t self, ManagedSpanWrapper* name)) {
    anim::set_trigger(animator(self), hash_of(name), false);
}
RADICAL_ICALL("UnityEngine.Animator::ResetTriggerID_Injected(System.IntPtr,System.Int32)", void,
              animator_reset_trigger_id, (intptr_t self, int32_t id)) {
    anim::set_trigger(animator(self), id, false);
}
RADICAL_ICALL("UnityEngine.Animator::IsParameterControlledByCurveString_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              bool, animator_param_by_curve_s, (intptr_t self, ManagedSpanWrapper* name)) {
    return anim::parameter_controlled_by_curve(animator(self), hash_of(name));
}
RADICAL_ICALL("UnityEngine.Animator::IsParameterControlledByCurveID_Injected(System.IntPtr,System.Int32)", bool,
              animator_param_by_curve_id, (intptr_t self, int32_t id)) {
    return anim::parameter_controlled_by_curve(animator(self), id);
}

namespace {

// A new UnityEngine.AnimatorControllerParameter for parameter `index` (null when there is none).
Il2CppObject* make_parameter(Animator* a, int32_t index) {
    uint32_t hash, type;
    float f;
    int32_t i;
    bool b;
    if (!anim::parameter_at(a, index, &hash, &type, &f, &i, &b)) return nullptr;
    Il2CppClass* k = managed::find_class("UnityEngine", "AnimatorControllerParameter");
    if (!k) return nullptr;
    Il2CppObject* o = il2cpp::il2cpp_object_new(k);
    if (!o) return nullptr;
    auto set = [&](const char* field, const void* v, size_t n) {
        if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(k, field))
            std::memcpy(reinterpret_cast<uint8_t*>(o) + il2cpp::il2cpp_field_get_offset(fi), v, n);
    };
    const std::string name = anim::resolve_hash(a, int32_t(hash));
    if (FieldInfo* fi = il2cpp::il2cpp_class_get_field_from_name(k, "m_Name"))
        managed::store_ref(o, reinterpret_cast<uint8_t*>(o) + il2cpp::il2cpp_field_get_offset(fi),
                           reinterpret_cast<Il2CppObject*>(il2cpp::il2cpp_string_new(name.c_str())));
    const int32_t t = int32_t(type);
    set("m_Type", &t, 4);
    set("m_DefaultFloat", &f, 4);
    set("m_DefaultInt", &i, 4);
    const uint8_t bb = b ? 1 : 0;
    set("m_DefaultBool", &bb, 1);
    return o;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Animator::get_parameterCount_Injected(System.IntPtr)", int32_t, animator_get_param_count,
              (intptr_t self)) {
    return anim::parameter_count(animator(self));
}

RADICAL_ICALL("UnityEngine.Animator::GetParameterInternal_Injected(System.IntPtr,System.Int32)", Il2CppObject*,
              animator_get_parameter, (intptr_t self, int32_t index)) {
    return make_parameter(animator(self), index);
}

RADICAL_ICALL("UnityEngine.Animator::get_parameters_Injected(System.IntPtr)", Il2CppArray*, animator_get_parameters,
              (intptr_t self)) {
    Animator* a = animator(self);
    Il2CppClass* k = managed::find_class("UnityEngine", "AnimatorControllerParameter");
    if (!k) return nullptr;
    const int32_t n = anim::parameter_count(a);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, size_t(n));
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (int32_t i = 0; i < n; i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], make_parameter(a, i));
    return arr;
}

// --- states ------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Animator::Play_Injected(System.IntPtr,System.Int32,System.Int32,System.Single)", void,
              animator_play, (intptr_t self, int32_t state, int32_t layer, float normalized_time)) {
    anim::play(animator(self), state, layer, normalized_time, false);
}

RADICAL_ICALL("UnityEngine.Animator::PlayInFixedTime_Injected(System.IntPtr,System.Int32,System.Int32,System.Single)", void,
              animator_play_fixed, (intptr_t self, int32_t state, int32_t layer, float fixed_time)) {
    anim::play(animator(self), state, layer, fixed_time, true);
}

RADICAL_ICALL("UnityEngine.Animator::CrossFade_Injected(System.IntPtr,System.Int32,System.Single,System.Int32,System.Single,System.Single)",
              void, animator_cross_fade,
              (intptr_t self, int32_t state, float duration, int32_t layer, float offset, float transition_time)) {
    anim::cross_fade(animator(self), state, duration, layer, offset, transition_time, false);
}

RADICAL_ICALL("UnityEngine.Animator::CrossFadeInFixedTime_Injected(System.IntPtr,System.Int32,System.Single,System.Int32,System.Single,System.Single)",
              void, animator_cross_fade_fixed,
              (intptr_t self, int32_t state, float duration, int32_t layer, float offset, float transition_time)) {
    anim::cross_fade(animator(self), state, duration, layer, offset, transition_time, true);
}

RADICAL_ICALL("UnityEngine.Animator::HasState_Injected(System.IntPtr,System.Int32,System.Int32)", bool,
              animator_has_state, (intptr_t self, int32_t layer, int32_t state)) {
    return anim::has_state(animator(self), layer, state);
}

RADICAL_ICALL("UnityEngine.Animator::IsInTransition_Injected(System.IntPtr,System.Int32)", bool,
              animator_is_in_transition, (intptr_t self, int32_t layer)) {
    return anim::is_in_transition(animator(self), layer);
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorStateInfo_Injected(System.IntPtr,System.Int32,UnityEngine.StateInfoIndex,UnityEngine.AnimatorStateInfo&)",
              void, animator_get_state_info, (intptr_t self, int32_t layer, int32_t which, anim::StateInfo* out)) {
    // StateInfoIndex: 0 current, 1 next, 2 interrupted, 3 interrupted next.
    if (which == 0 || which == 1) anim::state_info(animator(self), layer, which == 1, out);
    else std::memset(out, 0, sizeof *out);
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorTransitionInfo_Injected(System.IntPtr,System.Int32,UnityEngine.AnimatorTransitionInfo&)",
              void, animator_get_transition_info, (intptr_t self, int32_t layer, anim::TransitionInfo* out)) {
    anim::transition_info(animator(self), layer, out);
}

static std::string state_name(intptr_t self, int32_t layer, bool current) {
    anim::StateInfo info;
    auto* a = animator(self);
    return anim::state_info(a, layer, !current, &info) ? anim::resolve_hash(a, info.full_path_hash) : std::string{};
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorStateName_Injected(System.IntPtr,System.Int32,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, animator_get_state_name, (intptr_t self, int32_t layer, bool current, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, state_name(self, layer, current));
}

RADICAL_ICALL("UnityEngine.Animator::ResolveHash_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, animator_resolve_hash, (intptr_t self, int32_t hash, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, anim::resolve_hash(animator(self), hash));
}

// --- clips of a layer ---------------------------------------------------------------------------

namespace {

// Leases a per-thread scratch buffer for non-nested clip-info queries, falling back to a local
// vector if a call ever re-enters on the same thread. Always cleared on scope exit.
struct ClipWeightsLease {
    std::vector<anim::ClipWeight> local;
    std::vector<anim::ClipWeight>& vec;
    bool leased;

    ClipWeightsLease() : vec(acquire(leased, local)) { vec.clear(); }
    ~ClipWeightsLease() {
        vec.clear();
        if (leased) tls_busy() = false;
    }
    ClipWeightsLease(const ClipWeightsLease&) = delete;
    ClipWeightsLease& operator=(const ClipWeightsLease&) = delete;

private:
    static bool& tls_busy() {
        static thread_local bool busy = false;
        return busy;
    }
    static std::vector<anim::ClipWeight>& tls_buf() {
        static thread_local std::vector<anim::ClipWeight> buf;
        return buf;
    }
    static std::vector<anim::ClipWeight>& acquire(bool& out_leased, std::vector<anim::ClipWeight>& fallback) {
        bool& busy = tls_busy();
        if (!busy) {
            busy = true;
            out_leased = true;
            return tls_buf();
        }
        out_leased = false;
        return fallback;
    }
};

Il2CppArray* clip_info_array(intptr_t self, int32_t layer, bool next) {
    Il2CppClass* elem = clip_info_class();
    if (!elem) return nullptr;
    ClipWeightsLease lease;
    std::vector<anim::ClipWeight>& cw = lease.vec;
    anim::clip_weights(animator(self), layer, next, cw);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(elem, cw.size());
    if (!arr) return nullptr;
    auto* out = static_cast<ManagedClipInfo*>(managed::array_data(arr));
    for (size_t i = 0; i < cw.size(); i++) out[i] = {cw[i].clip->instance_id, cw[i].weight};
    return arr;
}

}  // namespace

RADICAL_ICALL("UnityEngine.Animator::GetCurrentAnimatorClipInfo_Injected(System.IntPtr,System.Int32)", Il2CppArray*,
              animator_get_current_clip_info, (intptr_t self, int32_t layer)) {
    return clip_info_array(self, layer, false);
}

RADICAL_ICALL("UnityEngine.Animator::GetNextAnimatorClipInfo_Injected(System.IntPtr,System.Int32)", Il2CppArray*,
              animator_get_next_clip_info, (intptr_t self, int32_t layer)) {
    return clip_info_array(self, layer, true);
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorClipInfoCount_Injected(System.IntPtr,System.Int32,System.Boolean)",
              int32_t, animator_get_clip_info_count, (intptr_t self, int32_t layer, bool current)) {
    ClipWeightsLease lease;
    std::vector<anim::ClipWeight>& cw = lease.vec;
    anim::clip_weights(animator(self), layer, !current, cw);
    return int32_t(cw.size());
}

// GetCurrentAnimatorClipInfo(layer, List<AnimatorClipInfo>): fills the list in place.
RADICAL_ICALL("UnityEngine.Animator::GetAnimatorClipInfoInternal_Injected(System.IntPtr,System.Int32,System.Boolean,System.Object)",
              void, animator_get_clip_info_internal, (intptr_t self, int32_t layer, bool current, Il2CppObject* list)) {
    if (!list) return;
    ClipWeightsLease lease;
    std::vector<anim::ClipWeight>& cw = lease.vec;
    anim::clip_weights(animator(self), layer, !current, cw);
    if (auto* out = bindings::resize_list<ManagedClipInfo>(list, cw.size(), "Animator.GetAnimatorClipInfo")) {
        for (size_t i = 0; i < cw.size(); i++) out[i] = {cw[i].clip->instance_id, cw[i].weight};
    }
}

// AnimatorClipInfo.clip. Unity 6000.3 passes the clip's EntityId by reference; 6000.0 passes the instance id by
// value. (T2D's stripped 6000.0 UnityEngine.AnimationModule.dll has neither: it never reads AnimatorClipInfo.clip.)
RADICAL_ICALL("UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr_Injected(UnityEngine.EntityId&)", intptr_t,
              animator_clip_info_to_clip, (int32_t* entity_id)) {
    if (!entity_id || *entity_id == 0) return 0;
    return managed::return_object(find_object(*entity_id));
}

RADICAL_ICALL("UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr_Injected(System.Int32)", intptr_t,
              animator_clip_info_to_clip_6000_0, (int32_t instance_id)) {
    return instance_id ? managed::return_object(find_object(instance_id)) : 0;
}

// --- layers -------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Animator::get_layerCount_Injected(System.IntPtr)", int32_t, animator_get_layer_count,
              (intptr_t self)) {
    return anim::layer_count(animator(self));
}

RADICAL_ICALL("UnityEngine.Animator::GetLayerWeight_Injected(System.IntPtr,System.Int32)", float, animator_get_layer_weight,
              (intptr_t self, int32_t layer)) {
    return anim::layer_weight(animator(self), layer);
}

RADICAL_ICALL("UnityEngine.Animator::SetLayerWeight_Injected(System.IntPtr,System.Int32,System.Single)", void,
              animator_set_layer_weight, (intptr_t self, int32_t layer, float w)) {
    anim::set_layer_weight(animator(self), layer, w);
}

RADICAL_ICALL("UnityEngine.Animator::GetLayerIndex_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              int32_t, animator_get_layer_index, (intptr_t self, ManagedSpanWrapper* name)) {
    return anim::layer_index(animator(self), managed::to_utf8(name));
}

RADICAL_ICALL("UnityEngine.Animator::GetLayerName_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, animator_get_layer_name, (intptr_t self, int32_t layer, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, anim::layer_name(animator(self), layer));
}

// --- updating -----------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Animator::Update_Injected(System.IntPtr,System.Single)", void, animator_update,
              (intptr_t self, float dt)) {
    anim::update_one(animator(self), dt);
}

RADICAL_ICALL("UnityEngine.Animator::EvaluateController_Injected(System.IntPtr,System.Single)", void,
              animator_evaluate_controller, (intptr_t self, float dt)) {
    anim::update_one(animator(self), dt);
}

RADICAL_ICALL("UnityEngine.Animator::Rebind_Injected(System.IntPtr,System.Boolean)", void, animator_rebind,
              (intptr_t self, bool)) {
    anim::rebind(animator(self));
}

RADICAL_ICALL("UnityEngine.Animator::ResetControllerState_Injected(System.IntPtr,System.Boolean)", void,
              animator_reset_controller_state, (intptr_t self, bool)) {
    anim::reset(animator(self));
}

RADICAL_ICALL("UnityEngine.Animator::WriteDefaultValues_Injected(System.IntPtr)", void, animator_write_defaults,
              (intptr_t self)) {
    anim::write_defaults(animator(self));
}

RADICAL_ICALL("UnityEngine.Animator::WriteDefaultPose_Injected(System.IntPtr)", void, animator_write_default_pose,
              (intptr_t self)) {
    anim::write_defaults(animator(self));
}

RADICAL_ICALL("UnityEngine.Animator::ApplyBuiltinRootMotion_Injected(System.IntPtr)", void, animator_apply_builtin_rm,
              (intptr_t self)) {
    Animator* a = animator(self);
    Transform* t = a && a->game_object ? a->game_object->transform() : nullptr;
    if (!t) return;
    const Vector3 d = anim::delta_position(a), p = t->position();
    t->set_position({p.x + d.x, p.y + d.y, p.z + d.z});
    const auto q = anim::delta_rotation(a);
    if (q.x != 0 || q.y != 0 || q.z != 0) t->set_rotation(t->rotation() * q);
}

RADICAL_ICALL("UnityEngine.Animator::OnUpdateModeChanged_Injected(System.IntPtr)", void, animator_on_update_mode_changed,
              (intptr_t self)) {
    if (Animator* a = animator(self)) anim::update_mode_changed(a);
}
RADICAL_ICALL("UnityEngine.Animator::OnCullingModeChanged_Injected(System.IntPtr)", void,
              animator_on_culling_mode_changed, (intptr_t)) {}

// --- properties ---------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.Animator::get_speed_Injected(System.IntPtr)", float, animator_get_speed, (intptr_t self)) {
    Animator* a = animator(self);
    return a ? a->speed : 1.0f;
}
RADICAL_ICALL("UnityEngine.Animator::set_speed_Injected(System.IntPtr,System.Single)", void, animator_set_speed,
              (intptr_t self, float v)) {
    if (Animator* a = animator(self)) a->speed = v;
}
RADICAL_ICALL("UnityEngine.Animator::get_playbackTime_Injected(System.IntPtr)", float, animator_get_playback_time,
              (intptr_t self)) {
    return anim::playback_time(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::set_playbackTime_Injected(System.IntPtr,System.Single)", void,
              animator_set_playback_time, (intptr_t self, float time)) {
    anim::set_playback_time(animator(self), time);
}
RADICAL_ICALL("UnityEngine.Animator::StartPlayback_Injected(System.IntPtr)", void, animator_start_playback,
              (intptr_t self)) {
    anim::start_playback(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::StopPlayback_Injected(System.IntPtr)", void, animator_stop_playback,
              (intptr_t self)) {
    anim::stop_playback(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::StartRecording_Injected(System.IntPtr,System.Int32)", void,
              animator_start_recording, (intptr_t self, int32_t frame_count)) {
    anim::start_recording(animator(self), frame_count);
}
RADICAL_ICALL("UnityEngine.Animator::StopRecording_Injected(System.IntPtr)", void, animator_stop_recording,
              (intptr_t self)) {
    anim::stop_recording(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::get_recorderMode_Injected(System.IntPtr)", int32_t, animator_get_recorder_mode,
              (intptr_t self)) {
    return static_cast<int32_t>(anim::recorder_mode(animator(self)));
}
RADICAL_ICALL("UnityEngine.Animator::GetRecorderStartTime_Injected(System.IntPtr)", float,
              animator_get_recorder_start_time, (intptr_t self)) {
    return anim::recorder_start_time(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::GetRecorderStopTime_Injected(System.IntPtr)", float,
              animator_get_recorder_stop_time, (intptr_t self)) {
    return anim::recorder_stop_time(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::get_updateMode_Injected(System.IntPtr)", int32_t, animator_get_update_mode,
              (intptr_t self)) {
    Animator* a = animator(self);
    return a ? a->update_mode : 0;
}
RADICAL_ICALL("UnityEngine.Animator::set_updateMode_Injected(System.IntPtr,UnityEngine.AnimatorUpdateMode)", void,
              animator_set_update_mode, (intptr_t self, int32_t mode)) {
    if (Animator* a = animator(self)) {
        a->update_mode = mode;
        anim::update_mode_changed(a);
    }
}
RADICAL_ICALL("UnityEngine.Animator::get_animatePhysics_Injected(System.IntPtr)", bool, animator_get_animate_physics,
              (intptr_t self)) {
    Animator* a = animator(self);
    return a && a->update_mode == 1;
}
RADICAL_ICALL("UnityEngine.Animator::set_animatePhysics_Injected(System.IntPtr,System.Boolean)", void,
              animator_set_animate_physics, (intptr_t self, bool v)) {
    if (Animator* a = animator(self)) {
        a->update_mode = v ? 1 : 0;
        anim::update_mode_changed(a);
    }
}
RADICAL_ICALL("UnityEngine.Animator::get_cullingMode_Injected(System.IntPtr)", int32_t, animator_get_culling_mode,
              (intptr_t self)) {
    Animator* a = animator(self);
    return a ? a->culling_mode : 0;
}
RADICAL_ICALL("UnityEngine.Animator::set_cullingMode_Injected(System.IntPtr,UnityEngine.AnimatorCullingMode)", void,
              animator_set_culling_mode, (intptr_t self, int32_t mode)) {
    if (Animator* a = animator(self)) a->culling_mode = mode;
}
RADICAL_ICALL("UnityEngine.Animator::get_applyRootMotion_Injected(System.IntPtr)", bool, animator_get_apply_root_motion,
              (intptr_t self)) {
    Animator* a = animator(self);
    return a && a->apply_root_motion;
}
RADICAL_ICALL("UnityEngine.Animator::set_applyRootMotion_Injected(System.IntPtr,System.Boolean)", void,
              animator_set_apply_root_motion, (intptr_t self, bool v)) {
    Animator* a = animator(self);
    if (!a || a->apply_root_motion == v) return;
    a->apply_root_motion = v;
    anim::rebind(a);
}
RADICAL_ICALL("UnityEngine.Animator::get_keepAnimatorStateOnDisable_Injected(System.IntPtr)", bool,
              animator_get_keep_state, (intptr_t self)) {
    Animator* a = animator(self);
    return a && a->keep_state_on_disable;
}
RADICAL_ICALL("UnityEngine.Animator::set_keepAnimatorStateOnDisable_Injected(System.IntPtr,System.Boolean)", void,
              animator_set_keep_state, (intptr_t self, bool v)) {
    if (Animator* a = animator(self)) a->keep_state_on_disable = v;
}
RADICAL_ICALL("UnityEngine.Animator::get_writeDefaultValuesOnDisable_Injected(System.IntPtr)", bool,
              animator_get_wd_on_disable, (intptr_t self)) {
    Animator* a = animator(self);
    return a && a->write_defaults_on_disable;
}
RADICAL_ICALL("UnityEngine.Animator::set_writeDefaultValuesOnDisable_Injected(System.IntPtr,System.Boolean)", void,
              animator_set_wd_on_disable, (intptr_t self, bool v)) {
    if (Animator* a = animator(self)) a->write_defaults_on_disable = v;
}
RADICAL_ICALL("UnityEngine.Animator::get_fireEvents_Injected(System.IntPtr)", bool, animator_get_fire_events,
              (intptr_t self)) {
    Animator* a = animator(self);
    return !a || a->fire_events;
}
RADICAL_ICALL("UnityEngine.Animator::set_fireEvents_Injected(System.IntPtr,System.Boolean)", void,
              animator_set_fire_events, (intptr_t self, bool v)) {
    if (Animator* a = animator(self)) a->fire_events = v;
}
RADICAL_ICALL("UnityEngine.Animator::get_logWarnings_Injected(System.IntPtr)", bool, animator_get_log_warnings,
              (intptr_t self)) {
    Animator* a = animator(self);
    return !a || a->log_warnings;
}
RADICAL_ICALL("UnityEngine.Animator::set_logWarnings_Injected(System.IntPtr,System.Boolean)", void,
              animator_set_log_warnings, (intptr_t self, bool v)) {
    if (Animator* a = animator(self)) a->log_warnings = v;
}
RADICAL_ICALL("UnityEngine.Animator::get_isInitialized_Injected(System.IntPtr)", bool, animator_get_is_initialized,
              (intptr_t self)) {
    Animator* a = animator(self);
    return a && a->controller && a->game_object && player::active_in_hierarchy(a->game_object);
}
RADICAL_ICALL("UnityEngine.Animator::get_hasBoundPlayables_Injected(System.IntPtr)", bool, animator_get_has_bound_playables,
              (intptr_t self)) {
    Animator* a = animator(self);
    return a && a->controller && a->enabled && a->game_object && player::active_in_hierarchy(a->game_object);
}
RADICAL_ICALL("UnityEngine.Animator::get_isHuman_Injected(System.IntPtr)", bool, animator_get_is_human, (intptr_t self)) {
    auto* a = animator(self);
    auto* av = a ? fast_object_cast<Avatar>(a->avatar()) : nullptr;
    return av && av->data.is_human();
}
RADICAL_ICALL("UnityEngine.Animator::get_isOptimizable_Injected(System.IntPtr)", bool, animator_get_is_optimizable,
              (intptr_t)) {
    return false;
}
RADICAL_ICALL("UnityEngine.Animator::get_hasTransformHierarchy_Injected(System.IntPtr)", bool,
              animator_get_has_transform_hierarchy, (intptr_t)) {
    return true;
}
RADICAL_ICALL("UnityEngine.Animator::get_supportsOnAnimatorMove_Injected(System.IntPtr)", bool,
              animator_get_supports_on_animator_move, (intptr_t)) {
    return true;
}
RADICAL_ICALL("UnityEngine.Animator::get_hasRootMotion_Injected(System.IntPtr)", bool, animator_get_has_root_motion,
              (intptr_t self)) {
    return anim::has_root_motion(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::get_isRootPositionOrRotationControlledByCurves_Injected(System.IntPtr)", bool,
              animator_get_root_by_curves, (intptr_t)) {
    return false;
}
RADICAL_ICALL("UnityEngine.Animator::get_velocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              animator_get_velocity, (intptr_t self, Vector3* ret)) {
    *ret = anim::velocity(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::get_deltaPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              animator_get_delta_position, (intptr_t self, Vector3* ret)) {
    *ret = anim::delta_position(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::get_deltaRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              animator_get_delta_rotation, (intptr_t self, Quaternion* ret)) {
    *ret = anim::delta_rotation(animator(self));
}
RADICAL_ICALL("UnityEngine.Animator::get_angularVelocity_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              animator_get_angular_velocity, (intptr_t, Vector3* ret)) {
    *ret = {0, 0, 0};
}
RADICAL_ICALL("UnityEngine.Animator::get_rootPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              animator_get_root_position, (intptr_t self, Vector3* ret)) {
    Animator* a = animator(self);
    Transform* t = a && a->game_object ? a->game_object->transform() : nullptr;
    *ret = t ? t->position() : Vector3{0, 0, 0};
}
RADICAL_ICALL("UnityEngine.Animator::get_rootRotation_Injected(System.IntPtr,UnityEngine.Quaternion&)", void,
              animator_get_root_rotation, (intptr_t self, Quaternion* ret)) {
    Animator* a = animator(self);
    Transform* t = a && a->game_object ? a->game_object->transform() : nullptr;
    *ret = t ? t->rotation() : Quaternion{0, 0, 0, 1};
}
RADICAL_ICALL("UnityEngine.Animator::get_avatar_Injected(System.IntPtr)", intptr_t, animator_get_avatar,
              (intptr_t self)) {
    Animator* a = animator(self);
    return managed::return_object(a ? a->avatar() : nullptr);
}
RADICAL_ICALL("UnityEngine.Animator::set_avatar_Injected(System.IntPtr,System.IntPtr)", void, animator_set_avatar,
              (intptr_t self, intptr_t avatar)) {
    if (Animator* a = animator(self)) a->set_avatar(object_from_ptr(avatar));
}
RADICAL_ICALL("UnityEngine.Animator::get_runtimeAnimatorController_Injected(System.IntPtr)", intptr_t,
              animator_get_controller, (intptr_t self)) {
    Animator* a = animator(self);
    return managed::return_object(a ? a->controller : nullptr);
}
RADICAL_ICALL("UnityEngine.Animator::set_runtimeAnimatorController_Injected(System.IntPtr,System.IntPtr)", void,
              animator_set_controller, (intptr_t self, intptr_t ctrl)) {
    Animator* a = animator(self);
    if (!a) return;
    RuntimeAnimatorController* next = object_cast<RuntimeAnimatorController>(ctrl);
    anim::set_controller(a, next);
    if (next) player::note_post_start_prewarm_dirty(a);
}

// --- state machine behaviours ------------------------------------------------------------------

namespace {

Object* animator_behaviour(intptr_t self, Il2CppReflectionType* type) {
    auto ids = anim::behaviour_ids(animator(self), bindings::class_of(type), true);
    return ids.empty() ? nullptr : find_object(ids.front());
}

}  // namespace

RADICAL_ICALL("UnityEngine.Animator::GetBehaviour_Injected(System.IntPtr,System.Type)", intptr_t,
              animator_get_behaviour, (intptr_t self, Il2CppReflectionType* type)) {
    return managed::return_object(animator_behaviour(self, type));
}

RADICAL_DIRECT_CALL1_OBJ("UnityEngine.Animator::GetBehaviour(System.Type)", animator_get_behaviour_direct,
                         animator_behaviour, Il2CppReflectionType*)

RADICAL_ICALL("UnityEngine.Animator::InternalGetBehaviours_Injected(System.IntPtr,System.Type)", Il2CppArray*,
              animator_get_behaviours, (intptr_t self, Il2CppReflectionType* type)) {
    auto ids = anim::behaviour_ids(animator(self), bindings::class_of(type), false);
    Il2CppArray* arr = il2cpp::il2cpp_array_new(managed::classes.scriptable_object, ids.size());
    if (!arr) return nullptr;
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < ids.size(); ++i)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], managed::wrapper_of(find_object(ids[i])));
    return arr;
}

// --- Unity 2020 direct Animator calls -----------------------------------------------------------

namespace {

ManagedSpanWrapper string_span(Il2CppString* s) {
    return s ? ManagedSpanWrapper{il2cpp::il2cpp_string_chars(s), il2cpp::il2cpp_string_length(s)} : ManagedSpanWrapper{};
}

// The direct ABI passes a managed receiver and System.String names, even on struct accessors named
// *_Injected. Keep the remaining arguments (including byrefs) and return type of the Unity 6 implementation.
template <auto F> struct DirectAnimator;
template <class R, class... Args, R (*F)(intptr_t, Args...)> struct DirectAnimator<F> {
    static R call(Il2CppObject* self, Args... args) { return F(managed::cached_ptr(self), args...); }
};
template <auto F> struct NamedAnimator;
template <class R, class... Args, R (*F)(intptr_t, ManagedSpanWrapper*, Args...)> struct NamedAnimator<F> {
    static R call(Il2CppObject* self, Il2CppString* name, Args... args) {
        auto span = string_span(name);
        return F(managed::cached_ptr(self), &span, args...);
    }
};

// Each adapter is a distinct typed entry point, including when profiling is enabled.
template <auto Call> struct AnimatorRegistration : icalls::Registration {
    explicit AnimatorRegistration(const char* name)
        : icalls::Registration(name, reinterpret_cast<void*>(Call), reinterpret_cast<void*>(&icalls::Timed<Call>::call),
                              &icalls::Timed<Call>::counter) {}
};

#define DIRECT(signature, fn) AnimatorRegistration<&DirectAnimator<fn>::call> fn##_direct("UnityEngine.Animator::" signature)
#define NAMED(signature, fn) AnimatorRegistration<&NamedAnimator<fn>::call> fn##_direct("UnityEngine.Animator::" signature)

NAMED("SetFloatString(System.String,System.Single)", animator_set_float_s);
DIRECT("SetFloatID(System.Int32,System.Single)", animator_set_float_id);
NAMED("SetFloatStringDamp(System.String,System.Single,System.Single,System.Single)", animator_set_float_s_damp);
DIRECT("SetFloatIDDamp(System.Int32,System.Single,System.Single,System.Single)", animator_set_float_id_damp);
NAMED("GetFloatString(System.String)", animator_get_float_s);
DIRECT("GetFloatID(System.Int32)", animator_get_float_id);
NAMED("SetBoolString(System.String,System.Boolean)", animator_set_bool_s);
DIRECT("SetBoolID(System.Int32,System.Boolean)", animator_set_bool_id);
NAMED("GetBoolString(System.String)", animator_get_bool_s);
DIRECT("GetBoolID(System.Int32)", animator_get_bool_id);
NAMED("SetIntegerString(System.String,System.Int32)", animator_set_int_s);
DIRECT("SetIntegerID(System.Int32,System.Int32)", animator_set_int_id);
NAMED("GetIntegerString(System.String)", animator_get_int_s);
DIRECT("GetIntegerID(System.Int32)", animator_get_int_id);
NAMED("SetTriggerString(System.String)", animator_set_trigger_s);
DIRECT("SetTriggerID(System.Int32)", animator_set_trigger_id);
NAMED("ResetTriggerString(System.String)", animator_reset_trigger_s);
DIRECT("ResetTriggerID(System.Int32)", animator_reset_trigger_id);
NAMED("IsParameterControlledByCurveString(System.String)", animator_param_by_curve_s);
DIRECT("IsParameterControlledByCurveID(System.Int32)", animator_param_by_curve_id);
DIRECT("get_parameterCount()", animator_get_param_count);
DIRECT("get_parameters()", animator_get_parameters);
DIRECT("Play(System.Int32,System.Int32,System.Single)", animator_play);
DIRECT("PlayInFixedTime(System.Int32,System.Int32,System.Single)", animator_play_fixed);
DIRECT("CrossFade(System.Int32,System.Single,System.Int32,System.Single,System.Single)", animator_cross_fade);
DIRECT("CrossFadeInFixedTime(System.Int32,System.Single,System.Int32,System.Single,System.Single)", animator_cross_fade_fixed);
DIRECT("HasState(System.Int32,System.Int32)", animator_has_state);
DIRECT("IsInTransition(System.Int32)", animator_is_in_transition);
DIRECT("GetAnimatorStateInfo(System.Int32,UnityEngine.StateInfoIndex,UnityEngine.AnimatorStateInfo&)", animator_get_state_info);
DIRECT("GetAnimatorTransitionInfo(System.Int32,UnityEngine.AnimatorTransitionInfo&)", animator_get_transition_info);
DIRECT("GetCurrentAnimatorClipInfo(System.Int32)", animator_get_current_clip_info);
DIRECT("GetNextAnimatorClipInfo(System.Int32)", animator_get_next_clip_info);
DIRECT("GetAnimatorClipInfoCount(System.Int32,System.Boolean)", animator_get_clip_info_count);
DIRECT("GetAnimatorClipInfoInternal(System.Int32,System.Boolean,System.Object)", animator_get_clip_info_internal);
DIRECT("get_layerCount()", animator_get_layer_count);
DIRECT("GetLayerWeight(System.Int32)", animator_get_layer_weight);
DIRECT("SetLayerWeight(System.Int32,System.Single)", animator_set_layer_weight);
NAMED("GetLayerIndex(System.String)", animator_get_layer_index);
DIRECT("Update(System.Single)", animator_update);
DIRECT("EvaluateController(System.Single)", animator_evaluate_controller);
DIRECT("Rebind(System.Boolean)", animator_rebind);
DIRECT("WriteDefaultValues()", animator_write_defaults);
DIRECT("WriteDefaultPose()", animator_write_default_pose);
DIRECT("ApplyBuiltinRootMotion()", animator_apply_builtin_rm);
DIRECT("OnUpdateModeChanged()", animator_on_update_mode_changed);
DIRECT("OnCullingModeChanged()", animator_on_culling_mode_changed);
DIRECT("get_speed()", animator_get_speed);
DIRECT("set_speed(System.Single)", animator_set_speed);
DIRECT("get_playbackTime()", animator_get_playback_time);
DIRECT("set_playbackTime(System.Single)", animator_set_playback_time);
DIRECT("StartPlayback()", animator_start_playback);
DIRECT("StopPlayback()", animator_stop_playback);
DIRECT("StartRecording(System.Int32)", animator_start_recording);
DIRECT("StopRecording()", animator_stop_recording);
DIRECT("get_recorderMode()", animator_get_recorder_mode);
DIRECT("GetRecorderStartTime()", animator_get_recorder_start_time);
DIRECT("GetRecorderStopTime()", animator_get_recorder_stop_time);
DIRECT("get_updateMode()", animator_get_update_mode);
DIRECT("set_updateMode(UnityEngine.AnimatorUpdateMode)", animator_set_update_mode);
DIRECT("get_cullingMode()", animator_get_culling_mode);
DIRECT("set_cullingMode(UnityEngine.AnimatorCullingMode)", animator_set_culling_mode);
DIRECT("get_applyRootMotion()", animator_get_apply_root_motion);
DIRECT("set_applyRootMotion(System.Boolean)", animator_set_apply_root_motion);
DIRECT("get_keepAnimatorControllerStateOnDisable()", animator_get_keep_state);
DIRECT("set_keepAnimatorControllerStateOnDisable(System.Boolean)", animator_set_keep_state);
DIRECT("get_fireEvents()", animator_get_fire_events);
DIRECT("set_fireEvents(System.Boolean)", animator_set_fire_events);
DIRECT("get_logWarnings()", animator_get_log_warnings);
DIRECT("set_logWarnings(System.Boolean)", animator_set_log_warnings);
DIRECT("get_isInitialized()", animator_get_is_initialized);
DIRECT("get_hasBoundPlayables()", animator_get_has_bound_playables);
DIRECT("get_isHuman()", animator_get_is_human);
DIRECT("get_isOptimizable()", animator_get_is_optimizable);
DIRECT("get_hasTransformHierarchy()", animator_get_has_transform_hierarchy);
DIRECT("get_supportsOnAnimatorMove()", animator_get_supports_on_animator_move);
DIRECT("get_hasRootMotion()", animator_get_has_root_motion);
DIRECT("get_isRootPositionOrRotationControlledByCurves()", animator_get_root_by_curves);
DIRECT("get_velocity_Injected(UnityEngine.Vector3&)", animator_get_velocity);
DIRECT("get_deltaPosition_Injected(UnityEngine.Vector3&)", animator_get_delta_position);
DIRECT("get_deltaRotation_Injected(UnityEngine.Quaternion&)", animator_get_delta_rotation);
DIRECT("get_angularVelocity_Injected(UnityEngine.Vector3&)", animator_get_angular_velocity);
DIRECT("get_rootPosition_Injected(UnityEngine.Vector3&)", animator_get_root_position);
DIRECT("get_rootRotation_Injected(UnityEngine.Quaternion&)", animator_get_root_rotation);
DIRECT("InternalGetBehaviours(System.Type)", animator_get_behaviours);

#undef NAMED
#undef DIRECT

}  // namespace

RADICAL_ICALL("UnityEngine.Animator::StringToHash(System.String)", int32_t, animator_string_to_hash_direct,
              (Il2CppString* name)) {
    auto span = string_span(name);
    return animator_string_to_hash(&span);
}

RADICAL_ICALL("UnityEngine.Animator::GetLayerName(System.Int32)", Il2CppString*, animator_get_layer_name_direct,
              (Il2CppObject* self, int32_t layer)) {
    return il2cpp::il2cpp_string_new(anim::layer_name(animator(managed::cached_ptr(self)), layer).c_str());
}

RADICAL_ICALL("UnityEngine.Animator::ResolveHash(System.Int32)", Il2CppString*, animator_resolve_hash_direct,
              (Il2CppObject* self, int32_t hash)) {
    return il2cpp::il2cpp_string_new(anim::resolve_hash(animator(managed::cached_ptr(self)), hash).c_str());
}

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorStateName(System.Int32,System.Boolean)", Il2CppString*,
              animator_get_state_name_direct, (Il2CppObject* self, int32_t layer, bool current)) {
    return il2cpp::il2cpp_string_new(state_name(managed::cached_ptr(self), layer, current).c_str());
}

RADICAL_ICALL("UnityEngine.Animator::get_runtimeAnimatorController()", Il2CppObject*, animator_get_controller_direct,
              (Il2CppObject* self)) {
    auto* a = animator(managed::cached_ptr(self));
    return managed::wrapper_of(a ? a->controller : nullptr);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Animator::set_runtimeAnimatorController(UnityEngine.RuntimeAnimatorController)",
                       animator_set_controller_direct, animator_set_controller)

RADICAL_ICALL("UnityEngine.Animator::get_avatar()", Il2CppObject*, animator_get_avatar_direct, (Il2CppObject* self)) {
    auto* a = animator(managed::cached_ptr(self));
    return managed::wrapper_of(a ? a->avatar() : nullptr);
}

RADICAL_DIRECT_SET_OBJ("UnityEngine.Animator::set_avatar(UnityEngine.Avatar)", animator_set_avatar_direct,
                       animator_set_avatar)

RADICAL_ICALL("UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr(System.Int32)", Il2CppObject*,
              animator_clip_info_to_clip_direct, (int32_t id)) {
    return managed::wrapper_of(find_object(id));
}

// --- Unity 2020 Animator IK / humanoid / pivot icalls -------------------------------------------

RADICAL_ICALL("UnityEngine.Animator::GetBoneTransformInternal(System.Int32)", Il2CppObject*,
              animator_get_bone_transform_internal, (Il2CppObject* self, int32_t id)) {
    return managed::wrapper_of(anim::human_bone(animator(managed::cached_ptr(self)), anim::mono_bone(id)));
}

RADICAL_ICALL("UnityEngine.Animator::GetBoneTransformInternal_Injected(System.IntPtr,System.Int32)", intptr_t,
              animator_get_bone_transform_injected, (intptr_t self, int32_t id)) {
    return managed::return_object(anim::human_bone(animator(self), anim::mono_bone(id)));
}

namespace {
anim::IKGoal* goal(intptr_t self, int32_t id, bool writing = false) {
    auto* rig = anim::human_rig(animator(self));
    return rig && (!writing || rig->in_ik) && unsigned(id) < 4 ? &rig->goals[id] : nullptr;
}
}

RADICAL_ICALL("UnityEngine.Animator::IsInIKPass_Injected(System.IntPtr)", bool, animator_is_in_ik_pass, (intptr_t self)) {
    auto* rig = anim::human_rig(animator(self));
    return rig && rig->in_ik;
}

RADICAL_ICALL("UnityEngine.Animator::get_humanScale_Injected(System.IntPtr)", float, animator_human_scale, (intptr_t self)) {
    auto* rig = anim::human_rig(animator(self));
    return rig ? rig->avatar->data.scale : 1.f;
}

RADICAL_ICALL("UnityEngine.Animator::SetGoalPosition_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,UnityEngine.Vector3&)",
              void, animator_set_goal_position, (intptr_t self, int32_t id, Vector3* v)) {
    if (auto* g = goal(self, id, true); g && v && anim::finite_vector(*v)) g->position = *v;
}

RADICAL_ICALL("UnityEngine.Animator::GetGoalPosition_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,UnityEngine.Vector3&)",
              void, animator_get_goal_position, (intptr_t self, int32_t id, Vector3* v)) {
    auto* g = goal(self, id);
    if (v) *v = g ? g->position : Vector3{};
}

RADICAL_ICALL("UnityEngine.Animator::SetGoalRotation_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,UnityEngine.Quaternion&)",
              void, animator_set_goal_rotation, (intptr_t self, int32_t id, Quaternion* q)) {
    if (auto* g = goal(self, id, true); g && q && anim::finite_rotation(*q)) g->rotation = *q;
}

RADICAL_ICALL("UnityEngine.Animator::GetGoalRotation_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,UnityEngine.Quaternion&)",
              void, animator_get_goal_rotation, (intptr_t self, int32_t id, Quaternion* q)) {
    auto* g = goal(self, id);
    if (q) *q = g ? g->rotation : Quaternion{0, 0, 0, 1};
}

RADICAL_ICALL("UnityEngine.Animator::SetGoalWeightPosition_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,System.Single)",
              void, animator_set_goal_weight_position, (intptr_t self, int32_t id, float w)) {
    if (auto* g = goal(self, id, true); g && std::isfinite(w)) g->position_weight = w;
}

RADICAL_ICALL("UnityEngine.Animator::GetGoalWeightPosition_Injected(System.IntPtr,UnityEngine.AvatarIKGoal)",
              float, animator_get_goal_weight_position, (intptr_t self, int32_t id)) {
    auto* g = goal(self, id);
    return g ? g->position_weight : 0.f;
}

RADICAL_ICALL("UnityEngine.Animator::SetGoalWeightRotation_Injected(System.IntPtr,UnityEngine.AvatarIKGoal,System.Single)",
              void, animator_set_goal_weight_rotation, (intptr_t self, int32_t id, float w)) {
    if (auto* g = goal(self, id, true); g && std::isfinite(w)) g->rotation_weight = w;
}

RADICAL_ICALL("UnityEngine.Animator::GetGoalWeightRotation_Injected(System.IntPtr,UnityEngine.AvatarIKGoal)",
              float, animator_get_goal_weight_rotation, (intptr_t self, int32_t id)) {
    auto* g = goal(self, id);
    return g ? g->rotation_weight : 0.f;
}

RADICAL_ICALL("UnityEngine.Animator::SetLookAtPositionInternal_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              animator_set_look_at_position, (intptr_t self, Vector3* v)) {
    if (auto* r = anim::human_rig(animator(self)); r && r->in_ik && v && anim::finite_vector(*v)) r->look.position = *v;
}

RADICAL_ICALL("UnityEngine.Animator::SetLookAtWeightInternal_Injected(System.IntPtr,System.Single,System.Single,System.Single,System.Single,System.Single)",
              void, animator_set_look_at_weight, (intptr_t self, float w, float body, float head, float eyes, float clamp)) {
    if (!std::isfinite(w) || !std::isfinite(body) || !std::isfinite(head) || !std::isfinite(eyes) ||
        !std::isfinite(clamp)) return;
    if (auto* r = anim::human_rig(animator(self)); r && r->in_ik)
        r->look = {r->look.position, w, body, head, eyes, clamp};
}

namespace {
#define DIRECT(signature, fn) AnimatorRegistration<&DirectAnimator<fn>::call> fn##_direct("UnityEngine.Animator::" signature)
DIRECT("get_humanScale()", animator_human_scale);
DIRECT("IsInIKPass()", animator_is_in_ik_pass);
DIRECT("SetGoalPosition_Injected(UnityEngine.AvatarIKGoal,UnityEngine.Vector3&)", animator_set_goal_position);
DIRECT("GetGoalPosition_Injected(UnityEngine.AvatarIKGoal,UnityEngine.Vector3&)", animator_get_goal_position);
DIRECT("SetGoalRotation_Injected(UnityEngine.AvatarIKGoal,UnityEngine.Quaternion&)", animator_set_goal_rotation);
DIRECT("GetGoalRotation_Injected(UnityEngine.AvatarIKGoal,UnityEngine.Quaternion&)", animator_get_goal_rotation);
DIRECT("SetGoalWeightPosition(UnityEngine.AvatarIKGoal,System.Single)", animator_set_goal_weight_position);
DIRECT("GetGoalWeightPosition(UnityEngine.AvatarIKGoal)", animator_get_goal_weight_position);
DIRECT("SetGoalWeightRotation(UnityEngine.AvatarIKGoal,System.Single)", animator_set_goal_weight_rotation);
DIRECT("GetGoalWeightRotation(UnityEngine.AvatarIKGoal)", animator_get_goal_weight_rotation);
DIRECT("SetLookAtPositionInternal_Injected(UnityEngine.Vector3&)", animator_set_look_at_position);
DIRECT("SetLookAtWeightInternal(System.Single,System.Single,System.Single,System.Single,System.Single)", animator_set_look_at_weight);
#undef DIRECT
}

RADICAL_ICALL("UnityEngine.Avatar::get_isValid_Injected(System.IntPtr)", bool, avatar_valid, (intptr_t self)) {
    auto* av = object_cast<Avatar>(self);
    return av && !av->data.skeleton.nodes.empty();
}
RADICAL_ICALL("UnityEngine.Avatar::get_isHuman_Injected(System.IntPtr)", bool, avatar_human, (intptr_t self)) {
    auto* av = object_cast<Avatar>(self);
    return av && av->data.is_human();
}
RADICAL_ICALL("UnityEngine.Avatar::get_isValid()", bool, avatar_valid_direct, (Il2CppObject* self)) {
    return avatar_valid(managed::cached_ptr(self));
}
RADICAL_ICALL("UnityEngine.Avatar::get_isHuman()", bool, avatar_human_direct, (Il2CppObject* self)) {
    return avatar_human(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.Animator::get_pivotPosition_Injected(UnityEngine.Vector3&)", void,
              animator_get_pivot_position, (Il2CppObject* self, Vector3* ret)) {
    if (!ret) return;
    Animator* a = animator(managed::cached_ptr(self));
    Transform* t = a && a->game_object ? a->game_object->transform() : nullptr;
    *ret = t ? t->position() : Vector3{0, 0, 0};
}

// --- Avatar / AvatarMask / HumanTrait -----------------------------------------------------------

namespace {

// UnityEngine.HumanDescription layout matching dn2cpp's t_UnityEngine_HumanDescription on 32-bit and 64-bit.
struct ManagedHumanDescription {
    Il2CppArray* human;
    Il2CppArray* skeleton;
    float arm_twist;
    float forearm_twist;
    float upper_leg_twist;
    float leg_twist;
    float arm_stretch;
    float leg_stretch;
    float feet_spacing;
    float global_scale;
    Il2CppString* root_motion_bone_name;
    uint8_t has_translation_dof;
    uint8_t has_extra_root;
    uint8_t skeleton_has_parents;
};
static_assert(sizeof(ManagedHumanDescription) == (sizeof(void*) == 8 ? 64 : 48),
              "UnityEngine.HumanDescription layout");

}  // namespace

RADICAL_ICALL("UnityEngine.Avatar::get_humanDescription_Injected(System.IntPtr,UnityEngine.HumanDescription&)", void,
              avatar_get_human_description, (intptr_t self, ManagedHumanDescription* ret)) {
    if (!ret) return;
    std::memset(ret, 0, sizeof *ret);
    if (Il2CppClass* k = managed::find_class("UnityEngine", "HumanBone"))
        ret->human = il2cpp::il2cpp_array_new(k, 0);
    if (Il2CppClass* k = managed::find_class("UnityEngine", "SkeletonBone"))
        ret->skeleton = il2cpp::il2cpp_array_new(k, 0);
    const auto* avatar = object_cast<Avatar>(self);
    const auto* d = avatar ? &avatar->data : nullptr;
    ret->arm_twist = d ? d->arm_twist : .5f;
    ret->forearm_twist = d ? d->forearm_twist : .5f;
    ret->upper_leg_twist = d ? d->upper_leg_twist : .5f;
    ret->leg_twist = d ? d->leg_twist : .5f;
    ret->arm_stretch = d ? d->arm_stretch : .05f;
    ret->leg_stretch = d ? d->leg_stretch : .05f;
    ret->feet_spacing = d ? d->feet_spacing : 0.f;
    ret->has_translation_dof = d && d->tdof;
    ret->global_scale = 1.0f;
    if (il2cpp::il2cpp_string_new) ret->root_motion_bone_name = il2cpp::il2cpp_string_new("");
}

RADICAL_ICALL("UnityEngine.Avatar::get_humanDescription_Injected(UnityEngine.HumanDescription&)", void,
              avatar_get_human_description_direct, (Il2CppObject* self, ManagedHumanDescription* ret)) {
    avatar_get_human_description(managed::cached_ptr(self), ret);
}

RADICAL_ICALL("UnityEngine.AvatarMask::Internal_Create(UnityEngine.AvatarMask)", void,
              avatar_mask_create, (Il2CppObject* self)) {
    managed::bind_wrapper(new AvatarMask(), self);
}

RADICAL_ICALL("UnityEngine.AvatarMask::get_transformCount_Injected(System.IntPtr)", int32_t, avatar_mask_count,
              (intptr_t self)) {
    auto* m = object_cast<AvatarMask>(self);
    return m ? int32_t(m->elements.size()) : 0;
}

RADICAL_ICALL("UnityEngine.AvatarMask::GetTransformPath_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, avatar_mask_path, (intptr_t self, int32_t index, ManagedSpanWrapper* ret)) {
    auto* m = object_cast<AvatarMask>(self);
    managed::set_out_string(ret, m && size_t(index) < m->elements.size() ? m->elements[index].path.c_str() : "");
}

RADICAL_ICALL("UnityEngine.AvatarMask::GetTransformWeight_Injected(System.IntPtr,System.Int32)", float,
              avatar_mask_weight, (intptr_t self, int32_t index)) {
    auto* m = object_cast<AvatarMask>(self);
    return m && size_t(index) < m->elements.size() ? m->elements[index].weight : 0.f;
}

RADICAL_ICALL("UnityEngine.AvatarMask::SetHumanoidBodyPartActive_Injected(System.IntPtr,UnityEngine.AvatarMaskBodyPart,System.Boolean)",
              void, avatar_mask_set_active, (intptr_t self, int32_t index, bool active)) {
    auto* m = object_cast<AvatarMask>(self);
    if (!m || unsigned(index) >= 13) return;
    m->mask.resize(13, 1);
    m->mask[index] = active;
}

RADICAL_ICALL("UnityEngine.AvatarMask::SetHumanoidBodyPartActive(UnityEngine.AvatarMaskBodyPart,System.Boolean)",
              void, avatar_mask_set_active_direct, (Il2CppObject* self, int32_t index, bool active)) {
    avatar_mask_set_active(managed::cached_ptr(self), index, active);
}

RADICAL_ICALL("UnityEngine.AvatarMask::get_transformCount()", int32_t, avatar_mask_get_transform_count,
              (Il2CppObject* self)) {
    return avatar_mask_count(managed::cached_ptr(self));
}

RADICAL_ICALL("UnityEngine.AvatarMask::GetTransformPath(System.Int32)", Il2CppString*,
              avatar_mask_get_transform_path, (Il2CppObject* self, int32_t index)) {
    auto* m = object_cast<AvatarMask>(managed::cached_ptr(self));
    const char* path = m && size_t(index) < m->elements.size() ? m->elements[index].path.c_str() : "";
    return il2cpp::il2cpp_string_new ? il2cpp::il2cpp_string_new(path) : nullptr;
}

RADICAL_ICALL("UnityEngine.AvatarMask::GetTransformWeight(System.Int32)", float,
              avatar_mask_get_transform_weight, (Il2CppObject* self, int32_t index)) {
    return avatar_mask_weight(managed::cached_ptr(self), index);
}

RADICAL_ICALL("UnityEngine.AvatarMask::GetHumanoidBodyPartActive_Injected(System.IntPtr,UnityEngine.AvatarMaskBodyPart)",
              bool, avatar_mask_active, (intptr_t self, int32_t index)) {
    auto* m = object_cast<AvatarMask>(self);
    return m && !m->destroyed && !m->destroying && unsigned(index) < 13 &&
           (m->mask.empty() || (size_t(index) < m->mask.size() && m->mask[index]));
}

RADICAL_ICALL("UnityEngine.AvatarMask::GetHumanoidBodyPartActive(UnityEngine.AvatarMaskBodyPart)", bool,
              avatar_mask_get_humanoid_body_part_active, (Il2CppObject* self, int32_t index)) {
    return avatar_mask_active(managed::cached_ptr(self), index);
}

RADICAL_ICALL("UnityEngine.HumanTrait::GetBoneIndexFromMono(System.Int32)", int32_t,
              human_trait_get_bone_index_from_mono, (int32_t human_id)) {
    return anim::native_bone(human_id);
}

RADICAL_ICALL("UnityEngine.HumanTrait::GetBoneIndexToMono(System.Int32)", int32_t,
              human_trait_bone_to_mono, (int32_t id)) { return anim::mono_bone(id); }
RADICAL_ICALL("UnityEngine.HumanTrait::get_BoneCount()", int32_t, human_trait_bone_count, ()) { return 55; }
RADICAL_ICALL("UnityEngine.HumanTrait::get_MuscleCount()", int32_t, human_trait_muscle_count, ()) { return 95; }

// --- AnimationClip ------------------------------------------------------------------------------

namespace {

AnimationClip* clip(intptr_t self) { return object_cast<AnimationClip>(self); }

struct AnimationEventBlittable {
    float time;
    intptr_t function_name;
    intptr_t string_param;
    intptr_t object_param;
    float float_param;
    int32_t int_param;
    int32_t message_options;
    int32_t source;
    intptr_t state_sender;
    anim::StateInfo state_info;
    ManagedClipInfo clip_info;
};
static_assert(sizeof(AnimationEventBlittable) == 56 + 6 * sizeof(void*),
              "UnityEngine.AnimationEventBlittable layout");

std::string gchandle_to_utf8(intptr_t handle) {
    if (!handle) return {};
    Il2CppObject* obj = il2cpp::il2cpp_gchandle_get_target(reinterpret_cast<void*>(handle));
    return obj ? managed::to_utf8(reinterpret_cast<Il2CppString*>(obj)) : std::string{};
}

int32_t gchandle_to_object_id(intptr_t handle) {
    if (!handle) return 0;
    Il2CppObject* obj = il2cpp::il2cpp_gchandle_get_target(reinterpret_cast<void*>(handle));
    if (!obj) return 0;
    Object* native = object_from_ptr(managed::cached_ptr(obj));
    return (native && !native->destroying) ? native->instance_id : 0;
}

anim::Event event_from_blittable(const AnimationEventBlittable& b) {
    anim::Event e;
    e.time = b.time;
    e.function = gchandle_to_utf8(b.function_name);
    e.string_param = gchandle_to_utf8(b.string_param);
    e.object_instance_id = gchandle_to_object_id(b.object_param);
    e.float_param = b.float_param;
    e.int_param = b.int_param;
    e.message_options = b.message_options;
    return e;
}

anim::Event event_from_managed(Il2CppObject* obj) {
    anim::Event e;
    if (!obj) return e;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(obj);
    if (k && std::strcmp(il2cpp::il2cpp_class_get_name(k), "AnimationEventBlittable") == 0) {
        AnimationEventBlittable b{};
        std::memcpy(&b, reinterpret_cast<const uint8_t*>(obj) + managed::object_header_size(), sizeof(b));
        return event_from_blittable(b);
    }
    managed::instance_field(obj, "m_Time", &e.time);
    Il2CppString* fn = nullptr;
    if (managed::instance_field(obj, "m_FunctionName", &fn) && fn) e.function = managed::to_utf8(fn);
    Il2CppString* sp = nullptr;
    if (managed::instance_field(obj, "m_StringParameter", &sp) && sp) e.string_param = managed::to_utf8(sp);
    Il2CppObject* op = nullptr;
    if (managed::instance_field(obj, "m_ObjectReferenceParameter", &op) && op) {
        if (Object* native = object_from_ptr(managed::cached_ptr(op)); native && !native->destroying)
            e.object_instance_id = native->instance_id;
    }
    managed::instance_field(obj, "m_FloatParameter", &e.float_param);
    managed::instance_field(obj, "m_IntParameter", &e.int_param);
    managed::instance_field(obj, "m_MessageOptions", &e.message_options);
    return e;
}

void resolve_curve_type(Il2CppReflectionType* type, int32_t& out_type_id, Il2CppClass*& out_script_class) {
    out_type_id = 0;
    out_script_class = nullptr;
    Il2CppClass* k = bindings::class_of(type);
    if (!k) return;
    if (managed::classes.mono_behaviour && managed::is_subclass(k, managed::classes.mono_behaviour)) {
        out_type_id = int32_t(ClassID::MonoBehaviour);
        out_script_class = k;
        return;
    }
    const char* name = il2cpp::il2cpp_class_get_name(k);
    if (!name) return;
    if (std::strcmp(name, "GameObject") == 0) out_type_id = int32_t(ClassID::GameObject);
    else if (std::strcmp(name, "Transform") == 0) out_type_id = int32_t(ClassID::Transform);
    else if (std::strcmp(name, "RectTransform") == 0) out_type_id = int32_t(ClassID::RectTransform);
    else if (std::strcmp(name, "Camera") == 0) out_type_id = int32_t(ClassID::Camera);
    else if (std::strcmp(name, "SpriteRenderer") == 0) out_type_id = int32_t(ClassID::SpriteRenderer);
    else if (std::strcmp(name, "MeshRenderer") == 0) out_type_id = int32_t(ClassID::MeshRenderer);
    else if (std::strcmp(name, "SkinnedMeshRenderer") == 0) out_type_id = int32_t(ClassID::SkinnedMeshRenderer);
    else if (std::strcmp(name, "Renderer") == 0) out_type_id = int32_t(ClassID::Renderer);
    else if (std::strcmp(name, "CanvasGroup") == 0) out_type_id = 225;
    else if (std::strcmp(name, "SpriteMask") == 0) out_type_id = 331;
    else if (std::strcmp(name, "LineRenderer") == 0) out_type_id = 120;
    else if (std::strcmp(name, "TrailRenderer") == 0) out_type_id = 96;
    else if (std::strcmp(name, "Tilemap") == 0) out_type_id = int32_t(ClassID::Tilemap);
    else if (std::strcmp(name, "Light") == 0) out_type_id = 108;
    else if (std::strcmp(name, "Animator") == 0) out_type_id = int32_t(ClassID::Animator);
    else if (std::strcmp(name, "Animation") == 0) out_type_id = int32_t(ClassID::Animation);
    else if (std::strcmp(name, "AudioSource") == 0) out_type_id = int32_t(ClassID::AudioSource);
    else if (std::strcmp(name, "ParticleSystem") == 0) out_type_id = 198;
    else if (std::strcmp(name, "BoxCollider2D") == 0) out_type_id = 61;
    else if (std::strcmp(name, "CircleCollider2D") == 0) out_type_id = 58;
    else if (std::strcmp(name, "Behaviour") == 0) out_type_id = int32_t(ClassID::Behaviour);
    else if (std::strcmp(name, "Component") == 0) out_type_id = int32_t(ClassID::Component);
    else {
        out_type_id = int32_t(ClassID::MonoBehaviour);
        out_script_class = k;
    }
}

}  // namespace

RADICAL_ICALL("UnityEngine.AnimationClip::Internal_CreateAnimationClip(UnityEngine.AnimationClip)", void,
              animation_clip_create, (Il2CppObject* self)) {
    auto* c = new AnimationClip();
    c->length = 1.0f;
    c->sample_rate = 60.0f;
    c->runtime_created = true;
    managed::bind_wrapper(c, self);
}

RADICAL_ICALL("UnityEngine.AnimationClip::SampleAnimation_Injected(System.IntPtr,System.IntPtr,System.Single,UnityEngine.WrapMode)",
              void, animation_clip_sample_animation, (intptr_t go_ptr, intptr_t clip_ptr, float time, int32_t wrap)) {
    auto* go = object_cast<GameObject>(go_ptr);
    AnimationClip* c = clip(clip_ptr);
    if (go && c) c->sample_animation(go, time, wrap);
}
RADICAL_ICALL("UnityEngine.AnimationClip::SampleAnimation(UnityEngine.GameObject,UnityEngine.AnimationClip,System.Single,UnityEngine.WrapMode)",
              void, animation_clip_sample_animation_direct,
              (Il2CppObject* go, Il2CppObject* c, float time, int32_t wrap)) {
    animation_clip_sample_animation(managed::cached_ptr(go), managed::cached_ptr(c), time, wrap);
}

RADICAL_ICALL("UnityEngine.AnimationClip::SetCurve_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Type,UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr)",
              void, animation_clip_set_curve,
              (intptr_t self, ManagedSpanWrapper* rel_path, Il2CppReflectionType* type, ManagedSpanWrapper* prop,
               intptr_t curve_ptr)) {
    AnimationClip* c = clip(self);
    if (!c) return;
    int32_t type_id = 0;
    Il2CppClass* script_class = nullptr;
    resolve_curve_type(type, type_id, script_class);
    std::shared_ptr<NativeAnimationCurve> held = curve_ptr ? acquire_animation_curve(curve_ptr) : nullptr;
    c->set_curve(managed::to_utf8(rel_path), type_id, script_class, managed::to_utf8(prop), held.get());
}
RADICAL_ICALL("UnityEngine.AnimationClip::SetCurve(System.String,System.Type,System.String,UnityEngine.AnimationCurve)",
              void, animation_clip_set_curve_direct,
              (Il2CppObject* self, Il2CppString* rel_path, Il2CppReflectionType* type, Il2CppString* prop,
               Il2CppObject* curve_obj)) {
    intptr_t curve_ptr = 0;
    if (curve_obj) managed::instance_field(curve_obj, "m_Ptr", &curve_ptr);
    auto rp = string_span(rel_path);
    auto pp = string_span(prop);
    animation_clip_set_curve(managed::cached_ptr(self), &rp, type, &pp, curve_ptr);
}

RADICAL_ICALL("UnityEngine.AnimationClip::ClearCurves_Injected(System.IntPtr)", void, animation_clip_clear_curves,
              (intptr_t self)) {
    if (AnimationClip* c = clip(self)) c->clear_curves();
}
RADICAL_DIRECT_VOID0("UnityEngine.AnimationClip::ClearCurves()", animation_clip_clear_curves_direct,
                     animation_clip_clear_curves)

RADICAL_ICALL("UnityEngine.AnimationClip::EnsureQuaternionContinuity_Injected(System.IntPtr)", void,
              animation_clip_ensure_quat_cont, (intptr_t self)) {
    if (AnimationClip* c = clip(self)) c->ensure_quaternion_continuity();
}
RADICAL_DIRECT_VOID0("UnityEngine.AnimationClip::EnsureQuaternionContinuity()",
                     animation_clip_ensure_quat_cont_direct, animation_clip_ensure_quat_cont)

RADICAL_ICALL("UnityEngine.AnimationClip::get_length_Injected(System.IntPtr)", float, animation_clip_get_length,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c ? c->length : 0.0f;
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_length()", float, animation_clip_get_length_direct,
                   animation_clip_get_length)
RADICAL_ICALL("UnityEngine.AnimationClip::get_startTime_Injected(System.IntPtr)", float, animation_clip_get_start_time,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (!c) return 0.0f;
    return c->data ? c->data->start : c->start_time;
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_startTime()", float, animation_clip_get_start_time_direct,
                   animation_clip_get_start_time)
RADICAL_ICALL("UnityEngine.AnimationClip::get_stopTime_Injected(System.IntPtr)", float, animation_clip_get_stop_time,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (!c) return 0.0f;
    if (c->data) return c->data->stop;
    return c->source ? c->stop_time : c->length;
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_stopTime()", float, animation_clip_get_stop_time_direct,
                   animation_clip_get_stop_time)
RADICAL_ICALL("UnityEngine.AnimationClip::get_frameRate_Injected(System.IntPtr)", float, animation_clip_get_frame_rate,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c ? c->sample_rate : 60.0f;
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_frameRate()", float, animation_clip_get_frame_rate_direct,
                   animation_clip_get_frame_rate)
RADICAL_ICALL("UnityEngine.AnimationClip::set_frameRate_Injected(System.IntPtr,System.Single)", void,
              animation_clip_set_frame_rate, (intptr_t self, float fps)) {
    if (AnimationClip* c = clip(self)) c->sample_rate = fps;
}
RADICAL_DIRECT_SET("UnityEngine.AnimationClip::set_frameRate(System.Single)", animation_clip_set_frame_rate_direct,
                   animation_clip_set_frame_rate, float)
// Motion.isLooping: an AnimationClip's Loop Time (m_MuscleClip.m_LoopTime). Timeline's AnimationPlayableAsset reads it
// for its clip caps, Rubinite's AnimatorTimelineFix to wrap its own clock.
RADICAL_ICALL("UnityEngine.Motion::get_isLooping_Injected(System.IntPtr)", bool, motion_get_is_looping, (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->loop_time;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_legacy_Injected(System.IntPtr)", bool, animation_clip_get_legacy,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->legacy;
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_legacy()", bool, animation_clip_get_legacy_direct,
                   animation_clip_get_legacy)
RADICAL_ICALL("UnityEngine.AnimationClip::set_legacy_Injected(System.IntPtr,System.Boolean)", void,
              animation_clip_set_legacy, (intptr_t self, bool v)) {
    if (AnimationClip* c = clip(self)) c->legacy = v;
}
RADICAL_DIRECT_SET("UnityEngine.AnimationClip::set_legacy(System.Boolean)", animation_clip_set_legacy_direct,
                   animation_clip_set_legacy, bool)
RADICAL_ICALL("UnityEngine.AnimationClip::get_empty_Injected(System.IntPtr)", bool, animation_clip_get_empty,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (!c) return true;
    const auto& d = c->ensure_bindings();
    return !d || (d->bindings.empty() && (!c->legacy || d->events.empty()));
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_empty()", bool, animation_clip_get_empty_direct,
                   animation_clip_get_empty)
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasGenericRootTransform_Injected(System.IntPtr)", bool,
              animation_clip_has_generic_root, (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (!c || c->legacy) return false;
    const auto& d = c->ensure_bindings();
    return d && d->has_root_curve;
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_hasGenericRootTransform()", bool,
                   animation_clip_has_generic_root_direct, animation_clip_has_generic_root)
namespace {
bool has_human_curves(AnimationClip* c, uint32_t first, uint32_t end) {
    if (!c || c->legacy) return false;
    const auto& d = c->ensure_bindings();
    if (!d) return false;
    if (first == 7 && d->extracted_root_curves && !d->bindings.empty()) return true;
    for (const auto& b : d->bindings)
        if (b.type_id == int32_t(ClassID::Animator) && b.custom_type == anim::kCustomAnimatorMuscle &&
            first <= b.attribute && b.attribute < end) return true;
    return false;
}
}

RADICAL_ICALL("UnityEngine.AnimationClip::get_hasRootCurves_Injected(System.IntPtr)", bool, animation_clip_has_root_curves,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (!c || c->legacy) return false;
    const auto& d = c->ensure_bindings();
    return d && (d->has_root_curve || has_human_curves(c, 7, 14));
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_hasRootCurves()", bool, animation_clip_has_root_curves_direct,
                   animation_clip_has_root_curves)
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasMotionCurves_Injected(System.IntPtr)", bool,
              animation_clip_has_motion_curves, (intptr_t self)) {
    return has_human_curves(clip(self), 0, 7);
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_hasMotionCurves()", bool, animation_clip_has_motion_curves_direct,
                   animation_clip_has_motion_curves)
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasRootMotion_Injected(System.IntPtr)", bool, animation_clip_has_root_motion,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (!c || c->legacy) return false;
    const auto& d = c->ensure_bindings();
    return d && (d->has_root_curve || has_human_curves(c, 0, 14));
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_hasRootMotion()", bool, animation_clip_has_root_motion_direct,
                   animation_clip_has_root_motion)
RADICAL_ICALL("UnityEngine.AnimationClip::get_humanMotion_Injected(System.IntPtr)", bool, animation_clip_human_motion,
              (intptr_t self)) {
    return has_human_curves(clip(self), 7, anim::HumanRig::channels);
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_humanMotion()", bool, animation_clip_human_motion_direct,
                   animation_clip_human_motion)
RADICAL_ICALL("UnityEngine.AnimationClip::get_wrapMode_Injected(System.IntPtr)", int32_t, animation_clip_get_wrap_mode,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    if (c && (c->legacy || c->runtime_created || c->wrap_mode_override)) return c->wrap_mode;
    return c && c->loop_time ? 2 : 0;  // WrapMode.Loop / Default
}
RADICAL_DIRECT_GET("UnityEngine.AnimationClip::get_wrapMode()", int32_t, animation_clip_get_wrap_mode_direct,
                   animation_clip_get_wrap_mode)
RADICAL_ICALL("UnityEngine.AnimationClip::set_wrapMode_Injected(System.IntPtr,UnityEngine.WrapMode)", void,
              animation_clip_set_wrap_mode, (intptr_t self, int32_t mode)) {
    if (AnimationClip* c = clip(self)) {
        c->wrap_mode = mode;
        c->wrap_mode_override = true;
    }
}
RADICAL_DIRECT_SET("UnityEngine.AnimationClip::set_wrapMode(UnityEngine.WrapMode)", animation_clip_set_wrap_mode_direct,
                   animation_clip_set_wrap_mode, int32_t)

RADICAL_ICALL("UnityEngine.AnimationClip::get_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              animation_clip_get_local_bounds, (intptr_t self, bindings::Bounds* ret)) {
    AnimationClip* c = clip(self);
    if (ret) *ret = c ? bindings::Bounds{c->local_bounds_center, c->local_bounds_extents} : bindings::Bounds{};
}
RADICAL_ICALL("UnityEngine.AnimationClip::set_localBounds_Injected(System.IntPtr,UnityEngine.Bounds&)", void,
              animation_clip_set_local_bounds, (intptr_t self, bindings::Bounds* value)) {
    if (AnimationClip* c = clip(self); c && value) {
        c->local_bounds_center = value->center;
        c->local_bounds_extents = value->extents;
    }
}

RADICAL_ICALL("UnityEngine.AnimationClip::AddEventInternal_Injected(System.IntPtr,System.Object)", void,
              animation_clip_add_event, (intptr_t self, Il2CppObject* evt)) {
    AnimationClip* c = clip(self);
    if (!c || !evt) return;
    c->add_event(event_from_managed(evt));
}
RADICAL_DIRECT_VOID1("UnityEngine.AnimationClip::AddEventInternal(System.Object)", animation_clip_add_event_direct,
                     animation_clip_add_event, Il2CppObject*)

RADICAL_ICALL("UnityEngine.AnimationClip::SetEventsInternal_Injected(System.IntPtr,System.Void*,System.Int32)", void,
              animation_clip_set_events, (intptr_t self, const void* data, int32_t length)) {
    AnimationClip* c = clip(self);
    if (!c) return;
    std::vector<anim::Event> evs;
    if (data && length > 0) {
        const auto* arr = static_cast<const AnimationEventBlittable*>(data);
        evs.reserve(size_t(length));
        for (int32_t i = 0; i < length; ++i) evs.push_back(event_from_blittable(arr[i]));
    }
    c->set_events(std::move(evs));
}

RADICAL_ICALL("UnityEngine.AnimationClip::GetEventsInternal_Injected(System.IntPtr,System.IntPtr&,System.Int32&)", void,
              animation_clip_get_events, (intptr_t self, intptr_t* out_values, int32_t* out_size)) {
    if (out_values) *out_values = 0;
    if (out_size) *out_size = 0;
    AnimationClip* c = clip(self);
    if (!c || !out_values || !out_size) return;
    const auto& d = c->ensure_bindings();
    if (!d || d->events.empty()) return;
    const auto& evs = d->events;
    auto* buf = new AnimationEventBlittable[evs.size()]();
    for (size_t i = 0; i < evs.size(); ++i) {
        const anim::Event& e = evs[i];
        buf[i].time = e.time;
        if (!e.function.empty()) {
            Il2CppString* s = il2cpp::il2cpp_string_new(e.function.c_str());
            buf[i].function_name = reinterpret_cast<intptr_t>(il2cpp::il2cpp_gchandle_new(reinterpret_cast<Il2CppObject*>(s), false));
        }
        if (!e.string_param.empty()) {
            Il2CppString* s = il2cpp::il2cpp_string_new(e.string_param.c_str());
            buf[i].string_param = reinterpret_cast<intptr_t>(il2cpp::il2cpp_gchandle_new(reinterpret_cast<Il2CppObject*>(s), false));
        }
        Object* obj = nullptr;
        if (e.object_instance_id != 0) obj = find_object(e.object_instance_id);
        else obj = d->resolve(e.object_file_id, e.object_path_id);
        if (obj && !obj->destroying) {
            if (Il2CppObject* w = managed::wrapper_of(obj))
                buf[i].object_param = reinterpret_cast<intptr_t>(il2cpp::il2cpp_gchandle_new(w, false));
        }
        buf[i].float_param = e.float_param;
        buf[i].int_param = e.int_param;
        buf[i].message_options = e.message_options;
    }
    *out_values = reinterpret_cast<intptr_t>(buf);
    *out_size = int32_t(evs.size());
}

RADICAL_ICALL("UnityEngine.AnimationEventBlittable::FreeEventsInternal(System.IntPtr)", void,
              animation_event_blittable_free, (intptr_t value)) {
    delete[] reinterpret_cast<AnimationEventBlittable*>(value);
}

RADICAL_DIRECT_GET("UnityEngine.Motion::get_isLooping()", bool, motion_get_is_looping_direct, motion_get_is_looping)

// --- controllers --------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.RuntimeAnimatorController::get_animationClips_Injected(System.IntPtr)", Il2CppArray*,
              runtime_controller_get_clips, (intptr_t self)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    static Il2CppClass* k = managed::find_class("UnityEngine", "AnimationClip");
    if (!k) return nullptr;
    std::vector<AnimationClip*> clips = c ? c->all_clips() : std::vector<AnimationClip*>{};
    Il2CppArray* arr = il2cpp::il2cpp_array_new(k, clips.size());
    auto** slots = static_cast<Il2CppObject**>(managed::array_data(arr));
    for (size_t i = 0; i < clips.size(); i++)
        managed::store_ref(reinterpret_cast<Il2CppObject*>(arr), &slots[i], managed::wrapper_of(clips[i]));
    return arr;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::get_runtimeAnimatorController_Injected(System.IntPtr)", intptr_t,
              override_controller_get_controller, (intptr_t self)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    return managed::return_object(c ? c->base_controller : nullptr);
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::set_runtimeAnimatorController_Injected(System.IntPtr,System.IntPtr)",
              void, override_controller_set_controller, (intptr_t self, intptr_t base)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    if (!c || c->data) return;
    auto* b = object_cast<RuntimeAnimatorController>(base);
    c->base_controller = b != c ? b : nullptr;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::get_overridesCount_Injected(System.IntPtr)", int32_t,
              override_controller_get_overrides_count, (intptr_t self)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    const RuntimeAnimatorController* base = c ? c->base_controller : nullptr;
    return base ? int32_t(base->all_clips().size()) : 0;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::GetOriginalClip_Injected(System.IntPtr,System.Int32)", intptr_t,
              override_controller_get_original_clip, (intptr_t self, int32_t index)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    const RuntimeAnimatorController* base = c ? c->base_controller : nullptr;
    if (!base || index < 0) return 0;
    std::vector<AnimationClip*> clips = base->all_clips();
    return size_t(index) < clips.size() ? managed::return_object(clips[size_t(index)]) : 0;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::GetOverrideClip_Injected(System.IntPtr,System.IntPtr)", intptr_t,
              override_controller_get_override_clip, (intptr_t self, intptr_t original)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    auto* o = object_cast<AnimationClip>(original);
    if (!c || !o) return 0;
    for (const auto& ov : c->overrides)
        if (ov.first == o) return managed::return_object(ov.second);
    return 0;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::GetClip_Injected(System.IntPtr,System.IntPtr,System.Boolean)",
              intptr_t, override_controller_get_clip, (intptr_t self, intptr_t original, bool return_effective)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    auto* o = object_cast<AnimationClip>(original);
    if (!c || !o) return 0;
    for (const auto& ov : c->overrides)
        if (ov.first == o && ov.second) return managed::return_object(ov.second);
    return return_effective ? managed::return_object(o) : 0;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::SetClip_Injected(System.IntPtr,System.IntPtr,System.IntPtr,System.Boolean)",
              void, override_controller_set_clip, (intptr_t self, intptr_t original, intptr_t replacement, bool)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    auto* o = object_cast<AnimationClip>(original);
    if (!c || !o) return;
    auto* r = object_cast<AnimationClip>(replacement);
    c->overrides.set_override(o, r);
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::Internal_GetClipByName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Boolean)",
              intptr_t, override_controller_get_clip_by_name, (intptr_t self, ManagedSpanWrapper* name, bool effective)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    const RuntimeAnimatorController* base = c ? c->base_controller : nullptr;
    if (!base) return 0;
    const std::string n = managed::to_utf8(name);
    for (AnimationClip* o : base->all_clips()) {
        if (o->name != n) continue;
        for (const auto& ov : c->overrides)
            if (ov.first == o && ov.second) return managed::return_object(ov.second);
        return effective ? managed::return_object(o) : 0;
    }
    return 0;
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::Internal_SetClipByName_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.IntPtr)",
              void, override_controller_set_clip_by_name, (intptr_t self, ManagedSpanWrapper* name, intptr_t replacement)) {
    auto* c = object_cast<RuntimeAnimatorController>(self);
    const RuntimeAnimatorController* base = c ? c->base_controller : nullptr;
    if (!base) return;
    const std::string n = managed::to_utf8(name);
    auto* r = object_cast<AnimationClip>(replacement);
    for (AnimationClip* o : base->all_clips()) {
        if (o->name != n) continue;
        c->overrides.set_override(o, r);
        return;
    }
}

RADICAL_ICALL("UnityEngine.AnimatorOverrideController::SendNotification_Injected(System.IntPtr)", void,
              override_controller_send_notification, (intptr_t)) {}
RADICAL_ICALL("UnityEngine.AnimatorOverrideController::PerformOverrideClipListCleanup_Injected(System.IntPtr)", void,
              override_controller_cleanup, (intptr_t)) {}

// new AnimatorOverrideController(controller).
RADICAL_ICALL("UnityEngine.AnimatorOverrideController::Internal_Create_Injected(UnityEngine.AnimatorOverrideController,System.IntPtr)",
              void, override_controller_create, (Il2CppObject* self, intptr_t base)) {
    auto* c = new RuntimeAnimatorController(ClassID::AnimatorOverrideController);
    managed::bind_wrapper(c, self);
    auto* b = object_cast<RuntimeAnimatorController>(base);
    c->base_controller = b;
}

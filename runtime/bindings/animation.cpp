// Engine icalls of UnityEngine.Animator, AnimationClip, RuntimeAnimatorController and AnimatorOverrideController
// (Unity 6000.3 names; 6000.0's are the same where both exist). The Animator itself is animation/animator.cpp.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "core/log.h"
#include "core/object.h"
#include "player/active.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "core/mutex.h"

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
              bool, animator_param_by_curve_s, (intptr_t, ManagedSpanWrapper*)) {
    return false;
}
RADICAL_ICALL("UnityEngine.Animator::IsParameterControlledByCurveID_Injected(System.IntPtr,System.Int32)", bool,
              animator_param_by_curve_id, (intptr_t, int32_t)) {
    return false;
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

RADICAL_ICALL("UnityEngine.Animator::GetAnimatorStateName_Injected(System.IntPtr,System.Int32,System.Boolean,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, animator_get_state_name, (intptr_t self, int32_t layer, bool current, ManagedSpanWrapper* ret)) {
    anim::StateInfo info;
    std::string name;
    if (anim::state_info(animator(self), layer, !current, &info)) name = anim::resolve_hash(animator(self), info.full_path_hash);
    managed::set_out_string(ret, name);
}

RADICAL_ICALL("UnityEngine.Animator::ResolveHash_Injected(System.IntPtr,System.Int32,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, animator_resolve_hash, (intptr_t self, int32_t hash, ManagedSpanWrapper* ret)) {
    managed::set_out_string(ret, anim::resolve_hash(animator(self), hash));
}

// --- clips of a layer ---------------------------------------------------------------------------

namespace {

struct ClipInfoListLayout {
    size_t items_off = 0;
    size_t size_off = 0;
    size_t version_off = 0;
    bool valid = false;
    bool has_version = false;
};

ClipInfoListLayout resolve_clip_info_list_layout(Il2CppClass* list_class) {
    ClipInfoListLayout out;
    if (!list_class) return out;
    FieldInfo* items_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_items");
    FieldInfo* size_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_size");
    if (!items_f || !size_f) return out;
    out.valid = true;
    out.items_off = il2cpp::il2cpp_field_get_offset(items_f);
    out.size_off = il2cpp::il2cpp_field_get_offset(size_f);
    if (FieldInfo* version_f = il2cpp::il2cpp_class_get_field_from_name(list_class, "_version")) {
        out.has_version = true;
        out.version_off = il2cpp::il2cpp_field_get_offset(version_f);
    }
    return out;
}

ClipInfoListLayout clip_info_list_layout(Il2CppClass* list_class) {
    static std::atomic<Il2CppClass*> cached_class{nullptr};
    static ClipInfoListLayout cached_layout;
    static platform::Mutex cache_mutex;

    if (list_class && cached_class.load(std::memory_order_acquire) == list_class) return cached_layout;

    ClipInfoListLayout fresh = resolve_clip_info_list_layout(list_class);
    if (list_class) {
        std::lock_guard<platform::Mutex> lock(cache_mutex);
        if (!cached_class.load(std::memory_order_relaxed)) {
            cached_layout = fresh;
            cached_class.store(list_class, std::memory_order_release);
        }
    }
    return fresh;
}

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
    const ClipInfoListLayout layout = clip_info_list_layout(il2cpp::il2cpp_object_get_class(list));
    if (!layout.valid) return;
    auto* lb = reinterpret_cast<uint8_t*>(list);
    Il2CppArray* arr = *reinterpret_cast<Il2CppArray**>(lb + layout.items_off);
    if (!cw.empty() && (!arr || il2cpp::il2cpp_array_length(arr) < cw.size())) {
        Il2CppClass* elem = clip_info_class();
        if (!elem) return;
        arr = il2cpp::il2cpp_array_new(elem, std::max<size_t>(cw.size(), 4));
        managed::store_ref(list, lb + layout.items_off, reinterpret_cast<Il2CppObject*>(arr));
    }
    if (!cw.empty()) {
        auto* out = static_cast<ManagedClipInfo*>(managed::array_data(arr));
        for (size_t i = 0; i < cw.size(); i++) out[i] = {cw[i].clip->instance_id, cw[i].weight};
    }
    const int32_t n = int32_t(cw.size());
    std::memcpy(lb + layout.size_off, &n, 4);
    if (layout.has_version) {
        int32_t v;
        uint8_t* vp = lb + layout.version_off;
        std::memcpy(&v, vp, 4);
        v++;
        std::memcpy(vp, &v, 4);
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
RADICAL_ICALL("UnityEngine.Animator::get_isHuman_Injected(System.IntPtr)", bool, animator_get_is_human, (intptr_t)) {
    return false;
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
              animator_get_delta_rotation, (intptr_t, Quaternion* ret)) {
    *ret = {0, 0, 0, 1};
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
    anim::set_controller(a, object_cast<RuntimeAnimatorController>(ctrl));
}

// --- AnimationClip ------------------------------------------------------------------------------

namespace {
AnimationClip* clip(intptr_t self) { return object_cast<AnimationClip>(self); }
}  // namespace

RADICAL_ICALL("UnityEngine.AnimationClip::get_length_Injected(System.IntPtr)", float, animation_clip_get_length,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c ? c->length : 0.0f;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_startTime_Injected(System.IntPtr)", float, animation_clip_get_start_time,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->data ? c->data->start : 0.0f;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_stopTime_Injected(System.IntPtr)", float, animation_clip_get_stop_time,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->data ? c->data->stop : (c ? c->length : 0.0f);
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_frameRate_Injected(System.IntPtr)", float, animation_clip_get_frame_rate,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c ? c->sample_rate : 60.0f;
}
RADICAL_ICALL("UnityEngine.AnimationClip::set_frameRate_Injected(System.IntPtr,System.Single)", void,
              animation_clip_set_frame_rate, (intptr_t self, float fps)) {
    if (AnimationClip* c = clip(self)) c->sample_rate = fps;
}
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
RADICAL_ICALL("UnityEngine.AnimationClip::set_legacy_Injected(System.IntPtr,System.Boolean)", void,
              animation_clip_set_legacy, (intptr_t self, bool v)) {
    if (AnimationClip* c = clip(self)) c->legacy = v;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_empty_Injected(System.IntPtr)", bool, animation_clip_get_empty,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return !c || !c->data || (c->data->bindings.empty() && c->data->events.empty());
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasGenericRootTransform_Injected(System.IntPtr)", bool,
              animation_clip_has_generic_root, (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->data && c->data->has_root_curve;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasRootCurves_Injected(System.IntPtr)", bool, animation_clip_has_root_curves,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->data && c->data->has_root_curve;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasMotionCurves_Injected(System.IntPtr)", bool,
              animation_clip_has_motion_curves, (intptr_t)) {
    return false;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_hasRootMotion_Injected(System.IntPtr)", bool, animation_clip_has_root_motion,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->data && c->data->has_root_curve;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_humanMotion_Injected(System.IntPtr)", bool, animation_clip_human_motion,
              (intptr_t)) {
    return false;
}
RADICAL_ICALL("UnityEngine.AnimationClip::get_wrapMode_Injected(System.IntPtr)", int32_t, animation_clip_get_wrap_mode,
              (intptr_t self)) {
    AnimationClip* c = clip(self);
    return c && c->loop_time ? 2 : 0;  // WrapMode.Loop / Default
}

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
    auto& ovs = c->overrides;
    ovs.erase(std::remove_if(ovs.begin(), ovs.end(), [o](const auto& p) { return p.first == o; }), ovs.end());
    if (r) ovs.push_back({o, r});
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
        auto& ovs = c->overrides;
        ovs.erase(std::remove_if(ovs.begin(), ovs.end(), [o](const auto& p) { return p.first == o; }), ovs.end());
        if (r) ovs.push_back({o, r});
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

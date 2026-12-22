// A PlayableDirector's Timeline: its tracks read from the TimelineAsset, the activation and animation tracks'
// evaluation, the directors' update pass, and the director_* API. Moved verbatim out of player.cpp.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "animation/animation.h"
#include "animation/data.h"
#include "animation/objects.h"
#include "animation/timeline.h"
#include "bindings/managed_list.h"
#include "core/animation_curve.h"
#include "core/class_cache.h"
#include "core/log.h"
#include "player/active.h"
#include "player/player.h"
#include "player/player_internal.h"
#include "scripting/icalls.h"
#include "scripting/il2cpp_api.h"
#include "scripting/managed.h"

namespace radical::player {

namespace {

template <class T>
bool read_field_val(Il2CppObject* obj, const char* name, T* out) {
    if (!obj) return false;
    FieldInfo* f = find_field_hier(il2cpp::il2cpp_object_get_class(obj), name);
    if (!f) return false;
    std::memcpy(out, reinterpret_cast<const uint8_t*>(obj) + il2cpp::il2cpp_field_get_offset(f), sizeof(T));
    return true;
}

void send_director_event(PlayableDirector* pd, const char* method_name, const char* field_name) {
    if (!pd) return;
    Il2CppObject* w = managed::wrapper_of(pd);
    if (!w) return;
    Il2CppClass* k = il2cpp::il2cpp_object_get_class(w);
    std::string what = std::string("PlayableDirector.") + method_name;
    std::string saved = icalls::current_phase();
    icalls::set_phase(what);
    if (il2cpp::il2cpp_array_data_ptr) {
        // dn2cpp backend: SendOnPlayableDirector* may not be rooted in older builds; invoke the delegate field directly.
        Il2CppObject* del = nullptr;
        if (read_field_val(w, field_name, &del) && del) managed::invoke_dn2cpp_delegate(del, what.c_str(), w);
    } else if (const MethodInfo* m = il2cpp::il2cpp_class_get_method_from_name(k, method_name, 0)) {
        managed::invoke(m, w, nullptr, what.c_str());
    }
    icalls::set_phase(saved);
}

bool track_is(Il2CppObject* track_obj, const char* name) {
    const char* tname = track_obj ? il2cpp::il2cpp_class_get_name(il2cpp::il2cpp_object_get_class(track_obj)) : nullptr;
    return tname && std::strcmp(tname, name) == 0;
}

bool track_is_or_derives(Il2CppObject* track_obj, const char* name) {
    for (Il2CppClass* k = track_obj ? il2cpp::il2cpp_object_get_class(track_obj) : nullptr; k;
         k = il2cpp::il2cpp_class_get_parent(k)) {
        const char* tname = il2cpp::il2cpp_class_get_name(k);
        if (tname && std::strcmp(tname, name) == 0) return true;
    }
    return false;
}

// What a track is bound to in the director's scene bindings (null when unbound or destroyed).
Object* track_binding(const PlayableDirector* pd, Il2CppObject* track_obj) {
    Object* track_native = object_from_ptr(managed::cached_ptr(track_obj));
    if (!track_native) return nullptr;
    for (const auto& b : pd->scene_bindings) {
        if (b.key_id != track_native->instance_id) continue;
        // Bindings hold instance ids: a destroyed (or replaced) value no longer resolves.
        Object* value = b.value_id ? find_object(b.value_id) : nullptr;
        return value && !value->destroying ? value : nullptr;
    }
    return nullptr;
}

int32_t native_id(Il2CppObject* obj) {
    Object* o = obj ? object_from_ptr(managed::cached_ptr(obj)) : nullptr;
    return o ? o->instance_id : 0;
}

// Deterministic IEEE round-to-nearest-even matching C# Mathf.Round(float) -> (float)Math.Round((double)f),
// independent of the host FPU rounding mode.
float round_to_nearest_even(float x) {
    if (!std::isfinite(x) || std::fabs(x) >= 8388608.0f) return x;
    const double d = double(x);
    const double lo = std::floor(d);
    const double frac = d - lo;
    double r = lo;
    if (frac > 0.5) r = lo + 1.0;
    else if (frac == 0.5 && std::fmod(lo, 2.0) != 0.0) r = lo + 1.0;
    return std::copysign(float(r), x);
}

bool animation_clip_empty(const AnimationClip* clip) {
    return !clip || !clip->data || (clip->data->bindings.empty() && clip->data->events.empty());
}

double track_curves_length(Il2CppObject* track_obj) {
    Il2CppObject* curves = nullptr;
    read_field_val(track_obj, "m_Curves", &curves);
    auto* clip = fast_object_cast<AnimationClip>(object_from_ptr(managed::cached_ptr(curves)));
    return timeline_animation_clip_length(clip);
}

// An AnimationTrack's clips (AnimationPlayableAssets) or, with none, its recorded infinite clip: one layer.
// Where an AnimationTrack's root transform offsets come from (anim::TrackOffsetSource): its top-level track's offset
// mode and transform, read from Timeline 1.8's serialized fields (rotations as m_EulerAngles).
anim::TrackOffsetSource read_offset_source(Il2CppObject* top_track, const Animator* animator) {
    anim::TrackOffsetSource src;
    read_field_val(top_track, "m_TrackOffset", &src.track_offset);
    read_field_val(top_track, "m_Position", &src.position);
    read_field_val(top_track, "m_EulerAngles", &src.euler);
    src.has_controller = animator && animator->controller;
    return src;
}

// One AnimationTrack's clips (the track itself or one of its override tracks), with the root offsets from `offsets`
// (the top-level track's source) over each clip's own. Sets `can_compile` per Unity's AnimationTrack.CanCompileClips():
// m_Clips.Count > 0 || (m_InfiniteClip != null && !m_InfiniteClip.empty).
std::vector<PlayableDirector::AnimationClipState> parse_animation_layer(Il2CppObject* track_obj, double& max_end,
                                                                        const anim::TrackOffsetSource& offsets,
                                                                        bool& can_compile) {
    can_compile = false;
    std::vector<PlayableDirector::AnimationClipState> out;
    auto compose = [&](PlayableDirector::AnimationClipState& c, const Vector3& clip_pos, const Vector3& clip_euler) {
        c.root_offset = anim::timeline_root_offset(offsets, clip_pos, clip_euler, c.offset_pos, c.offset_rot);
    };
    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    size_t clip_count = 0;
    Il2CppObject* const* clip_slots = bindings::read_ref_list(clips_list, clip_count);
    for (size_t ci = 0; ci < clip_count; ci++) {
        Il2CppObject* clip_obj = clip_slots[ci];
        if (!clip_obj) continue;
        PlayableDirector::AnimationClipState c;
        double dur = 0.0, ease_in = 0.0, ease_out = 0.0, blend_in = 0.0, blend_out = 0.0;
        read_field_val(clip_obj, "m_Start", &c.start);
        read_field_val(clip_obj, "m_Duration", &dur);
        read_field_val(clip_obj, "m_ClipIn", &c.clip_in);
        read_field_val(clip_obj, "m_TimeScale", &c.time_scale);
        read_field_val(clip_obj, "m_PreExtrapolationMode", &c.pre_mode);
        read_field_val(clip_obj, "m_PostExtrapolationMode", &c.post_mode);
        read_field_val(clip_obj, "m_PreExtrapolationTime", &c.pre_time);
        read_field_val(clip_obj, "m_PostExtrapolationTime", &c.post_time);
        read_field_val(clip_obj, "m_EaseInDuration", &ease_in);
        read_field_val(clip_obj, "m_EaseOutDuration", &ease_out);
        read_field_val(clip_obj, "m_BlendInDuration", &blend_in);
        read_field_val(clip_obj, "m_BlendOutDuration", &blend_out);
        // TimelineClip.mixInDuration: the blend with the clip before when there is one, else the ease.
        c.mix_in = blend_in > 0.0 ? blend_in : ease_in;
        c.mix_out = blend_out > 0.0 ? blend_out : ease_out;
        // TimelineClip.mixInCurve / mixOutCurve: the authored curve when it has two keys or more.
        auto authored = [&](const char* field) -> std::shared_ptr<NativeAnimationCurve> {
            Il2CppObject* curve = nullptr;
            intptr_t ptr = 0;
            if (!read_field_val(clip_obj, field, &curve) || !curve || !read_field_val(curve, "m_Ptr", &ptr) || !ptr)
                return nullptr;
            std::shared_ptr<NativeAnimationCurve> native = acquire_animation_curve(ptr);
            if (!native) return nullptr;
            std::lock_guard<NativeAnimationCurve::Mutex> lock(native->mutex);
            return native->keys.size() >= 2 ? native : nullptr;
        };
        c.mix_in_curve = authored("m_MixInCurve");
        c.mix_out_curve = authored("m_MixOutCurve");
        c.end = c.start + dur;
        if (c.end > max_end) max_end = c.end;
        Il2CppObject* asset = nullptr;
        read_field_val(clip_obj, "m_Asset", &asset);
        if (!asset || !track_is(asset, "AnimationPlayableAsset")) continue;
        Il2CppObject* anim_clip = nullptr;
        read_field_val(asset, "m_Clip", &anim_clip);
        read_field_val(asset, "m_Loop", &c.loop);
        {
            Vector3 pos{0, 0, 0}, euler{0, 0, 0};
            uint8_t remove_start = 1;
            read_field_val(asset, "m_Position", &pos);
            read_field_val(asset, "m_EulerAngles", &euler);
            read_field_val(asset, "m_RemoveStartOffset", &remove_start);
            compose(c, pos, euler);
            c.remove_start = remove_start != 0;
        }
        c.clip_id = native_id(anim_clip);
        if (c.clip_id && dur > 0.0) out.push_back(c);
    }
    if (clip_count == 0) {
        // !inClipMode: AnimationTrack.GetSequenceTime() uses TimeUtility.GetAnimationClipLength(m_InfiniteClip)
        // with start = 0 (m_InfiniteClipTimeOffset is editor-only and ignored by Unity's runtime).
        Il2CppObject* infinite = nullptr;
        read_field_val(track_obj, "m_InfiniteClip", &infinite);
        auto* clip = fast_object_cast<AnimationClip>(object_from_ptr(managed::cached_ptr(infinite)));
        if (clip && !animation_clip_empty(clip)) {
            can_compile = true;
            const double len = timeline_animation_clip_length(clip);
            if (len > max_end) max_end = len;
            // Unity's InfiniteRuntimeClip: the recorded clip plays at timeline time over the whole timeline,
            // held at its ends by the clip's own sampling.
            if (clip->length > 0.0f) {
                PlayableDirector::AnimationClipState c;
                c.start = 0.0;
                c.end = len;
                c.infinite = true;
                c.pre_time = c.post_time = std::numeric_limits<double>::infinity();
                c.clip_id = clip->instance_id;
                c.loop = 2;
                {  // this track's recorded clip offsets, without removing its start (AnimationTrack's infinite playable)
                    Vector3 pos{0, 0, 0}, euler{0, 0, 0};
                    read_field_val(track_obj, "m_InfiniteClipOffsetPosition", &pos);
                    read_field_val(track_obj, "m_InfiniteClipOffsetEulerAngles", &euler);
                    compose(c, pos, euler);
                }
                out.push_back(c);
            }
        }
    } else {
        // inClipMode: AnimationTrack.GetSequenceTime() delegates to TrackAsset.GetSequenceTime(), which also
        // includes TrackAsset.m_Curves (via TimeUtility.GetAnimationClipLength).
        can_compile = true;
        const double curves_end = track_curves_length(track_obj);
        if (curves_end > max_end) max_end = curves_end;
    }
    // Unity's TrackAsset.CalculateExtrapolationTimes(): recompute pre/post extrapolation times from clip gaps
    // when building the track playable (script-created TimelineAssets serialize 0 for both).
    anim::calculate_extrapolation_times(out);
    std::stable_sort(out.begin(), out.end(), [](const PlayableDirector::AnimationClipState& a,
                                                const PlayableDirector::AnimationClipState& b) {
        return a.reach() < b.reach();
    });
    return out;
}

// An AnimationTrack bound to an Animator (or a GameObject with one): its layer (unless muted), then its unmuted
// override tracks' (in Unity Timeline, mutedInHierarchy only propagates from GroupTracks, so unmuted override
// tracks still compile and contribute duration under a muted parent AnimationTrack, inheriting its binding/offsets).
void parse_animation_track(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end, bool parent_muted) {
    PlayableDirector::AnimationTrackState st;
    Object* bound = track_binding(pd, track_obj);
    Animator* animator = fast_object_cast<Animator>(bound);
    if (auto* go = fast_object_cast<GameObject>(bound))
        for (Component* c : go->components)
            if (c && c->class_id == ClassID::Animator && !c->destroying) {
                animator = static_cast<Animator*>(c);
                break;
            }
    const anim::TrackOffsetSource offsets = read_offset_source(track_obj, animator);
    if (!parent_muted) {
        bool parent_compiles = false;
        auto layer = parse_animation_layer(track_obj, max_end, offsets, parent_compiles);
        if (parent_compiles) st.layers.push_back(std::move(layer));
    }
    Il2CppObject* children_list = nullptr;
    read_field_val(track_obj, "m_Children", &children_list);
    size_t child_count = 0;
    Il2CppObject* const* child_slots = bindings::read_ref_list(children_list, child_count);
    for (size_t i = 0; i < child_count; i++) {
        Il2CppObject* child = child_slots[i];
        if (!child) continue;
        uint8_t muted = 0;
        read_field_val(child, "m_Muted", &muted);
        if (muted || !track_is(child, "AnimationTrack")) continue;
        bool child_compiles = false;
        auto layer = parse_animation_layer(child, max_end, offsets, child_compiles);  // the parent's mode and transform
        if (child_compiles) st.layers.push_back(std::move(layer));
    }
    if (animator && !animator->destroying && !st.layers.empty()) {
        st.animator_id = animator->instance_id;
        pd->animation_tracks.push_back(std::move(st));
    }
}

// The pose of each Animator the director's AnimationTracks drive at time t: every track bound to it, in track
// order, each over the ones before it where it animates something (a track in a gap gives nothing). `sync`
// (PlayableDirector.Evaluate): applied now, so the script that called it sees the result.
void evaluate_animation_tracks(PlayableDirector* pd, double t, bool sync) {
    if (t < 0.0) return;  // Unity leaves AnimationTrack poses untouched at negative timeline times
    const int32_t pd_id = pd->instance_id;
    const bool at_end = pd->duration > 0.0 && t >= pd->duration;
    std::vector<std::pair<int32_t, std::vector<std::vector<anim::TimelineSample>>>> poses;
    for (const auto& tr : pd->animation_tracks) {
        auto it = std::find_if(poses.begin(), poses.end(), [&](const auto& p) { return p.first == tr.animator_id; });
        if (it == poses.end()) it = poses.insert(poses.end(), {tr.animator_id, {}});
        for (const auto& layer : tr.layers) {
            std::vector<anim::TimelineSample> samples;
            for (const auto& c : layer) {
                if (c.reach() > t) break;  // sorted by reach(): no later clip contributes yet
                double local = 0.0;
                float w = 1.0f;
                if (!anim::timeline_clip_at(c, t, at_end, local, w) || w <= 0.0f) continue;
                auto* clip = fast_object_cast<AnimationClip>(find_object(c.clip_id));
                if (!clip || clip->length <= 0.0f) continue;
                const double len = clip->length;
                // AnimationPlayableAsset.loop: the clip's own Loop Time unless the asset says otherwise.
                const bool loops = c.loop == 1 || (c.loop == 0 && clip->loop_time);
                if (loops) {
                    local = std::fmod(local, len);
                    if (local < 0) local += len;
                } else {
                    local = std::clamp(local, 0.0, len);
                }
                anim::TimelineSample smp{c.clip_id, float(local), w};
                smp.root_offset = c.root_offset;
                smp.remove_start = c.remove_start;
                smp.offset_pos = c.offset_pos;
                smp.offset_rot = c.offset_rot;
                samples.push_back(smp);
            }
            it->second.push_back(std::move(samples));
        }
    }
    for (auto& [animator_id, layers] : poses) {
        auto* a = fast_object_cast<Animator>(find_object(animator_id));
        if (!a || a->destroying) continue;
        anim::set_timeline_pose(a, pd_id, std::move(layers));
        if (sync) anim::apply_timeline_now(a);
        // Applying (and replacing another director's pose) writes to the scene, which may run scripts.
        if (!live_director(pd_id)) return;
    }
}

// The director let go of what its AnimationTracks drove (stopped, re-parsed or rebound): those Animators keep their
// last pose, and one with a controller hands back to it (anim::release_timeline).
void release_animation_tracks(PlayableDirector* pd) {
    const int32_t pd_id = pd->instance_id;
    std::vector<int32_t> animators;
    for (const auto& tr : pd->animation_tracks) animators.push_back(tr.animator_id);
    for (int32_t aid : animators) {
        anim::release_timeline(fast_object_cast<Animator>(find_object(aid)), pd_id);
        if (!live_director(pd_id)) return;
    }
}

void parse_track_recursive(PlayableDirector* pd, Il2CppObject* track_obj, double& max_end) {
    if (!track_obj) return;
    uint8_t muted = 0;
    read_field_val(track_obj, "m_Muted", &muted);
    // Unity's TrackAsset.mutedInHierarchy propagates mute from any ancestor GroupTrack, excluding the entire
    // muted group subtree from both TimelineAsset.CalculateItemsDuration() and playable compilation.
    if (muted && track_is_or_derives(track_obj, "GroupTrack")) return;
    Il2CppClass* tk = il2cpp::il2cpp_object_get_class(track_obj);
    const char* tname = il2cpp::il2cpp_class_get_name(tk);
    if (tname && std::strcmp(tname, "AnimationTrack") == 0) {
        parse_animation_track(pd, track_obj, max_end, muted != 0);
        return;
    }
    bool is_activation = tname && std::strcmp(tname, "ActivationTrack") == 0;
    // Any ActivationTrack, bound or not, changes when wrap mode None stops (director_advance).
    if (is_activation && !muted) pd->has_activation_track = true;

    Il2CppObject* clips_list = nullptr;
    read_field_val(track_obj, "m_Clips", &clips_list);
    size_t clip_count = 0;
    Il2CppObject* const* clip_slots = bindings::read_ref_list(clips_list, clip_count);

    PlayableDirector::ActivationTrackState act_state;
    if (is_activation && !muted) {
        Object* track_native = object_from_ptr(managed::cached_ptr(track_obj));
        if (track_native) {
            for (const auto& b : pd->scene_bindings) {
                if (b.key_id != track_native->instance_id) continue;
                // Bindings hold instance ids: a destroyed (or replaced) value no longer resolves.
                Object* value = b.value_id ? find_object(b.value_id) : nullptr;
                GameObject* target = nullptr;
                if (value && value->class_id == ClassID::GameObject) target = static_cast<GameObject*>(value);
                else if (auto* c = fast_object_cast<Component>(value)) target = c->game_object;
                if (target && !target->destroyed) act_state.target_id = target->instance_id;
                break;
            }
        }
        int32_t post = 2;
        read_field_val(track_obj, "m_PostPlaybackState", &post);
        act_state.post_playback_state = post;
    }

    if (!muted) {
        const double curves_end = track_curves_length(track_obj);
        if (curves_end > max_end) max_end = curves_end;
    }

    for (size_t ci = 0; ci < clip_count; ci++) {
        Il2CppObject* clip_obj = clip_slots[ci];
        if (!clip_obj) continue;
        double start = 0.0, dur = 0.0;
        read_field_val(clip_obj, "m_Start", &start);
        read_field_val(clip_obj, "m_Duration", &dur);
        double end = start + dur;
        if (!muted && end > max_end) max_end = end;
        if (is_activation && !muted && act_state.target_id) act_state.clips.push_back({start, end});
    }

    if (is_activation && !muted && act_state.target_id) pd->activation_tracks.push_back(std::move(act_state));

    Il2CppObject* children_list = nullptr;
    read_field_val(track_obj, "m_Children", &children_list);
    size_t child_count = 0;
    Il2CppObject* const* child_slots = bindings::read_ref_list(children_list, child_count);
    for (size_t i = 0; i < child_count; i++)
        if (child_slots[i]) parse_track_recursive(pd, child_slots[i], max_end);
}

void ensure_director_parsed(PlayableDirector* pd) {
    if (!pd || pd->tracks_parsed) return;
    pd->tracks_parsed = true;
    // A new asset or new bindings: the old tracks let go of their Animators first.
    const int32_t pd_id = pd->instance_id;
    release_animation_tracks(pd);
    if (live_director(pd_id) != pd) return;
    pd->activation_tracks.clear();
    pd->has_activation_track = false;
    pd->animation_tracks.clear();
    pd->duration = 0.0;
    Object* playable_asset = pd->playable_asset();
    if (!playable_asset) return;
    Il2CppObject* asset = managed::wrapper_of(playable_asset);
    if (!asset) return;

    double max_end = 0.0;
    Il2CppObject* tracks_list = nullptr;
    read_field_val(asset, "m_Tracks", &tracks_list);
    size_t track_count = 0;
    Il2CppObject* const* track_slots = bindings::read_ref_list(tracks_list, track_count);
    for (size_t i = 0; i < track_count; i++)
        if (track_slots[i]) parse_track_recursive(pd, track_slots[i], max_end);

    int32_t dur_mode = 0;
    double fixed_dur = 0.0;
    read_field_val(asset, "m_DurationMode", &dur_mode);
    read_field_val(asset, "m_FixedDuration", &fixed_dur);
    pd->duration = timeline_asset_duration(dur_mode, fixed_dur, max_end);
    RLOG("director", "PlayableDirector on '%s': asset '%s', duration %.3fs, %zu activation tracks, %zu animation tracks",
         pd->game_object ? pd->game_object->name.c_str() : "?", playable_asset->name.c_str(), pd->duration,
         pd->activation_tracks.size(), pd->animation_tracks.size());
}

void evaluate_director_interval(PlayableDirector* pd, double prev_time, double cur_time, bool sync = false) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    for (size_t i = 0; i < pd->activation_tracks.size(); i++) {
        auto& tr = pd->activation_tracks[i];
        GameObject* target = live_game_object(tr.target_id);
        if (!target || target->destroying) continue;
        if (!tr.captured_initial) {
            tr.initial_active = target->active_self();
            tr.captured_initial = true;
        }
        // A clip is on for start <= t < end. A timeline whose duration is based on its clips ends one tick before
        // its last clip does (timeline_asset_duration), so at its end, where Hold stays and where None evaluates
        // once more before it stops, that clip is still on; with LeaveAsIs its object stays active after the stop.
        bool active = false;
        for (const auto& clip : tr.clips) {
            if (cur_time >= clip.start && cur_time < clip.end) {
                active = true;
                break;
            }
            // Also catch short trigger clips fully traversed during (prev_time, cur_time].
            if (prev_time >= 0.0 && clip.start > prev_time && clip.start <= cur_time) {
                active = true;
                break;
            }
        }
        set_active(target, active);
        pd = live_director(pd_id);
        if (!pd || pd->destroying) return;
    }
    evaluate_animation_tracks(pd, cur_time, sync);
}

namespace {
int64_t g_director_pass = 0;  // update_directors passes so far (the current one, while it runs)

struct PendingPostPlayback {
    int32_t director_id = 0;
    uint64_t post_playback_epoch = 0;
    uint64_t seq = 0;
    PlayableDirector::ActivationTrackState track;
};
std::vector<PendingPostPlayback> g_pending_post_playback;
uint64_t g_post_playback_seq = 0;

void apply_one_post_playback(const PendingPostPlayback& item, bool allow_destroying) {
    PlayableDirector* pd = live_director(item.director_id);
    if (!pd || pd->destroyed || (!allow_destroying && pd->destroying)) return;
    if (pd->play_state != 0 || pd->post_playback_epoch != item.post_playback_epoch) return;
    const auto& tr = item.track;
    GameObject* target = live_game_object(tr.target_id);
    if (!target || target->destroying || g_unloading_scenes.count(target->scene_handle)) return;
    if (tr.post_playback_state == 0) set_active(target, true);
    else if (tr.post_playback_state == 1) set_active(target, false);
    else if (tr.post_playback_state == 2 && tr.captured_initial) set_active(target, tr.initial_active);
}

void flush_director_post_playback_for(int32_t director_id, bool allow_destroying = false) {
    const uint64_t cutoff = g_post_playback_seq;
    while (true) {
        auto it = std::find_if(g_pending_post_playback.begin(), g_pending_post_playback.end(),
                               [director_id, cutoff](const PendingPostPlayback& item) {
                                   return item.director_id == director_id && item.seq <= cutoff;
                               });
        if (it == g_pending_post_playback.end()) break;
        PendingPostPlayback item = std::move(*it);
        g_pending_post_playback.erase(it);
        apply_one_post_playback(item, allow_destroying);
    }
}

struct AutoStopEntry {
    int32_t director_id = 0;
    uint64_t play_epoch = 0;
};

struct DirectorIdCache {
    ClassCache<PlayableDirector> cache{ClassID::PlayableDirector};
    std::shared_ptr<const std::vector<int32_t>> ids;
    uint64_t id_epoch = ~uint64_t(0);

    std::shared_ptr<const std::vector<int32_t>> snapshot() {
        bool rebuilt = false;
        const auto& dirs = cache.view(
            [](const PlayableDirector* a, const PlayableDirector* b) { return a->creation < b->creation; }, &rebuilt);
        if (dirs.empty()) {
            if (rebuilt) ids.reset();
            return nullptr;
        }
        const uint64_t cur_id_epoch = instance_id_change_epoch();
        if (rebuilt || !ids || cur_id_epoch != id_epoch) {
            auto v = std::make_shared<std::vector<int32_t>>();
            v->reserve(dirs.size());
            for (PlayableDirector* pd : dirs) v->push_back(pd->instance_id);
            ids = std::move(v);
            id_epoch = cur_id_epoch;
        }
        return ids;
    }
};

}  // namespace

}  // namespace

void flush_director_post_playback() {
    const uint64_t cutoff = g_post_playback_seq;
    while (true) {
        auto it = std::find_if(g_pending_post_playback.begin(), g_pending_post_playback.end(),
                               [cutoff](const PendingPostPlayback& item) { return item.seq <= cutoff; });
        if (it == g_pending_post_playback.end()) break;
        PendingPostPlayback item = std::move(*it);
        g_pending_post_playback.erase(it);
        apply_one_post_playback(item, false);
    }
}

void director_advance_impl(PlayableDirector* pd, double dt, std::vector<AutoStopEntry>* defer_stop);

void update_directors(const std::string& where) {
    ++g_director_pass;
    flush_director_post_playback();
    static DirectorIdCache director_cache;
    const auto dir_ids = director_cache.snapshot();
    if (!dir_ids) return;
    std::vector<AutoStopEntry> auto_stop;
    for (int32_t id : *dir_ids) {
        PlayableDirector* pd = live_director(id);
        if (!pd || pd->persistent_asset || pd->destroying || !pd->game_object ||
            pd->game_object->persistent_asset || pd->game_object->destroying)
            continue;
        if (!pd->enabled || !active_in_hierarchy(pd->game_object)) continue;
        if (!pd->started_initial) {
            pd->started_initial = true;
            if (pd->initial_state == 1) {
                director_play(pd);
                // As if played when it was activated, just before this pass: it holds on this pass only.
                if (PlayableDirector* p = live_director(id)) p->hold_pass = g_director_pass;
            }
        }
        pd = live_director(id);
        // DirectorUpdateMode.Manual: only the game's Evaluate() moves it; the pass leaves its pose alone.
        if (!pd || pd->destroying || pd->play_state != 1 || pd->update_mode == 3) continue;
        if ((pd->eval_pending || (pd->time_dirty && pd->hold_pass == g_director_pass)) &&
            pd->hold_pass <= g_director_pass) {
            // Its first pass since Play(): evaluate at its start (or sought) time with dt = 0, consuming both
            // eval_pending and time_dirty so a seek before the first pass is not held twice.
            pd->eval_pending = false;
            pd->time_dirty = false;
            const uint64_t epoch_before = pd->play_epoch;
            icalls::set_phase(where + " PlayableDirector");
            evaluate_director_interval(pd, -1.0, pd->time);
            pd = live_director(id);
            if (!pd || pd->destroying || pd->play_state != 1 || pd->play_epoch != epoch_before) continue;
            if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
                const bool has_act = pd->has_activation_track || !pd->activation_tracks.empty();
                if (has_act) auto_stop.push_back({pd->instance_id, pd->play_epoch});
                else pd->end_evaluated = true;
            }
        }
        // The first pass after Play() holds its start time, as Unity's (a 16.5 s Timeline played on frame N at 50 fps
        // stops on frame N + 826, not N + 825; director_play).
        if (pd->hold_pass >= g_director_pass) continue;
        double dt = 0.0;
        if (pd->update_mode == 0 || pd->update_mode == 1) dt = double(state.delta_time);
        else if (pd->update_mode == 2) dt = double(state.unscaled_delta_time);
        icalls::set_phase(where + " PlayableDirector");
        director_advance_impl(pd, dt, &auto_stop);
    }
    // Unity finishes evaluating all directors in Update.DirectorUpdate before sending stopped events for None
    // directors that completed in this pass (tests/conformance timeline-end-eval-far-past).
    for (const AutoStopEntry& entry : auto_stop) {
        PlayableDirector* pd = live_director(entry.director_id);
        if (pd && !pd->destroying && pd->play_state == 1 && pd->play_epoch == entry.play_epoch) {
            icalls::set_phase(where + " PlayableDirector");
            director_stop(pd);
        }
    }
}

double timeline_animation_clip_length(const AnimationClip* clip) {
    if (animation_clip_empty(clip)) return 0.0;
    double length = double(clip->length);
    if (clip->sample_rate > 0.0f) {
        const double frames = double(round_to_nearest_even(clip->length * clip->sample_rate));
        length = frames / double(clip->sample_rate);
    }
    return length;
}

double timeline_asset_duration(int32_t duration_mode, double fixed_duration, double clips_end) {
    if (duration_mode == 1) return fixed_duration > 0.0 ? fixed_duration : clips_end;  // FixedLength
    // BasedOnClips: Unity's TimelineAsset.duration is the clips' end one DiscreteTime tick (1e-12 s) before it, so
    // that the last clip is still evaluated at the end, in Timeline's own arithmetic: the end rounded to ticks
    // (DiscreteTime.DoubleToDiscreteTime, time / 1e-12 + 0.5 truncated), one tick off, times 1e-12 (ToDouble).
    // A 59/60 s clip (float) ends at 0.983333349227, not 0.9833333492269 (tests/conformance timeline-chain-odd).
    if (clips_end <= 0.0) return 0.0;
    const double ticks = clips_end / 1e-12 + 0.5;
    if (!(ticks < 9.2233720368547758e18)) return clips_end;
    return double(int64_t(ticks) - 1) * 1e-12;
}

namespace {

// A new graph for the director (Play() with none, RebuildGraph): a new version, so handles to the old one go invalid,
// and a root playable that plays at speed 1.
void new_graph(PlayableDirector* pd) {
    pd->graph_version++;
    pd->root_speed = 1.0;
    pd->root_paused = false;
    pd->graph_active = true;
}

// The outgoing graph's end (Stop, RebuildGraph or the director's destruction). First, the pose the last evaluation
// set and the animation update hasn't applied yet reaches the Animators: Unity's graph writes its animation output in
// the evaluation itself, so wrap mode None's last evaluation at the end shows the end pose before the director stops,
// whatever the frame rate. Then, as Unity's ActivationMixerPlayable.OnPlayableDestroy does, each ActivationTrack's
// post-playback state (Active, Inactive, Revert; LeaveAsIs does nothing), then its AnimationTracks let go of their
// Animators (anim::release_timeline). Targets being destroyed or in a scene being unloaded are left alone. False when
// the director went away during the callbacks.
bool release_graph(PlayableDirector* pd, bool defer_activation = false) {
    const int32_t pd_id = pd->instance_id;
    {
        std::vector<int32_t> animators;
        for (const auto& tr : pd->animation_tracks) animators.push_back(tr.animator_id);
        for (int32_t aid : animators) {
            auto* a = fast_object_cast<Animator>(find_object(aid));
            if (a && anim::timeline_director(a) == pd_id && a->game_object &&
                !g_unloading_scenes.count(a->game_object->scene_handle))
                anim::apply_timeline_now(a);
            if (live_director(pd_id) != pd) return false;
        }
    }
    // A snapshot: SetActive callbacks may rebuild or clear the tracks (playableAsset = null, Evaluate).
    std::vector<PlayableDirector::ActivationTrackState> tracks = pd->activation_tracks;
    for (auto& tr : pd->activation_tracks) tr.captured_initial = false;
    if (defer_activation) {
        for (auto& tr : tracks) {
            if (tr.post_playback_state != 3) {
                g_pending_post_playback.push_back(
                    {pd_id, pd->post_playback_epoch, ++g_post_playback_seq, std::move(tr)});
            }
        }
    } else {
        const uint64_t epoch = pd->post_playback_epoch;
        for (const auto& tr : tracks) {
            GameObject* target = live_game_object(tr.target_id);
            if (!target || target->destroying || g_unloading_scenes.count(target->scene_handle)) continue;
            if (tr.post_playback_state == 0) set_active(target, true);
            else if (tr.post_playback_state == 1) set_active(target, false);
            else if (tr.post_playback_state == 2 && tr.captured_initial) set_active(target, tr.initial_active);
            if (live_director(pd_id) != pd || pd->post_playback_epoch != epoch) return false;
        }
    }
    release_animation_tracks(pd);
    return live_director(pd_id) == pd;
}

}  // namespace

void director_play(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    flush_director_post_playback_for(pd_id);
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    ensure_director_parsed(pd);
    // Play() makes the graph when there is none; one that exists (paused, or from RebuildGraph) is kept, with its
    // root speed.
    if (!pd->graph_active) new_graph(pd);
    pd->play_state = 1;
    pd->started_initial = true;
    // The next directors' pass holds its start time, as Unity's first update of a played graph: the pass of this frame
    // when it is played before it (Awake, Start, Update), the next frame's when it is played during it (another
    // director's stopped event: tests/conformance timeline-chain) or after it.
    pd->hold_pass = g_director_pass + 1;
    pd->time = pd->initial_time;
    pd->time_dirty = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    for (auto& tr : pd->activation_tracks) tr.captured_initial = false;
    send_director_event(pd, "SendOnPlayableDirectorPlay", "played");
    pd = live_director(pd_id);
    if (!pd || pd->destroying || pd->play_state != 1) return;
    // Unity applies the played graph in that first pass (update_directors), after the scripts' Update and the Start of
    // scripts enabled with it, not inside Play(): what an activation track turns on wakes there. A Manual director has
    // no update pass and is applied at once.
    if (pd->update_mode == 3) evaluate_director_interval(pd, -1.0, pd->time);
    else pd->eval_pending = true;
}

void director_stop(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    const bool was_active = pd->graph_active || pd->play_state != 0;
    pd->play_state = 0;
    pd->graph_active = false;
    pd->time = 0.0;
    pd->time_dirty = false;
    pd->eval_pending = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
    if (!was_active) return;
    pd->post_playback_epoch++;
    if (!release_graph(pd, /*defer_activation=*/true)) return;
    pd = live_director(pd_id);
    if (pd && !pd->destroying) send_director_event(pd, "SendOnPlayableDirectorStop", "stopped");
}

void director_pause(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->play_state == 0) return;
    pd->play_state = 0;
    pd->eval_done = false;
    pd->play_epoch++;
    send_director_event(pd, "SendOnPlayableDirectorPause", "paused");
}

// Resume continues a paused graph. A stopped director has none and Resume doesn't make one (Play does), so the old
// graph's handles stay invalid.
void director_resume(PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->play_state == 1 || !pd->graph_active) return;
    ensure_director_parsed(pd);
    pd->play_state = 1;
    pd->eval_done = false;
    pd->play_epoch++;
    send_director_event(pd, "SendOnPlayableDirectorPlay", "played");
}

void director_set_time(PlayableDirector* pd, double value) {
    if (!pd || pd->destroying) return;
    pd->time = value;
    pd->time_dirty = true;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
}

void director_set_root_time(PlayableDirector* pd, double value) {
    if (!pd || pd->destroying) return;
    pd->time = value;
    pd->time_dirty = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    pd->play_epoch++;
}

void director_set_wrap_mode(PlayableDirector* pd, int32_t mode) {
    if (!pd || pd->destroying || pd->wrap_mode == mode) return;
    pd->wrap_mode = mode;
    pd->play_epoch++;
    if (mode != 2) {
        pd->eval_done = false;
        pd->end_evaluated = false;
    }
}

void director_evaluate(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    pd->time_dirty = false;
    pd->eval_pending = false;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    const uint64_t epoch_before = pd->play_epoch;
    evaluate_director_interval(pd, -1.0, pd->time, true);
    pd = live_director(pd_id);
    if (!pd || pd->destroying || pd->play_epoch != epoch_before) return;
    if (pd->play_state == 1 && pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
        if (pd->has_activation_track || !pd->activation_tracks.empty()) {
            pd->eval_done = true;
            pd->end_evaluated = false;
        } else {
            pd->eval_done = false;
            pd->end_evaluated = true;
        }
    } else {
        pd->eval_done = false;
        pd->end_evaluated = false;
    }
}

void director_advance_impl(PlayableDirector* pd, double dt, std::vector<AutoStopEntry>* defer_stop) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    ensure_director_parsed(pd);
    const bool has_act = pd->has_activation_track || !pd->activation_tracks.empty();
    auto stop_or_defer = [&](PlayableDirector* p) {
        if (defer_stop) defer_stop->push_back({p->instance_id, p->play_epoch});
        else director_stop(p);
    };

    // PlayableDirector.time = v without an intervening Evaluate(): the next update evaluates at pd->time with dt = 0
    // (unclamped/unwrapped), consuming time_dirty (tests/conformance timeline-end-eval-mid-seek, -no-eval).
    if (pd->time_dirty) {
        pd->time_dirty = false;
        pd->eval_done = false;
        pd->end_evaluated = false;
        const uint64_t epoch_before = pd->play_epoch;
        evaluate_director_interval(pd, -1.0, pd->time);
        pd = live_director(pd_id);
        if (!pd || pd->destroying || pd->play_state != 1 || pd->play_epoch != epoch_before) return;
        if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->time >= pd->duration) {
            if (has_act) stop_or_defer(pd);
            else pd->end_evaluated = true;
        }
        return;
    }

    const double delta = dt * (pd->root_paused ? 0.0 : pd->root_speed);

    // DirectorWrapMode.None without an ActivationTrack: a timeline that already evaluated at >= duration on its
    // previous update (or via Evaluate()) stops on this update unless moving backward (tests/conformance
    // timeline-chain, timeline-end-eval-none-no-act).
    if (pd->wrap_mode == 2 && pd->duration > 0.0 && pd->end_evaluated && pd->time >= pd->duration && delta >= 0.0) {
        if (pd->play_state == 1) stop_or_defer(pd);
        return;
    }

    const double prev = pd->time;
    pd->time += delta;
    const double dur = pd->duration;
    if (dur > 0.0 && pd->wrap_mode == 1) {  // Loop, both ways
        pd->eval_done = false;
        pd->end_evaluated = false;
        if (pd->time >= dur || (delta < 0.0 && pd->time < 0.0)) {
            pd->time = std::fmod(pd->time, dur);
            if (pd->time < 0.0) pd->time += dur;
        }
        evaluate_director_interval(pd, prev, pd->time);
        return;
    }
    if (delta < 0.0 && pd->time < 0.0) pd->time = 0.0;  // Hold and None: a negative speed stops at the start
    if (dur > 0.0 && pd->time >= dur) {
        pd->time = dur;  // Hold stays there; None evaluates at dur (below) and stops now (with ActivationTrack) or next update
        if (pd->wrap_mode != 2) {
            pd->eval_done = false;
            pd->end_evaluated = false;
        }
        const uint64_t epoch_before = pd->play_epoch;
        evaluate_director_interval(pd, prev, pd->time);
        pd = live_director(pd_id);
        if (!pd || pd->destroying || pd->play_state != 1 || pd->play_epoch != epoch_before) return;
        if (pd->wrap_mode == 2) {
            // Unity stops a None timeline with an ActivationTrack (any: bound or not, muted ones aside) on the update
            // it reaches its end, sending stopped before LateUpdate (tests/conformance timeline-chain-activation,
            // timeline-end-eval-none).
            if (has_act) stop_or_defer(pd);
            else {
                pd->eval_done = false;
                pd->end_evaluated = true;
            }
        }
        return;
    }
    pd->eval_done = false;
    pd->end_evaluated = false;
    evaluate_director_interval(pd, prev, pd->time);
}

void director_advance(PlayableDirector* pd, double dt) {
    if (!pd || pd->destroying) return;
    pd->play_epoch++;
    director_advance_impl(pd, dt, nullptr);
}

double director_duration(PlayableDirector* pd) {
    if (!pd) return 0.0;
    ensure_director_parsed(pd);
    return pd->duration;
}

// RebuildGraph destroys the graph there is (its post-playback runs) and makes a new one, also before the first Play;
// playback stays as it was (a stopped director stays stopped, with a valid graph).
void director_rebuild_graph(PlayableDirector* pd) {
    if (!pd || pd->destroying) return;
    const int32_t pd_id = pd->instance_id;
    flush_director_post_playback_for(pd_id);
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    if (pd->graph_active && !release_graph(pd)) return;
    pd = live_director(pd_id);
    if (!pd || pd->destroying) return;
    pd->tracks_parsed = false;
    new_graph(pd);
}

void director_destroyed(PlayableDirector* pd) {
    if (!pd || pd->destroyed) return;
    const int32_t pd_id = pd->instance_id;
    flush_director_post_playback_for(pd_id, /*allow_destroying=*/true);
    pd = live_director(pd_id);
    if (!pd || pd->destroyed) return;
    pd->play_epoch++;
    pd->post_playback_epoch++;
    if (!pd->graph_active) return;
    pd->graph_active = false;
    pd->play_state = 0;
    pd->time_dirty = false;
    pd->eval_pending = false;
    pd->eval_done = false;
    pd->end_evaluated = false;
    release_graph(pd);
}

PlayableGraphHandle director_graph(const PlayableDirector* pd) {
    if (!pd || pd->destroying || pd->destroyed || !pd->graph_active) return {};
    return {intptr_t(pd->instance_id), pd->graph_version};
}

PlayableDirector* director_of_graph(const PlayableGraphHandle& g) {
    if (!g.handle) return nullptr;
    PlayableDirector* pd = live_director(int32_t(g.handle));
    if (!pd || pd->destroying || !pd->graph_active || pd->graph_version != g.version) return nullptr;
    return pd;
}

}  // namespace radical::player

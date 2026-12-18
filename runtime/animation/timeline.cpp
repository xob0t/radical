// See timeline.h.
#include "animation/timeline.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "core/animation_curve.h"
#include "core/det_math.h"

namespace radical::anim {

namespace {

// TimelineClip.EvaluateMixIn / EvaluateMixOut at `perc` (0..1 through the mix): the authored curve, else Timeline's
// defaults, AnimationCurve.EaseInOut(0, 0, 1, 1) in and EaseInOut(0, 1, 1, 0) out.
float mix_weight(const std::shared_ptr<NativeAnimationCurve>& curve, double perc, bool out) {
    if (curve) return std::clamp(curve->evaluate(float(perc)), 0.0f, 1.0f);
    const double x = std::clamp(perc, 0.0, 1.0);
    const float in = float(x * x * (3 - 2 * x));
    return out ? 1.0f - in : in;
}

}  // namespace

bool timeline_clip_at(const PlayableDirector::AnimationClipState& c, double t, bool at_end, double& local,
                      float& weight) {
    weight = 1.0f;
    if (c.infinite) {
        local = std::max(0.0, t - c.start);
        return true;
    }
    const double dur = c.end - c.start;
    if (dur <= 0.0) return false;
    double rel = t - c.start;
    auto extrapolate = [&](int32_t mode) {
        switch (mode) {
            case 1: rel = std::clamp(rel, 0.0, dur); return true;
            case 2:
                rel = std::fmod(rel, dur);
                if (rel < 0) rel += dur;
                return true;
            case 3: {
                double m = std::fmod(rel, 2 * dur);
                if (m < 0) m += 2 * dur;
                rel = m > dur ? 2 * dur - m : m;
                return true;
            }
            case 4: return true;
            default: return false;
        }
    };
    const bool inside = t >= c.start && (t < c.end || (at_end && t <= c.end));
    if (t < c.start) {
        if (t < c.start - c.pre_time || !extrapolate(c.pre_mode)) return false;
        if (c.mix_in > 0.0) weight = mix_weight(c.mix_in_curve, 0.0, false);
    } else if (!inside) {
        if (c.post_time <= 0.0 || t >= c.end + c.post_time || !extrapolate(c.post_mode)) return false;
        if (c.mix_out > 0.0) weight = mix_weight(c.mix_out_curve, 1.0, true);
    } else {
        if (c.mix_in > 0.0 && rel < c.mix_in) weight *= mix_weight(c.mix_in_curve, rel / c.mix_in, false);
        const double out_from = c.end - c.mix_out;
        if (c.mix_out > 0.0 && t > out_from) weight *= mix_weight(c.mix_out_curve, (t - out_from) / c.mix_out, true);
    }
    local = rel * c.time_scale + c.clip_in;
    return true;
}

void calculate_extrapolation_times(std::vector<PlayableDirector::AnimationClipState>& clips) {
    if (clips.empty() || clips[0].infinite) return;
    constexpr double kTimeEpsilon = 1e-14;
    constexpr double kMinExtrapolationTime = kTimeEpsilon * 1000.0;
    std::stable_sort(clips.begin(), clips.end(), [](const PlayableDirector::AnimationClipState& a,
                                                    const PlayableDirector::AnimationClipState& b) {
        return a.start < b.start;
    });
    // Unity Timeline Extrapolation.CalculateExtrapolationTimes():
    // Post-extrapolation is the minimum gap to any later clip, suppressed when another clip spans across end.
    for (size_t i = 0; i < clips.size(); i++) {
        double min_time = std::numeric_limits<double>::infinity();
        for (size_t j = 0; j < clips.size(); j++) {
            if (i == j) continue;
            const double delta = clips[j].start - clips[i].end;
            if (delta >= -kTimeEpsilon && delta < min_time) min_time = std::min(min_time, delta);
            if (clips[j].start <= clips[i].end && clips[j].end > clips[i].end) min_time = 0.0;
        }
        min_time = (min_time <= kMinExtrapolationTime || clips[i].post_mode == 0) ? 0.0 : min_time;
        clips[i].post_time = min_time;
    }
    // Pre-extrapolation: the first clip extrapolates back to 0; later clips fill the gap back to the nearest
    // preceding clip end unless overlapped or that preceding clip has post-extrapolation enabled.
    clips[0].pre_time = clips[0].pre_mode == 0 ? 0.0 : std::max(0.0, clips[0].start);
    for (size_t i = 1; i < clips.size(); i++) {
        double pre = 0.0;
        int prev_clip = -1;
        for (size_t j = 0; j < i; j++) {
            if (clips[j].end > clips[i].start) {
                prev_clip = -1;
                pre = 0.0;
                break;
            }
            const double gap = clips[i].start - clips[j].end;
            if (prev_clip == -1 || gap < pre) {
                pre = gap;
                prev_clip = int(j);
            }
        }
        if (prev_clip >= 0 && clips[size_t(prev_clip)].post_mode != 0) pre = 0.0;
        clips[i].pre_time = (pre <= kMinExtrapolationTime || clips[i].pre_mode == 0) ? 0.0 : pre;
    }
}

Quaternion euler_degrees(const Vector3& e) {
    const float k = 3.14159265358979f / 360.0f;  // half angle, radians
    const detmath::SinCos sx = detmath::sincos(e.x * k), sy = detmath::sincos(e.y * k), sz = detmath::sincos(e.z * k);
    const Quaternion qx{sx.s, 0, 0, sx.c};
    const Quaternion qy{0, sy.s, 0, sy.c};
    const Quaternion qz{0, 0, sz.s, sz.c};
    return qy * qx * qz;
}

bool timeline_root_offset(const TrackOffsetSource& track, const Vector3& clip_position, const Vector3& clip_euler,
                          Vector3& pos, Quaternion& rot) {
    // AnimationTrack.GetOffsetMode: ApplyTransformOffsets -> TransformOffset; Auto -> SceneOffsetLegacy with a
    // controller, TransformOffsetLegacy without. Both transform modes apply the clip's and the track's offsets.
    const bool transform_mode = track.track_offset == 0 || (track.track_offset == 2 && !track.has_controller);
    if (!transform_mode) return false;
    const Quaternion track_rot = euler_degrees(track.euler);
    const Vector3 r = rotate(track_rot, clip_position);
    pos = {track.position.x + r.x, track.position.y + r.y, track.position.z + r.z};
    rot = track_rot * euler_degrees(clip_euler);
    return true;
}

}  // namespace radical::anim

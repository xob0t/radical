// See timeline.h.
#include "animation/timeline.h"

#include <algorithm>
#include <cmath>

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
        if (t > c.end + c.post_time || !extrapolate(c.post_mode)) return false;
        if (c.mix_out > 0.0) weight = mix_weight(c.mix_out_curve, 1.0, true);
    } else {
        if (c.mix_in > 0.0 && rel < c.mix_in) weight *= mix_weight(c.mix_in_curve, rel / c.mix_in, false);
        const double out_from = c.end - c.mix_out;
        if (c.mix_out > 0.0 && t > out_from) weight *= mix_weight(c.mix_out_curve, (t - out_from) / c.mix_out, true);
    }
    local = rel * c.time_scale + c.clip_in;
    return true;
}

bool timeline_clip_interval(const PlayableDirector::AnimationClipState& c, double prev_t, double t, double& prev_local,
                            double& cur_local, bool& fresh) {
    fresh = false;
    if (!(prev_t >= 0.0) || prev_t > t || !(c.time_scale > 0.0)) return false;
    auto in_body = [&](double x) { return x >= c.start && (c.infinite || x <= c.end); };
    if (!in_body(t)) return false;
    cur_local = (t - c.start) * c.time_scale + c.clip_in;
    if (in_body(prev_t)) {
        prev_local = (prev_t - c.start) * c.time_scale + c.clip_in;
        return true;
    }
    // prev_t before the body: an entry only when the clip gave nothing at prev_t. A clip held or looped in
    // pre-extrapolation was already sampled at remapped times, so the step is no single forward interval.
    if (prev_t > c.start) return false;
    double unused = 0.0;
    float w = 0.0f;
    if (c.infinite || timeline_clip_at(c, prev_t, false, unused, w)) return false;  // infinite: held at 0 before
    prev_local = c.clip_in;
    fresh = true;
    return true;
}

Quaternion euler_degrees(const Vector3& e) {
    const float k = 3.14159265358979f / 360.0f;  // half angle, radians
    const Quaternion qx{std::sin(e.x * k), 0, 0, std::cos(e.x * k)};
    const Quaternion qy{0, std::sin(e.y * k), 0, std::cos(e.y * k)};
    const Quaternion qz{0, 0, std::sin(e.z * k), std::cos(e.z * k)};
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

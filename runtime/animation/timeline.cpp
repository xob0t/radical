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

}  // namespace radical::anim

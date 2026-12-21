// MinMaxCurve and MinMaxGradient evaluation (particles/particles.h).
#include <algorithm>
#include <cmath>
#include <mutex>

#include "particles/particles.h"

namespace radical::particles {

// --- Curve ------------------------------------------------------------------------------------------------------

Curve::~Curve() {
    if (cached_native) {
        destroy_animation_curve(reinterpret_cast<intptr_t>(cached_native));
        cached_native = nullptr;
    }
}

Curve::Curve(const Curve& o)
    : keys(o.keys),
      segs(o.segs),
      first_time(o.first_time),
      last_time(o.last_time),
      first_value(o.first_value),
      last_value(o.last_value),
      cached_native(nullptr) {}

Curve& Curve::operator=(const Curve& o) {
    if (this == &o) return *this;
    keys = o.keys;
    segs = o.segs;
    first_time = o.first_time;
    last_time = o.last_time;
    first_value = o.first_value;
    last_value = o.last_value;
    sync_cached_native();
    return *this;
}

Curve::Curve(Curve&& o) noexcept
    : keys(std::move(o.keys)),
      segs(std::move(o.segs)),
      first_time(o.first_time),
      last_time(o.last_time),
      first_value(o.first_value),
      last_value(o.last_value),
      cached_native(o.cached_native) {
    o.cached_native = nullptr;
}

Curve& Curve::operator=(Curve&& o) noexcept {
    if (this == &o) return *this;
    if (cached_native) destroy_animation_curve(reinterpret_cast<intptr_t>(cached_native));
    keys = std::move(o.keys);
    segs = std::move(o.segs);
    first_time = o.first_time;
    last_time = o.last_time;
    first_value = o.first_value;
    last_value = o.last_value;
    cached_native = o.cached_native;
    o.cached_native = nullptr;
    return *this;
}

void Curve::sync_cached_native() {
    if (!cached_native) return;
    if (keys.empty()) {
        destroy_animation_curve(reinterpret_cast<intptr_t>(cached_native));
        cached_native = nullptr;
        return;
    }
    if (std::shared_ptr<NativeAnimationCurve> nc =
            acquire_animation_curve(reinterpret_cast<intptr_t>(cached_native))) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(nc->mutex);
        nc->keys = keys;
        nc->pre_wrap_mode = 8;
        nc->post_wrap_mode = 8;
        nc->rotation_order = 4;
    } else {
        cached_native = nullptr;
    }
}

NativeAnimationCurve* Curve::native_curve() const {
    if (keys.empty()) return nullptr;
    if (cached_native) {
        if (animation_curve_from_ptr(reinterpret_cast<intptr_t>(cached_native))) return cached_native;
        cached_native = nullptr;
    }
    cached_native = create_animation_curve(keys.data(), keys.size());
    return cached_native;
}

void Curve::set_keys(std::vector<NativeKeyframe> k) {
    std::stable_sort(k.begin(), k.end(), [](const NativeKeyframe& a, const NativeKeyframe& b) { return a.time < b.time; });
    keys = std::move(k);
    segs.clear();
    if (keys.empty()) {
        first_time = last_time = first_value = last_value = 0;
        sync_cached_native();
        return;
    }
    first_time = keys.front().time;
    last_time = keys.back().time;
    first_value = keys.front().value;
    last_value = keys.back().value;
    segs.reserve(keys.size() > 1 ? keys.size() - 1 : 0);
    for (size_t i = 0; i + 1 < keys.size(); i++) {
        const NativeKeyframe& a = keys[i];
        const NativeKeyframe& b = keys[i + 1];
        const float dt = b.time - a.time;
        if (!(dt > 0)) continue;
        Seg s;
        s.t0 = a.time;
        s.inv_dt = 1.0f / dt;
        s.c0 = a.value;
        if (std::isinf(a.out_tangent) || std::isinf(b.in_tangent)) {
            // A stepped key holds its value to the next key.
            segs.push_back(s);
            continue;
        }
        // Hermite basis expanded in u: v0*h00 + dt*m0*h10 + v1*h01 + dt*m1*h11.
        const float m0 = a.out_tangent * dt, m1 = b.in_tangent * dt;
        s.c1 = m0;
        s.c2 = -3 * a.value - 2 * m0 + 3 * b.value - m1;
        s.c3 = 2 * a.value + m0 - 2 * b.value + m1;
        segs.push_back(s);
    }
    sync_cached_native();
}

float Curve::max_value() const {
    float m = 0;
    bool any = false;
    for (const NativeKeyframe& k : keys) {
        m = any ? std::max(m, k.value) : k.value;
        any = true;
    }
    return m;
}

float MinMaxCurve::max_value() const {
    switch (mode) {
        case kConstant: return scalar;
        case kCurve: return max_curve().max_value() * scalar;
        case kTwoCurves: return std::max(min_curve().max_value(), max_curve().max_value()) * scalar;
        default: return std::max(scalar, min_scalar);
    }
}

// --- Gradient ---------------------------------------------------------------------------------------------------

Gradient::Gradient() {
    colors[0] = colors[1] = {1, 1, 1, 1};
    color_times[1] = 1;
    alphas[0] = alphas[1] = 1;
    alpha_times[1] = 1;
}

namespace {

// The keys around t (keys in time order, as Unity keeps them): lo, hi and the fraction between them.
void bracket(const float* times, int n, bool fixed, float t, int& lo, int& hi, float& f) {
    f = 0;
    if (n <= 1 || t <= times[0]) {
        lo = hi = 0;
        return;
    }
    if (t >= times[n - 1]) {
        lo = hi = n - 1;
        return;
    }
    int i = 0;
    while (i + 1 < n && times[i + 1] < t) i++;
    if (fixed) {
        lo = hi = i + 1;  // Fixed: the next key's value holds up to it
        return;
    }
    lo = i;
    hi = i + 1;
    const float span = times[hi] - times[lo];
    f = span > 0 ? (t - times[lo]) / span : 0;
}

}  // namespace

Color Gradient::eval(float t) const {
    const bool fixed = mode == 1;
    int lo, hi;
    float f;
    const int nc = std::clamp<int>(color_count, 1, 8), na = std::clamp<int>(alpha_count, 1, 8);
    bracket(color_times, nc, fixed, t, lo, hi, f);
    Color c;
    c.r = colors[lo].r + (colors[hi].r - colors[lo].r) * f;
    c.g = colors[lo].g + (colors[hi].g - colors[lo].g) * f;
    c.b = colors[lo].b + (colors[hi].b - colors[lo].b) * f;
    bracket(alpha_times, na, fixed, t, lo, hi, f);
    c.a = alphas[lo] + (alphas[hi] - alphas[lo]) * f;
    return c;
}

Color MinMaxGradient::eval(float t, float r) const {
    switch (mode) {
        case kColor: return max_color;
        case kGradient: return max_gradient().eval(t);
        case kTwoColors:
            return {min_color.r + (max_color.r - min_color.r) * r, min_color.g + (max_color.g - min_color.g) * r,
                    min_color.b + (max_color.b - min_color.b) * r, min_color.a + (max_color.a - min_color.a) * r};
        case kTwoGradients: {
            Color a = min_gradient().eval(t), b = max_gradient().eval(t);
            return {a.r + (b.r - a.r) * r, a.g + (b.g - a.g) * r, a.b + (b.b - a.b) * r, a.a + (b.a - a.a) * r};
        }
        default: return max_gradient().eval(r);  // RandomColor: a random point of the gradient
    }
}

// --- Random -----------------------------------------------------------------------------------------------------

void Rand::seed(uint32_t s) {
    // UnityEngine.Random's InitState.
    x = s;
    y = x * 1812433253u + 1u;
    z = y * 1812433253u + 1u;
    w = z * 1812433253u + 1u;
}

}  // namespace radical::particles

// LineRenderer and TrailRenderer icalls (render/line.h): the positions (a trail's points), widths, colours and the
// shared settings. Both widthCurve (AnimationCurve) and colorGradient (Gradient) copy keys both ways; BakeMesh and
// Simplify stay stubs. startWidth, endWidth, startColor and endColor read and write the curve's and gradient's ends.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "bindings/direct.h"
#include "core/gradient.h"
#include "player/player.h"
#include "render/line.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

namespace {

LineRenderer* line(intptr_t self) { return object_cast<LineRenderer>(self); }
TrailRenderer* trail(intptr_t self) { return object_cast<TrailRenderer>(self); }

// The width curve's first or last key: setting startWidth on a 1-key curve updates key 0 in place (matching Unity),
// whereas setting endWidth on a 1-key curve splits it into 2 keys at t=0 and t=1.
NativeKeyframe& width_end(LineParameters* r, bool end) {
    if (r->width_curve.empty()) {
        NativeKeyframe k0{};
        k0.time = 0;
        k0.value = 1;
        k0.in_weight = k0.out_weight = 1.0f / 3;
        if (!end) {
            r->width_curve.set_keys({k0});
        } else {
            NativeKeyframe k1 = k0;
            k1.time = 1;
            r->width_curve.set_keys({k0, k1});
        }
    } else if (end && r->width_curve.keys.size() == 1) {
        NativeKeyframe k1 = r->width_curve.keys[0];
        k1.time = 1;
        std::vector<NativeKeyframe> k = r->width_curve.keys;
        k[0].time = 0;
        k.push_back(k1);
        r->width_curve.set_keys(k);
    }
    return end ? r->width_curve.keys.back() : r->width_curve.keys.front();
}

void set_width_end(const Object* obj, LineParameters* r, bool end, float v) {
    (void)obj;
    NativeKeyframe& k = width_end(r, end);
    k.value = v / r->width_multiplier;
    std::vector<NativeKeyframe> keys = r->width_curve.keys;
    r->width_curve.set_keys(keys);
}

float quantize_color8(float f) {
    if (std::isnan(f)) return 0.0f;
    constexpr float kInv255 = 1.0f / 255.0f;
    return float(uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f)) * kInv255;
}

float quantize_time16(float t) {
    if (std::isnan(t)) return 0.0f;
    return float(uint16_t(std::lround(std::clamp(t, 0.0f, 1.0f) * 65535.0f))) / 65535.0f;
}

Color color_end(const LineParameters* r, bool end) {
    const particles::Gradient& g = r->color_gradient;
    const int nc = std::clamp<int>(g.color_count, 1, 8), na = std::clamp<int>(g.alpha_count, 1, 8);
    const int ci = end ? nc - 1 : 0, ai = end ? na - 1 : 0;
    return {quantize_color8(g.colors[ci].r), quantize_color8(g.colors[ci].g), quantize_color8(g.colors[ci].b),
            quantize_color8(g.alphas[ai])};
}

void set_color_end(LineParameters* r, bool end, const Color& c) {
    particles::Gradient& g = r->color_gradient;
    g.color_count = uint8_t(std::clamp<int>(g.color_count, 1, 8));
    g.alpha_count = uint8_t(std::clamp<int>(g.alpha_count, 1, 8));
    if (end && g.color_count == 1) {
        g.colors[1] = g.colors[0];
        g.color_times[0] = 0;
        g.color_times[1] = 1;
        g.color_count = 2;
    }
    if (end && g.alpha_count == 1) {
        g.alphas[1] = g.alphas[0];
        g.alpha_times[0] = 0;
        g.alpha_times[1] = 1;
        g.alpha_count = 2;
    }
    const int ci = end ? g.color_count - 1 : 0, ai = end ? g.alpha_count - 1 : 0;
    g.colors[ci] = {quantize_color8(c.r), quantize_color8(c.g), quantize_color8(c.b), 1};
    g.alphas[ai] = quantize_color8(c.a);
}

intptr_t color_gradient_copy(const LineParameters* r) {
    NativeGradient ng;
    if (r) {
        const particles::Gradient& g = r->color_gradient;
        ng.mode = int32_t(g.mode);
        ng.color_count = uint8_t(std::clamp<int>(g.color_count, 1, 8));
        ng.alpha_count = uint8_t(std::clamp<int>(g.alpha_count, 1, 8));
        for (int i = 0; i < ng.color_count; ++i) {
            ng.colors[i] = {g.colors[i].r, g.colors[i].g, g.colors[i].b, 1.0f};
            ng.color_times[i] = g.color_times[i];
        }
        for (int i = 0; i < ng.alpha_count; ++i) {
            ng.alphas[i] = g.alphas[i];
            ng.alpha_times[i] = g.alpha_times[i];
        }
    }
    return create_gradient(ng);
}

void set_color_gradient(LineParameters* r, intptr_t handle) {
    if (!r) return;
    NativeGradient ng;
    if (!copy_gradient(handle, ng)) return;
    particles::Gradient& g = r->color_gradient;
    g.mode = uint8_t(std::clamp<int32_t>(ng.mode, 0, 2));
    g.color_count = uint8_t(std::clamp<int>(ng.color_count, 1, 8));
    g.alpha_count = uint8_t(std::clamp<int>(ng.alpha_count, 1, 8));
    for (int i = 0; i < g.color_count; ++i) {
        g.colors[i] = {ng.colors[i].r, ng.colors[i].g, ng.colors[i].b, 1.0f};
        g.color_times[i] = quantize_time16(ng.color_times[i]);
    }
    for (int i = 0; i < g.alpha_count; ++i) {
        g.alphas[i] = ng.alphas[i];
        g.alpha_times[i] = quantize_time16(ng.alpha_times[i]);
    }
}

intptr_t width_curve_copy(const LineParameters* r) {
    if (!r) return create_animation_curve();
    return create_animation_curve(r->width_curve.keys.data(), r->width_curve.keys.size());
}

void set_width_curve(LineParameters* r, intptr_t curve) {
    if (!r) return;
    std::vector<NativeKeyframe> keys;
    if (std::shared_ptr<NativeAnimationCurve> nc = acquire_animation_curve(curve)) {
        std::lock_guard<NativeAnimationCurve::Mutex> lock(nc->mutex);
        keys = nc->keys;
    }
    r->width_curve.set_keys(keys);
}

// A trail's positions, oldest first; `visible` leaves out points older than its time (not yet dropped this frame).
size_t copy_trail_positions(TrailRenderer* r, Vector3* out, size_t cap, bool visible) {
    if (!r || !out) return 0;
    const float now = float(player::state.time);
    size_t n = 0;
    for (const TrailRenderer::Point& pt : r->points) {
        if (n >= cap) break;
        if (visible && now - pt.time > r->time) continue;
        out[n++] = pt.position;
    }
    return n;
}

void set_trail_positions(TrailRenderer* r, const Vector3* src, size_t n) {
    if (!r) return;
    const float now = float(player::state.time);
    r->points.resize(n, TrailRenderer::Point{{0, 0, 0}, now});
    for (size_t i = 0; i < n; i++) r->points[i].position = src[i];
    if (!n) return;
    if (!r->had_points) r->last_moved_time = now;
    r->last_point_position = src[n - 1];
    r->had_points = true;
}

void add_trail_positions(TrailRenderer* r, const Vector3* src, size_t n) {
    if (!r) return;
    const float now = float(player::state.time);
    for (size_t i = 0; i < n; i++) r->points.push_back({src[i], now});
    if (n) {
        r->last_moved_time = now;
        r->last_point_position = src[n - 1];
        r->had_points = true;
    }
}

}  // namespace

RADICAL_ICALL("UnityEngine.LineRenderer::get_positionCount_Injected(System.IntPtr)", int32_t, line_get_position_count,
              (intptr_t self)) {
    LineRenderer* r = line(self);
    return r ? int32_t(r->positions.size()) : 0;
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_positionCount_Injected(System.IntPtr,System.Int32)", void,
              line_set_position_count, (intptr_t self, int32_t n)) {
    if (LineRenderer* r = line(self)) {
        r->positions.resize(size_t(std::max(0, n)), Vector3{0, 0, 0});
        r->invalidate_bounds();
    }
}

RADICAL_ICALL("UnityEngine.LineRenderer::GetPosition_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&)", void,
              line_get_position, (intptr_t self, int32_t i, Vector3* out)) {
    LineRenderer* r = line(self);
    if (!out) return;
    *out = r && i >= 0 && size_t(i) < r->positions.size() ? r->positions[size_t(i)] : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.LineRenderer::SetPosition_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&)", void,
              line_set_position, (intptr_t self, int32_t i, const Vector3* p)) {
    LineRenderer* r = line(self);
    if (r && p && i >= 0 && size_t(i) < r->positions.size()) {
        r->positions[size_t(i)] = *p;
        r->invalidate_bounds();
    }
}

// GetPositions(Vector3[]): fills as many as fit, returns the count copied.
RADICAL_ICALL("UnityEngine.LineRenderer::GetPositions_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              int32_t, line_get_positions, (intptr_t self, BlittableArrayWrapper* w)) {
    LineRenderer* r = line(self);
    if (!r || !w || !w->data || w->size <= 0) return 0;
    const size_t n = std::min(size_t(w->size), r->positions.size());
    std::memcpy(w->data, r->positions.data(), n * sizeof(Vector3));
    return int32_t(n);
}

// SetPositions(Vector3[]): up to positionCount of them.
RADICAL_ICALL("UnityEngine.LineRenderer::SetPositions_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, line_set_positions, (intptr_t self, ManagedSpanWrapper* span)) {
    LineRenderer* r = line(self);
    if (!r || !span || !span->begin || span->length <= 0) return;
    const size_t n = std::min(size_t(span->length), r->positions.size());
    std::memcpy(r->positions.data(), span->begin, n * sizeof(Vector3));
    r->invalidate_bounds();
}

// Get/SetPositions(NativeArray<Vector3>) and (NativeSlice<Vector3>): the container's pointer and its length.
RADICAL_ICALL("UnityEngine.LineRenderer::GetPositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              int32_t, line_get_positions_native, (intptr_t self, intptr_t data, int32_t count)) {
    LineRenderer* r = line(self);
    if (!r || !data || count <= 0) return 0;
    const size_t n = std::min(size_t(count), r->positions.size());
    std::memcpy(reinterpret_cast<void*>(data), r->positions.data(), n * sizeof(Vector3));
    return int32_t(n);
}

RADICAL_ICALL("UnityEngine.LineRenderer::SetPositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              void, line_set_positions_native, (intptr_t self, intptr_t data, int32_t count)) {
    LineRenderer* r = line(self);
    if (!r || !data || count <= 0) return;
    const size_t n = std::min(size_t(count), r->positions.size());
    std::memcpy(r->positions.data(), reinterpret_cast<const void*>(data), n * sizeof(Vector3));
    r->invalidate_bounds();
}

#define LINE_PARAMETER_ICALLS(CLS, GET, P)                                                                          \
    RADICAL_ICALL("UnityEngine." #CLS "::get_widthMultiplier_Injected(System.IntPtr)", float, P##_get_width_multiplier, \
                  (intptr_t self)) {                                                                                \
        CLS* r = GET(self);                                                                                         \
        return r ? r->width_multiplier : 1;                                                                         \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_widthMultiplier_Injected(System.IntPtr,System.Single)", void,           \
                  P##_set_width_multiplier, (intptr_t self, float v)) {                                             \
        if (CLS* r = GET(self); r && r->width_multiplier != v) {                                                    \
            r->width_multiplier = v;                                                                                \
            note_anim_target_write(r, AnimWriteDomain::FloatField);                                                 \
        }                                                                                                           \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::get_startWidth_Injected(System.IntPtr)", float, P##_get_start_width,        \
                  (intptr_t self)) {                                                                                \
        CLS* r = GET(self);                                                                                         \
        return r ? r->width_at(0) : 0;                                                                              \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_startWidth_Injected(System.IntPtr,System.Single)", void,                \
                  P##_set_start_width, (intptr_t self, float v)) {                                                  \
        if (CLS* r = GET(self)) set_width_end(r, r, false, v);                                                      \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::get_endWidth_Injected(System.IntPtr)", float, P##_get_end_width,            \
                  (intptr_t self)) {                                                                                \
        CLS* r = GET(self);                                                                                         \
        return r ? r->width_at(1) : 0;                                                                              \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_endWidth_Injected(System.IntPtr,System.Single)", void, P##_set_end_width, \
                  (intptr_t self, float v)) {                                                                       \
        if (CLS* r = GET(self)) set_width_end(r, r, true, v);                                                       \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::get_startColor_Injected(System.IntPtr,UnityEngine.Color&)", void,           \
                  P##_get_start_color, (intptr_t self, Color* out)) {                                               \
        CLS* r = GET(self);                                                                                         \
        if (out) *out = r ? color_end(r, false) : Color{1, 1, 1, 1};                                                \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_startColor_Injected(System.IntPtr,UnityEngine.Color&)", void,           \
                  P##_set_start_color, (intptr_t self, const Color* c)) {                                           \
        if (CLS* r = GET(self); r && c) set_color_end(r, false, *c);                                                \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::get_endColor_Injected(System.IntPtr,UnityEngine.Color&)", void,             \
                  P##_get_end_color, (intptr_t self, Color* out)) {                                                 \
        CLS* r = GET(self);                                                                                         \
        if (out) *out = r ? color_end(r, true) : Color{1, 1, 1, 1};                                                 \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_endColor_Injected(System.IntPtr,UnityEngine.Color&)", void,             \
                  P##_set_end_color, (intptr_t self, const Color* c)) {                                             \
        if (CLS* r = GET(self); r && c) set_color_end(r, true, *c);                                                 \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::GetWidthCurveCopy_Injected(System.IntPtr)", intptr_t, P##_get_width_curve,  \
                  (intptr_t self)) {                                                                                \
        return width_curve_copy(GET(self));                                                                         \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::SetWidthCurve_Injected(System.IntPtr,System.IntPtr)", void,                 \
                  P##_set_width_curve, (intptr_t self, intptr_t curve)) {                                           \
        set_width_curve(GET(self), curve);                                                                          \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::GetColorGradientCopy_Injected(System.IntPtr)", intptr_t,                   \
                  P##_get_color_gradient, (intptr_t self)) {                                                        \
        return color_gradient_copy(GET(self));                                                                      \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::SetColorGradient_Injected(System.IntPtr,System.IntPtr)", void,             \
                  P##_set_color_gradient, (intptr_t self, intptr_t grad)) {                                         \
        set_color_gradient(GET(self), grad);                                                                        \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::get_textureScale_Injected(System.IntPtr,UnityEngine.Vector2&)", void,       \
                  P##_get_texture_scale, (intptr_t self, Vector2* out)) {                                           \
        CLS* r = GET(self);                                                                                         \
        if (out) *out = r ? r->texture_scale : Vector2{1, 1};                                                       \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_textureScale_Injected(System.IntPtr,UnityEngine.Vector2&)", void,       \
                  P##_set_texture_scale, (intptr_t self, const Vector2* v)) {                                       \
        if (CLS* r = GET(self); r && v) r->texture_scale = *v;                                                      \
    }

#define LINE_FIELD(CLS, GET, name, type, member, setter_type, P)                                                     \
    RADICAL_ICALL("UnityEngine." #CLS "::get_" name "_Injected(System.IntPtr)", type, P##_get_##member,              \
                  (intptr_t self)) {                                                                                \
        CLS* r = GET(self);                                                                                         \
        return r ? type(r->member) : type{};                                                                        \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine." #CLS "::set_" name "_Injected(System.IntPtr," setter_type ")", void,                \
                  P##_set_##member, (intptr_t self, type v)) {                                                      \
        if (CLS* r = GET(self); r && r->member != v) {                                                              \
            r->member = v;                                                                                          \
            note_anim_target_write(r, AnimWriteDomain::FloatField);                                                 \
            note_anim_target_write(r, AnimWriteDomain::RenderProp);                                                 \
        }                                                                                                           \
    }

#define LINE_PARAMETER_FIELDS(CLS, GET, P)                                                                           \
    LINE_FIELD(CLS, GET, "alignment", int32_t, alignment, "UnityEngine.LineAlignment", P)                            \
    LINE_FIELD(CLS, GET, "textureMode", int32_t, texture_mode, "UnityEngine.LineTextureMode", P)                     \
    LINE_FIELD(CLS, GET, "numCornerVertices", int32_t, corner_vertices, "System.Int32", P)                           \
    LINE_FIELD(CLS, GET, "numCapVertices", int32_t, cap_vertices, "System.Int32", P)                                 \
    LINE_FIELD(CLS, GET, "shadowBias", float, shadow_bias, "System.Single", P)                                       \
    LINE_FIELD(CLS, GET, "generateLightingData", bool, generate_lighting_data, "System.Boolean", P)                  \
    LINE_FIELD(CLS, GET, "applyActiveColorSpace", bool, apply_active_color_space, "System.Boolean", P)               \
    LINE_FIELD(CLS, GET, "maskInteraction", int32_t, mask_interaction, "UnityEngine.SpriteMaskInteraction", P)

LINE_PARAMETER_ICALLS(LineRenderer, line, line)
LINE_PARAMETER_FIELDS(LineRenderer, line, line)
LINE_FIELD(LineRenderer, line, "useWorldSpace", bool, use_world_space, "System.Boolean", line)
LINE_FIELD(LineRenderer, line, "loop", bool, loop, "System.Boolean", line)

LINE_PARAMETER_ICALLS(TrailRenderer, trail, trail)
LINE_PARAMETER_FIELDS(TrailRenderer, trail, trail)
LINE_FIELD(TrailRenderer, trail, "time", float, time, "System.Single", trail)
LINE_FIELD(TrailRenderer, trail, "minVertexDistance", float, min_vertex_distance, "System.Single", trail)
LINE_FIELD(TrailRenderer, trail, "autodestruct", bool, autodestruct, "System.Boolean", trail)
LINE_FIELD(TrailRenderer, trail, "emitting", bool, emitting, "System.Boolean", trail)

RADICAL_DIRECT_PROP("UnityEngine.TrailRenderer", widthMultiplier, float, "System.Single", trail_get_width_multiplier,
                    trail_set_width_multiplier)
RADICAL_DIRECT_SET("UnityEngine.TrailRenderer::set_time(System.Single)", trail_set_time_direct, trail_set_time, float)

// Unity 2020 direct LineRenderer icalls (managed receiver).
RADICAL_DIRECT_SET("UnityEngine.LineRenderer::set_positionCount(System.Int32)", line_set_position_count_direct,
                   line_set_position_count, int32_t)
RADICAL_DIRECT_SET("UnityEngine.LineRenderer::set_startWidth(System.Single)", line_set_start_width_direct,
                   line_set_start_width, float)
RADICAL_DIRECT_SET("UnityEngine.LineRenderer::set_endWidth(System.Single)", line_set_end_width_direct,
                   line_set_end_width, float)
RADICAL_DIRECT_VOID2("UnityEngine.LineRenderer::SetPosition_Injected(System.Int32,UnityEngine.Vector3&)",
                     line_set_position_direct, line_set_position, int32_t, const Vector3*)

RADICAL_ICALL("UnityEngine.LineRenderer::SetPositions(UnityEngine.Vector3[])", void, line_set_positions_direct,
              (Il2CppObject* self, Il2CppArray* positions)) {
    if (!positions) return;
    ManagedSpanWrapper span{managed::array_data(positions), int32_t(il2cpp::il2cpp_array_length(positions))};
    line_set_positions(managed::cached_ptr(self), &span);
}

// --- TrailRenderer's points ----------------------------------------------------------------------------------------

RADICAL_ICALL("UnityEngine.TrailRenderer::get_positionCount_Injected(System.IntPtr)", int32_t, trail_get_position_count,
              (intptr_t self)) {
    TrailRenderer* r = trail(self);
    return r ? int32_t(r->points.size()) : 0;
}

RADICAL_ICALL("UnityEngine.TrailRenderer::GetPosition_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&)", void,
              trail_get_position, (intptr_t self, int32_t i, Vector3* out)) {
    TrailRenderer* r = trail(self);
    if (!out) return;
    *out = r && i >= 0 && size_t(i) < r->points.size() ? r->points[size_t(i)].position : Vector3{0, 0, 0};
}

RADICAL_ICALL("UnityEngine.TrailRenderer::SetPosition_Injected(System.IntPtr,System.Int32,UnityEngine.Vector3&)", void,
              trail_set_position, (intptr_t self, int32_t i, const Vector3* p)) {
    TrailRenderer* r = trail(self);
    if (r && p && i >= 0 && size_t(i) < r->points.size()) r->points[size_t(i)].position = *p;
}

RADICAL_ICALL("UnityEngine.TrailRenderer::GetPositions_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
              int32_t, trail_get_positions, (intptr_t self, BlittableArrayWrapper* w)) {
    if (!w || !w->data || w->size <= 0) return 0;
    return int32_t(copy_trail_positions(trail(self), static_cast<Vector3*>(w->data), size_t(w->size), false));
}

RADICAL_ICALL(
    "UnityEngine.TrailRenderer::GetVisiblePositions_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)",
    int32_t, trail_get_visible_positions, (intptr_t self, BlittableArrayWrapper* w)) {
    if (!w || !w->data || w->size <= 0) return 0;
    return int32_t(copy_trail_positions(trail(self), static_cast<Vector3*>(w->data), size_t(w->size), true));
}

RADICAL_ICALL("UnityEngine.TrailRenderer::GetPositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              int32_t, trail_get_positions_native, (intptr_t self, intptr_t data, int32_t count)) {
    if (!data || count <= 0) return 0;
    return int32_t(copy_trail_positions(trail(self), reinterpret_cast<Vector3*>(data), size_t(count), false));
}

RADICAL_ICALL(
    "UnityEngine.TrailRenderer::GetVisiblePositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)",
    int32_t, trail_get_visible_positions_native, (intptr_t self, intptr_t data, int32_t count)) {
    if (!data || count <= 0) return 0;
    return int32_t(copy_trail_positions(trail(self), reinterpret_cast<Vector3*>(data), size_t(count), true));
}

// SetPositions replaces the trail's points (new ones made now); AddPosition(s) adds points at its end, made now.
RADICAL_ICALL("UnityEngine.TrailRenderer::SetPositions_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, trail_set_positions, (intptr_t self, ManagedSpanWrapper* span)) {
    if (!span || span->length < 0 || (span->length > 0 && !span->begin)) return;
    set_trail_positions(trail(self), static_cast<const Vector3*>(span->begin), size_t(span->length));
}

RADICAL_ICALL("UnityEngine.TrailRenderer::SetPositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              void, trail_set_positions_native, (intptr_t self, intptr_t data, int32_t count)) {
    if (count < 0 || (count > 0 && !data)) return;
    set_trail_positions(trail(self), reinterpret_cast<const Vector3*>(data), size_t(count));
}

RADICAL_ICALL("UnityEngine.TrailRenderer::AddPosition_Injected(System.IntPtr,UnityEngine.Vector3&)", void,
              trail_add_position, (intptr_t self, const Vector3* p)) {
    if (p) add_trail_positions(trail(self), p, 1);
}

RADICAL_ICALL("UnityEngine.TrailRenderer::AddPositions_Injected(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&)",
              void, trail_add_positions, (intptr_t self, ManagedSpanWrapper* span)) {
    if (!span || !span->begin || span->length <= 0) return;
    add_trail_positions(trail(self), static_cast<const Vector3*>(span->begin), size_t(span->length));
}

RADICAL_ICALL("UnityEngine.TrailRenderer::AddPositionsWithNativeContainer_Injected(System.IntPtr,System.IntPtr,System.Int32)",
              void, trail_add_positions_native, (intptr_t self, intptr_t data, int32_t count)) {
    if (!data || count <= 0) return;
    add_trail_positions(trail(self), reinterpret_cast<const Vector3*>(data), size_t(count));
}

RADICAL_ICALL("UnityEngine.TrailRenderer::Clear_Injected(System.IntPtr)", void, trail_clear, (intptr_t self)) {
    if (TrailRenderer* r = trail(self)) {
        r->points.clear();
        r->had_points = false;
    }
}

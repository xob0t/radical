// LineRenderer icalls (render/line.h): the positions, widths, colours and the line's settings. The width curve and
// colour gradient as AnimationCurve / Gradient objects (Get*Copy, Set*) and BakeMesh / Simplify stay stubs; startWidth,
// endWidth, startColor and endColor read and write the curve's and gradient's ends.
#include <algorithm>
#include <cstring>

#include "render/line.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

using namespace radical;
using namespace radical::render;
using managed::BlittableArrayWrapper;
using managed::ManagedSpanWrapper;

namespace {

LineRenderer* line(intptr_t self) { return object_cast<LineRenderer>(self); }

// The width curve's first or last key, made if the curve is empty (a constant 1 over the line).
NativeKeyframe& width_end(LineRenderer* r, bool end) {
    if (r->width_curve.empty()) {
        NativeKeyframe k0{}, k1{};
        k0.time = 0;
        k0.value = 1;
        k1.time = 1;
        k1.value = 1;
        k0.in_weight = k0.out_weight = k1.in_weight = k1.out_weight = 1.0f / 3;
        r->width_curve.set_keys({k0, k1});
    } else if (r->width_curve.keys.size() == 1) {
        NativeKeyframe k1 = r->width_curve.keys[0];
        k1.time = 1;
        std::vector<NativeKeyframe> k = r->width_curve.keys;
        k[0].time = 0;
        k.push_back(k1);
        r->width_curve.set_keys(k);
    }
    return end ? r->width_curve.keys.back() : r->width_curve.keys.front();
}

void set_width_end(LineRenderer* r, bool end, float v) {
    NativeKeyframe& k = width_end(r, end);
    k.value = r->width_multiplier != 0 ? v / r->width_multiplier : v;
    if (r->width_multiplier == 0) r->width_multiplier = 1;
    std::vector<NativeKeyframe> keys = r->width_curve.keys;
    r->width_curve.set_keys(keys);
}

Color color_end(const LineRenderer* r, bool end) {
    const particles::Gradient& g = r->color_gradient;
    const int ci = end ? g.color_count - 1 : 0, ai = end ? g.alpha_count - 1 : 0;
    return {g.colors[ci].r, g.colors[ci].g, g.colors[ci].b, g.alphas[ai]};
}

void set_color_end(LineRenderer* r, bool end, const Color& c) {
    particles::Gradient& g = r->color_gradient;
    const int ci = end ? g.color_count - 1 : 0, ai = end ? g.alpha_count - 1 : 0;
    g.colors[ci] = {c.r, c.g, c.b, 1};
    g.alphas[ai] = c.a;
}

}  // namespace

RADICAL_ICALL("UnityEngine.LineRenderer::get_positionCount_Injected(System.IntPtr)", int32_t, line_get_position_count,
              (intptr_t self)) {
    LineRenderer* r = line(self);
    return r ? int32_t(r->positions.size()) : 0;
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_positionCount_Injected(System.IntPtr,System.Int32)", void,
              line_set_position_count, (intptr_t self, int32_t n)) {
    if (LineRenderer* r = line(self)) r->positions.resize(size_t(std::max(0, n)), Vector3{0, 0, 0});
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
    if (r && p && i >= 0 && size_t(i) < r->positions.size()) r->positions[size_t(i)] = *p;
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
}

RADICAL_ICALL("UnityEngine.LineRenderer::get_widthMultiplier_Injected(System.IntPtr)", float, line_get_width_multiplier,
              (intptr_t self)) {
    LineRenderer* r = line(self);
    return r ? r->width_multiplier : 1;
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_widthMultiplier_Injected(System.IntPtr,System.Single)", void,
              line_set_width_multiplier, (intptr_t self, float v)) {
    if (LineRenderer* r = line(self)) r->width_multiplier = v;
}

RADICAL_ICALL("UnityEngine.LineRenderer::get_startWidth_Injected(System.IntPtr)", float, line_get_start_width,
              (intptr_t self)) {
    LineRenderer* r = line(self);
    return r ? r->width_at(0) : 0;
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_startWidth_Injected(System.IntPtr,System.Single)", void, line_set_start_width,
              (intptr_t self, float v)) {
    if (LineRenderer* r = line(self)) set_width_end(r, false, v);
}

RADICAL_ICALL("UnityEngine.LineRenderer::get_endWidth_Injected(System.IntPtr)", float, line_get_end_width, (intptr_t self)) {
    LineRenderer* r = line(self);
    return r ? r->width_at(1) : 0;
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_endWidth_Injected(System.IntPtr,System.Single)", void, line_set_end_width,
              (intptr_t self, float v)) {
    if (LineRenderer* r = line(self)) set_width_end(r, true, v);
}

RADICAL_ICALL("UnityEngine.LineRenderer::get_startColor_Injected(System.IntPtr,UnityEngine.Color&)", void,
              line_get_start_color, (intptr_t self, Color* out)) {
    LineRenderer* r = line(self);
    if (out) *out = r ? color_end(r, false) : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_startColor_Injected(System.IntPtr,UnityEngine.Color&)", void,
              line_set_start_color, (intptr_t self, const Color* c)) {
    if (LineRenderer* r = line(self); r && c) set_color_end(r, false, *c);
}

RADICAL_ICALL("UnityEngine.LineRenderer::get_endColor_Injected(System.IntPtr,UnityEngine.Color&)", void, line_get_end_color,
              (intptr_t self, Color* out)) {
    LineRenderer* r = line(self);
    if (out) *out = r ? color_end(r, true) : Color{1, 1, 1, 1};
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_endColor_Injected(System.IntPtr,UnityEngine.Color&)", void, line_set_end_color,
              (intptr_t self, const Color* c)) {
    if (LineRenderer* r = line(self); r && c) set_color_end(r, true, *c);
}

#define LINE_FIELD(name, type, member, setter_type, getter, setter)                                                   \
    RADICAL_ICALL("UnityEngine.LineRenderer::get_" name "_Injected(System.IntPtr)", type, getter, (intptr_t self)) {  \
        LineRenderer* r = line(self);                                                                              \
        return r ? type(r->member) : type{};                                                                       \
    }                                                                                                               \
    RADICAL_ICALL("UnityEngine.LineRenderer::set_" name "_Injected(System.IntPtr," setter_type ")", void, setter,     \
                  (intptr_t self, type v)) {                                                                        \
        if (LineRenderer* r = line(self)) r->member = v;                                                            \
    }

LINE_FIELD("useWorldSpace", bool, use_world_space, "System.Boolean", line_get_world_space, line_set_world_space)
LINE_FIELD("loop", bool, loop, "System.Boolean", line_get_loop, line_set_loop)
LINE_FIELD("alignment", int32_t, alignment, "UnityEngine.LineAlignment", line_get_alignment, line_set_alignment)
LINE_FIELD("textureMode", int32_t, texture_mode, "UnityEngine.LineTextureMode", line_get_texture_mode, line_set_texture_mode)
LINE_FIELD("numCornerVertices", int32_t, corner_vertices, "System.Int32", line_get_corner_vertices, line_set_corner_vertices)
LINE_FIELD("numCapVertices", int32_t, cap_vertices, "System.Int32", line_get_cap_vertices, line_set_cap_vertices)
LINE_FIELD("shadowBias", float, shadow_bias, "System.Single", line_get_shadow_bias, line_set_shadow_bias)
LINE_FIELD("generateLightingData", bool, generate_lighting_data, "System.Boolean", line_get_lighting, line_set_lighting)
LINE_FIELD("applyActiveColorSpace", bool, apply_active_color_space, "System.Boolean", line_get_color_space,
           line_set_color_space)
LINE_FIELD("maskInteraction", int32_t, mask_interaction, "UnityEngine.SpriteMaskInteraction", line_get_mask_interaction,
           line_set_mask_interaction)

RADICAL_ICALL("UnityEngine.LineRenderer::get_textureScale_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              line_get_texture_scale, (intptr_t self, Vector2* out)) {
    LineRenderer* r = line(self);
    if (out) *out = r ? r->texture_scale : Vector2{1, 1};
}

RADICAL_ICALL("UnityEngine.LineRenderer::set_textureScale_Injected(System.IntPtr,UnityEngine.Vector2&)", void,
              line_set_texture_scale, (intptr_t self, const Vector2* v)) {
    if (LineRenderer* r = line(self); r && v) r->texture_scale = *v;
}

// See line.h.
#include "render/line.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>

#include "assets/assets.h"
#include "core/class_cache.h"
#include "core/log.h"
#include "core/unity_math.h"
#include "player/active.h"
#include "player/player.h"
#include "render/renderer.h"
#include "serialize/asset_db.h"
#include "serialize/classes.h"

namespace radical::render {

namespace {

namespace ser = serialize;
namespace u = serialize::unity;
using unity_math::add;
using unity_math::cross;
using unity_math::length;
using unity_math::normalized;
using unity_math::scale;
using unity_math::sub;

// --- loading (compiled FieldTables) -----------------------------------------------------------------------------

#define SER_FLD(T, path, kind, m) RADICAL_SER_FIELD_OPT(T, path, kind, m)
#define SER_STRUCT(T, path, m, sub) RADICAL_SER_STRUCT_OPT(T, path, m, sub)
#define SER_ARRAY(T, path, m, ops) RADICAL_SER_ARRAY_OPT(T, path, m, ops)
#define SER_TABLE(var, name, fields) \
    const ser::FieldTable var = {name, fields, static_cast<uint32_t>(sizeof(fields) / sizeof(fields[0]))}

const ser::Field kPPtrElemFields[] = {{"", ser::FieldKind::Struct, 0, &u::PPtr::kFields}};
const ser::FieldTable kPPtrElemTable = {"PPtr", kPPtrElemFields, 1};
const ser::ArrayOps kPPtrVecOps = {&kPPtrElemTable, ser::vec_resize<std::vector<u::PPtr>>,
                                   ser::vec_at<std::vector<u::PPtr>>};

const ser::Field kVec3ElemFields[] = {{"", ser::FieldKind::Struct, 0, &u::Vector3::kFields}};
const ser::FieldTable kVec3ElemTable = {"Vector3f", kVec3ElemFields, 1};
const ser::ArrayOps kVec3VecOps = {&kVec3ElemTable, ser::vec_resize<std::vector<u::Vector3>>,
                                   ser::vec_at<std::vector<u::Vector3>>};

struct ColorData {
    float r = 0, g = 0, b = 0, a = 0;
    uint64_t rgba = ~uint64_t(0);
};
const ser::Field kColorDataFields[] = {
    SER_FLD(ColorData, "r", F32, r),
    SER_FLD(ColorData, "g", F32, g),
    SER_FLD(ColorData, "b", F32, b),
    SER_FLD(ColorData, "a", F32, a),
    SER_FLD(ColorData, "rgba", U64, rgba),
};
SER_TABLE(kColorDataTable, "ColorRGBA", kColorDataFields);

Color to_color(const ColorData& d) {
    if (d.rgba != ~uint64_t(0)) {
        const uint32_t c = uint32_t(d.rgba);
        return {float(c & 255) / 255.0f, float((c >> 8) & 255) / 255.0f, float((c >> 16) & 255) / 255.0f,
                float(c >> 24) / 255.0f};
    }
    return {d.r, d.g, d.b, d.a};
}

struct KeyframeData {
    float time = 0, value = 0, in_slope = 0, out_slope = 0;
    int32_t weighted_mode = 0;
    float in_weight = 1.0f / 3, out_weight = 1.0f / 3;
};
const ser::Field kKeyframeFields[] = {
    SER_FLD(KeyframeData, "time", F32, time),
    SER_FLD(KeyframeData, "value", F32, value),
    SER_FLD(KeyframeData, "inSlope", F32, in_slope),
    SER_FLD(KeyframeData, "outSlope", F32, out_slope),
    SER_FLD(KeyframeData, "weightedMode", I32, weighted_mode),
    SER_FLD(KeyframeData, "inWeight", F32, in_weight),
    SER_FLD(KeyframeData, "outWeight", F32, out_weight),
};
SER_TABLE(kKeyframeTable, "Keyframe", kKeyframeFields);
const ser::ArrayOps kKeyframeVecOps = {&kKeyframeTable, ser::vec_resize<std::vector<KeyframeData>>,
                                       ser::vec_at<std::vector<KeyframeData>>};

struct AnimCurveData {
    std::vector<KeyframeData> keys;
};
const ser::Field kAnimCurveFields[] = {
    SER_ARRAY(AnimCurveData, "m_Curve", keys, &kKeyframeVecOps),
};
SER_TABLE(kAnimCurveTable, "AnimationCurve", kAnimCurveFields);

struct GradientData {
    int32_t mode = -1;
    int32_t color_count = -1;
    int32_t alpha_count = -1;
    ColorData key0, key1, key2, key3, key4, key5, key6, key7;
    uint32_t ctime0 = 0, ctime1 = 0, ctime2 = 0, ctime3 = 0, ctime4 = 0, ctime5 = 0, ctime6 = 0, ctime7 = 0;
    uint32_t atime0 = 0, atime1 = 0, atime2 = 0, atime3 = 0, atime4 = 0, atime5 = 0, atime6 = 0, atime7 = 0;
    bool present() const { return mode >= 0 || color_count >= 0 || alpha_count >= 0; }
};
const ser::Field kGradientFields[] = {
    SER_FLD(GradientData, "m_Mode", I32, mode),
    SER_FLD(GradientData, "m_NumColorKeys", I32, color_count),
    SER_FLD(GradientData, "m_NumAlphaKeys", I32, alpha_count),
    SER_STRUCT(GradientData, "key0", key0, &kColorDataTable),
    SER_STRUCT(GradientData, "key1", key1, &kColorDataTable),
    SER_STRUCT(GradientData, "key2", key2, &kColorDataTable),
    SER_STRUCT(GradientData, "key3", key3, &kColorDataTable),
    SER_STRUCT(GradientData, "key4", key4, &kColorDataTable),
    SER_STRUCT(GradientData, "key5", key5, &kColorDataTable),
    SER_STRUCT(GradientData, "key6", key6, &kColorDataTable),
    SER_STRUCT(GradientData, "key7", key7, &kColorDataTable),
    SER_FLD(GradientData, "ctime0", U32, ctime0),
    SER_FLD(GradientData, "ctime1", U32, ctime1),
    SER_FLD(GradientData, "ctime2", U32, ctime2),
    SER_FLD(GradientData, "ctime3", U32, ctime3),
    SER_FLD(GradientData, "ctime4", U32, ctime4),
    SER_FLD(GradientData, "ctime5", U32, ctime5),
    SER_FLD(GradientData, "ctime6", U32, ctime6),
    SER_FLD(GradientData, "ctime7", U32, ctime7),
    SER_FLD(GradientData, "atime0", U32, atime0),
    SER_FLD(GradientData, "atime1", U32, atime1),
    SER_FLD(GradientData, "atime2", U32, atime2),
    SER_FLD(GradientData, "atime3", U32, atime3),
    SER_FLD(GradientData, "atime4", U32, atime4),
    SER_FLD(GradientData, "atime5", U32, atime5),
    SER_FLD(GradientData, "atime6", U32, atime6),
    SER_FLD(GradientData, "atime7", U32, atime7),
};
SER_TABLE(kGradientTable, "Gradient", kGradientFields);

struct LineParametersData {
    float width_multiplier = 1.0f;
    AnimCurveData width_curve;
    GradientData color_gradient;
    int32_t corner_vertices = 0;
    int32_t cap_vertices = 0;
    int32_t alignment = 0;
    int32_t texture_mode = 0;
    u::Vector2 texture_scale{1.0f, 1.0f};
    float shadow_bias = 0.5f;
    bool generate_lighting_data = false;
};
const ser::Field kLineParametersFields[] = {
    SER_FLD(LineParametersData, "widthMultiplier", F32, width_multiplier),
    SER_STRUCT(LineParametersData, "widthCurve", width_curve, &kAnimCurveTable),
    SER_STRUCT(LineParametersData, "colorGradient", color_gradient, &kGradientTable),
    SER_FLD(LineParametersData, "numCornerVertices", I32, corner_vertices),
    SER_FLD(LineParametersData, "numCapVertices", I32, cap_vertices),
    SER_FLD(LineParametersData, "alignment", I32, alignment),
    SER_FLD(LineParametersData, "textureMode", I32, texture_mode),
    SER_STRUCT(LineParametersData, "textureScale", texture_scale, &u::Vector2::kFields),
    SER_FLD(LineParametersData, "shadowBias", F32, shadow_bias),
    SER_FLD(LineParametersData, "generateLightingData", Bool, generate_lighting_data),
};
SER_TABLE(kLineParametersTable, "LineParameters", kLineParametersFields);

#define LINE_RENDERER_COMMON_MEMBERS                                                                \
    u::PPtr game_object;                                                                            \
    bool enabled = true;                                                                            \
    int32_t cast_shadows = 1;                                                                       \
    bool receive_shadows = true;                                                                    \
    uint32_t rendering_layer_mask = 1;                                                              \
    int32_t renderer_priority = 0;                                                                  \
    int32_t sorting_layer_id = 0;                                                                   \
    int32_t sorting_order = 0;                                                                      \
    int32_t mask_interaction = 0;                                                                   \
    std::vector<u::PPtr> materials;                                                                 \
    LineParametersData parameters;                                                                  \
    bool apply_active_color_space = true

#define LINE_RENDERER_COMMON_FIELDS(T)                                                              \
    SER_STRUCT(T, "m_GameObject", game_object, &u::PPtr::kFields),                                  \
    SER_FLD(T, "m_Enabled", Bool, enabled),                                                         \
    SER_FLD(T, "m_CastShadows", I32, cast_shadows),                                                 \
    SER_FLD(T, "m_ReceiveShadows", Bool, receive_shadows),                                          \
    SER_FLD(T, "m_RenderingLayerMask", U32, rendering_layer_mask),                                  \
    SER_FLD(T, "m_RendererPriority", I32, renderer_priority),                                       \
    SER_FLD(T, "m_SortingLayerID", I32, sorting_layer_id),                                          \
    SER_FLD(T, "m_SortingOrder", I32, sorting_order),                                               \
    SER_FLD(T, "m_MaskInteraction", I32, mask_interaction),                                         \
    SER_ARRAY(T, "m_Materials", materials, &kPPtrVecOps),                                           \
    SER_STRUCT(T, "m_Parameters", parameters, &kLineParametersTable),                               \
    SER_FLD(T, "m_ApplyActiveColorSpace", Bool, apply_active_color_space)

struct LineRendererData {
    LINE_RENDERER_COMMON_MEMBERS;
    std::vector<u::Vector3> positions;
    bool use_world_space = true;
    bool loop = false;
};
const ser::Field kLineRendererFields[] = {
    LINE_RENDERER_COMMON_FIELDS(LineRendererData),
    SER_ARRAY(LineRendererData, "m_Positions", positions, &kVec3VecOps),
    SER_FLD(LineRendererData, "m_UseWorldSpace", Bool, use_world_space),
    SER_FLD(LineRendererData, "m_Loop", Bool, loop),
};
SER_TABLE(kLineRendererTable, "LineRenderer", kLineRendererFields);

struct TrailRendererData {
    LINE_RENDERER_COMMON_MEMBERS;
    float time = 5.0f;
    float min_vertex_distance = 0.1f;
    bool autodestruct = false;
    bool emitting = true;
};
const ser::Field kTrailRendererFields[] = {
    LINE_RENDERER_COMMON_FIELDS(TrailRendererData),
    SER_FLD(TrailRendererData, "m_Time", F32, time),
    SER_FLD(TrailRendererData, "m_MinVertexDistance", F32, min_vertex_distance),
    SER_FLD(TrailRendererData, "m_Autodestruct", Bool, autodestruct),
    SER_FLD(TrailRendererData, "m_Emitting", Bool, emitting),
};
SER_TABLE(kTrailRendererTable, "TrailRenderer", kTrailRendererFields);

#undef LINE_RENDERER_COMMON_FIELDS
#undef LINE_RENDERER_COMMON_MEMBERS
#undef SER_TABLE
#undef SER_ARRAY
#undef SER_STRUCT
#undef SER_FLD

void apply_parameters(const LineParametersData& prm, LineParameters& lp) {
    lp.width_multiplier = prm.width_multiplier;
    if (!prm.width_curve.keys.empty()) {
        std::vector<NativeKeyframe> k;
        k.reserve(prm.width_curve.keys.size());
        for (const KeyframeData& kv : prm.width_curve.keys) {
            NativeKeyframe kf;
            kf.time = kv.time;
            kf.value = kv.value;
            kf.in_tangent = kv.in_slope;
            kf.out_tangent = kv.out_slope;
            kf.weighted_mode = kv.weighted_mode;
            kf.in_weight = kv.in_weight;
            kf.out_weight = kv.out_weight;
            k.push_back(kf);
        }
        lp.width_curve.set_keys(std::move(k));
    }
    if (prm.color_gradient.present()) {
        const GradientData& gd = prm.color_gradient;
        particles::Gradient& g = lp.color_gradient;
        g.mode = uint8_t(gd.mode >= 0 ? gd.mode : 0);
        g.color_count = uint8_t(std::min(8, std::max(1, gd.color_count >= 0 ? gd.color_count : 2)));
        g.alpha_count = uint8_t(std::min(8, std::max(1, gd.alpha_count >= 0 ? gd.alpha_count : 2)));
        const ColorData* keys[8] = {&gd.key0, &gd.key1, &gd.key2, &gd.key3, &gd.key4, &gd.key5, &gd.key6, &gd.key7};
        const uint32_t ctimes[8] = {gd.ctime0, gd.ctime1, gd.ctime2, gd.ctime3, gd.ctime4, gd.ctime5, gd.ctime6, gd.ctime7};
        const uint32_t atimes[8] = {gd.atime0, gd.atime1, gd.atime2, gd.atime3, gd.atime4, gd.atime5, gd.atime6, gd.atime7};
        for (int i = 0; i < 8; i++) {
            const Color c = to_color(*keys[i]);
            g.colors[i] = {c.r, c.g, c.b, 1};
            g.alphas[i] = c.a;
            g.color_times[i] = float(ctimes[i]) / 65535.0f;
            g.alpha_times[i] = float(atimes[i]) / 65535.0f;
        }
    }
    lp.corner_vertices = prm.corner_vertices;
    lp.cap_vertices = prm.cap_vertices;
    lp.alignment = prm.alignment;
    lp.texture_mode = prm.texture_mode;
    lp.texture_scale = {prm.texture_scale.x, prm.texture_scale.y};
    lp.shadow_bias = prm.shadow_bias;
    lp.generate_lighting_data = prm.generate_lighting_data;
}

template <class D>
void apply_common_renderer(Renderer* r, ser::ObjectHandle h, const D& d) {
    r->enabled = d.enabled;
    r->shadow_casting_mode = d.cast_shadows;
    r->receive_shadows = d.receive_shadows;
    r->rendering_layer_mask = d.rendering_layer_mask;
    r->renderer_priority = d.renderer_priority;
    r->sorting_layer_id = d.sorting_layer_id;
    r->sorting_order = d.sorting_order;
    r->mask_interaction = d.mask_interaction;
    for (const u::PPtr& mp : d.materials)
        r->push_shared_material(fast_object_cast<Material>(assets::load(h.file, mp)));
    // Setting game_object here would make GameObject::add_component skip the renderer;
    // loading the GameObject lets it attach its components in m_Component order (assets/scene.cpp).
    if (!d.game_object.null()) assets::load(h.file, d.game_object);
}

Object* load_line_renderer(ser::ObjectHandle h) {
    LineRendererData d;
    if (!assets::db().load_into(h, kLineRendererTable, &d)) {
        RWARN("line", "LineRenderer (path id %lld) not loaded", (long long)h.info->path_id);
        return nullptr;
    }
    auto* lr = new LineRenderer();
    lr->managed_class = assets::engine_class(int32_t(ClassID::LineRenderer));
    assets::adopt(h, lr);
    apply_common_renderer(lr, h, d);
    lr->positions.reserve(d.positions.size());
    for (const u::Vector3& p : d.positions) lr->positions.push_back({p.x, p.y, p.z});
    apply_parameters(d.parameters, *lr);
    lr->use_world_space = d.use_world_space;
    lr->loop = d.loop;
    lr->apply_active_color_space = d.apply_active_color_space;
    return lr;
}

Object* load_trail_renderer(ser::ObjectHandle h) {
    TrailRendererData d;
    if (!assets::db().load_into(h, kTrailRendererTable, &d)) {
        RWARN("line", "TrailRenderer (path id %lld) not loaded", (long long)h.info->path_id);
        return nullptr;
    }
    auto* tr = new TrailRenderer();
    tr->managed_class = assets::engine_class(int32_t(ClassID::TrailRenderer));
    assets::adopt(h, tr);
    apply_common_renderer(tr, h, d);
    apply_parameters(d.parameters, *tr);
    tr->time = d.time;
    tr->min_vertex_distance = d.min_vertex_distance;
    tr->autodestruct = d.autodestruct;
    tr->emitting = d.emitting;
    tr->apply_active_color_space = d.apply_active_color_space;
    return tr;
}

// Unity's new line or trail parameters: 1 wide, white.
void default_parameters(LineParameters& lp) {
    NativeKeyframe k{};
    k.time = 0;
    k.value = 1;
    k.in_weight = k.out_weight = 1.0f / 3;
    lp.width_curve.set_keys({k});
}

template <class T>
T* new_renderer(ClassID id) {
    auto* r = new T();
    r->managed_class = assets::engine_class(int32_t(id));
    return r;
}

// AddComponent<LineRenderer>(): two points from the origin along z.
Component* make_line_renderer() {
    auto* lr = new_renderer<LineRenderer>(ClassID::LineRenderer);
    lr->positions = {{0, 0, 0}, {0, 0, 1}};
    default_parameters(*lr);
    return lr;
}

Component* clone_line_renderer(const Component* src_c) {
    auto* src = static_cast<const LineRenderer*>(src_c);
    auto* dst = new_renderer<LineRenderer>(ClassID::LineRenderer);
    copy_renderer_fields(src, dst);
    static_cast<LineParameters&>(*dst) = *src;
    dst->positions = src->positions;
    dst->use_world_space = src->use_world_space;
    dst->loop = src->loop;
    dst->apply_active_color_space = src->apply_active_color_space;
    return dst;
}

Component* make_trail_renderer() {
    auto* tr = new_renderer<TrailRenderer>(ClassID::TrailRenderer);
    default_parameters(*tr);
    return tr;
}

// A copy starts without points (Unity's Instantiate doesn't carry a trail's history).
Component* clone_trail_renderer(const Component* src_c) {
    auto* src = static_cast<const TrailRenderer*>(src_c);
    auto* dst = new_renderer<TrailRenderer>(ClassID::TrailRenderer);
    copy_renderer_fields(src, dst);
    static_cast<LineParameters&>(*dst) = *src;
    dst->time = src->time;
    dst->min_vertex_distance = src->min_vertex_distance;
    dst->autodestruct = src->autodestruct;
    dst->emitting = src->emitting;
    dst->apply_active_color_space = src->apply_active_color_space;
    return dst;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::LineRenderer, load_line_renderer);
    assets::register_factory(ClassID::TrailRenderer, load_trail_renderer);
    player::register_component_maker("UnityEngine.LineRenderer", make_line_renderer, clone_line_renderer);
    player::register_component_maker("UnityEngine.TrailRenderer", make_trail_renderer, clone_trail_renderer);
    return true;
}();

// World-space points' bounds in the transform's space (the frame a Renderer's bounds are in), padded.
// `each(f)` calls f with every point.
template <class Each>
void local_bounds_of(const Component* r, const Each& each, bool world, float pad, Vector3& center, Vector3& extents) {
    Matrix4 to_local = Matrix4::identity();
    if (world)
        if (Transform* t = r->game_object ? r->game_object->transform() : nullptr) to_local = transform_local_to_world(t).inverse();
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    each([&](const Vector3& w) {
        const Vector3 p = world ? to_local.point(w) : w;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    });
    center = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    extents = {(hi.x - lo.x) / 2 + pad, (hi.y - lo.y) / 2 + pad, (hi.z - lo.z) / 2 + pad};
}

Vector3 plane_normal(const LineParameters& p, const Matrix4& to_world, const Vector3& cam_forward) {
    Vector3 n = p.alignment == 1 ? normalized(Vector3{to_world.at(0, 2), to_world.at(1, 2), to_world.at(2, 2)})
                                 : normalized(cam_forward);
    return length(n) == 0 ? Vector3{0, 0, 1} : n;
}

}  // namespace

float LineParameters::width_at(float t) const {
    return width_multiplier * (width_curve.empty() ? 0.0f : width_curve.eval(t));
}

float LineParameters::max_half_width() const {
    float m = 0;
    for (const NativeKeyframe& k : width_curve.keys)
        if (std::isfinite(k.value)) m = std::max(m, std::fabs(k.value));
    // Cover cubic Hermite overshoot between keys: f(u) = c0 + u*(c1 + u*(c2 + u*c3)) on [0, 1].
    for (const particles::Curve::Seg& s : width_curve.segs) {
        auto check = [&](float u) {
            if (u > 0.0f && u < 1.0f) {
                const float v = s.c0 + u * (s.c1 + u * (s.c2 + u * s.c3));
                if (std::isfinite(v)) m = std::max(m, std::fabs(v));
            }
        };
        const float a = 3.0f * s.c3, b = 2.0f * s.c2, c = s.c1;
        if (std::fabs(a) > 1e-12f) {
            const float disc = b * b - 4.0f * a * c;
            if (disc >= 0.0f) {
                const float sq = std::sqrt(disc);
                check((-b - sq) / (2.0f * a));
                check((-b + sq) / (2.0f * a));
            }
        } else if (std::fabs(b) > 1e-12f) {
            check(-c / b);
        }
    }
    const float hw = std::fabs(width_multiplier) * m * 0.5f;
    return std::isfinite(hw) ? hw : 0.0f;
}

bool build_strip(const std::vector<Vector3>& pts, const std::vector<float>& t, const std::vector<float>& dist, bool loop,
                 const LineParameters& p, const Vector3& normal, LineGeometry& out) {
    out.positions.clear();
    out.uv.clear();
    out.colors.clear();
    out.indices.clear();
    const size_t n = pts.size();
    if (n < 2 || n * 2 > 65535 || t.size() < n || dist.size() < n) return false;
    out.positions.reserve(2 * n);
    out.uv.reserve(2 * n);
    out.colors.reserve(2 * n);
    for (size_t i = 0; i < n; i++) {
        // The segments either side of the point (a loop's ends join each other).
        Vector3 in, outd;
        if (i > 0) in = normalized(sub(pts[i], pts[i - 1]));
        else if (loop) in = normalized(sub(pts[n - 1], pts[n - 2]));
        if (i + 1 < n) outd = normalized(sub(pts[i + 1], pts[i]));
        else if (loop) outd = normalized(sub(pts[1], pts[0]));
        if (length(in) == 0) in = outd;
        if (length(outd) == 0) outd = in;
        // The joint's side, and the miter that keeps both segments' width across it (a 90-degree corner is sqrt(2)
        // wide; capped at 4 for sharp ones).
        const Vector3 seg_side = normalized(cross(in, normal));
        Vector3 side = normalized(cross(normalized(add(in, outd)), normal));
        if (length(side) == 0) side = seg_side;
        const float cosang = seg_side.x * side.x + seg_side.y * side.y + seg_side.z * side.z;
        const float miter = 1.0f / std::max(cosang, 0.25f);
        const float w = p.width_at(t[i]);
        const float half = std::isfinite(w) ? (w * 0.5f * miter) : 0.0f;
        float u;
        switch (p.texture_mode) {
            case 1: u = dist[i] * p.texture_scale.x; break;                // Tile: world units
            case 2: u = float(i) / float(n - 1) * p.texture_scale.x; break;  // DistributePerSegment
            case 3: u = float(i) * p.texture_scale.x; break;                 // RepeatPerSegment
            default: u = (dist[n - 1] > 0 ? dist[i] / dist[n - 1] : t[i]) * p.texture_scale.x; break;  // Stretch, Static
        }
        const Color c = p.color_gradient.eval(t[i]);
        out.positions.push_back(sub(pts[i], scale(side, half)));
        out.positions.push_back(add(pts[i], scale(side, half)));
        out.uv.push_back({u, 0});
        out.uv.push_back({u, p.texture_scale.y});
        out.colors.push_back(c);
        out.colors.push_back(c);
    }
    for (size_t i = 0; i + 1 < n; i++) {
        const uint16_t a = uint16_t(2 * i), b = uint16_t(a + 1), c = uint16_t(a + 2), d = uint16_t(a + 3);
        out.indices.insert(out.indices.end(), {a, d, b, a, c, d});
    }
    return true;
}

// --- LineRenderer ---------------------------------------------------------------------------------------------------

bool LineRenderer::looped() const { return loop && positions.size() >= 3; }

float LineRenderer::bounds_half_width() const {
    if (bounds_dirty_ || cached_bounds_pad_ < 0.0f || cached_bounds_count_ != positions.size() ||
        cached_bounds_world_ != use_world_space) {
        cached_bounds_pad_ = max_half_width();
        cached_bounds_count_ = positions.size();
        cached_bounds_world_ = use_world_space;
        bounds_dirty_ = false;
    }
    return cached_bounds_pad_;
}

void LineRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    const float pad = bounds_half_width();
    if (positions.empty()) {
        Transform* t = game_object ? game_object->transform() : nullptr;
        center = t ? t->position() : Vector3{0, 0, 0};
        extents = {0, 0, 0};
        return;
    }
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const Vector3& p : positions) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const Vector3 pc{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    const Vector3 pe{(hi.x - lo.x) * 0.5f + pad, (hi.y - lo.y) * 0.5f + pad, (hi.z - lo.z) * 0.5f + pad};
    if (!use_world_space) {
        center = pc;
        extents = pe;
        return;
    }
    Transform* t = game_object ? game_object->transform() : nullptr;
    if (!t) {
        center = pc;
        extents = pe;
        return;
    }
    const Matrix4 inv = transform_local_to_world(t).inverse_affine();
    center = inv.point(pc);
    extents = {
        std::fabs(inv.at(0, 0)) * pe.x + std::fabs(inv.at(0, 1)) * pe.y + std::fabs(inv.at(0, 2)) * pe.z,
        std::fabs(inv.at(1, 0)) * pe.x + std::fabs(inv.at(1, 1)) * pe.y + std::fabs(inv.at(1, 2)) * pe.z,
        std::fabs(inv.at(2, 0)) * pe.x + std::fabs(inv.at(2, 1)) * pe.y + std::fabs(inv.at(2, 2)) * pe.z,
    };
}

void LineRenderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents) || !use_world_space || positions.empty()) {
        Renderer::compute_world_bounds(center, extents);
        return;
    }
    const float pad = bounds_half_width();
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const Vector3& p : positions) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f + pad, (hi.y - lo.y) * 0.5f + pad, (hi.z - lo.z) * 0.5f + pad};
}

Vector3 line_world_center(const LineRenderer* r) {
    if (!r || r->positions.empty() || !r->game_object) return {0, 0, 0};
    Vector3 lo = r->positions[0], hi = r->positions[0];
    for (const Vector3& p : r->positions) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const Vector3 c{(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    if (r->use_world_space) return c;
    Transform* t = r->game_object->transform();
    return t ? transform_local_to_world(t).point(c) : c;
}

bool line_world_bounds(const LineRenderer* r, Vector3& center, Vector3& extents) {
    if (!r || r->positions.empty()) return false;
    Vector3 lc, le;
    if (r->get_custom_bounds(lc, le)) {
        r->compute_world_bounds(center, extents);
        return true;
    }
    const bool local = !r->use_world_space;
    Transform* t = (local && r->game_object) ? r->game_object->transform() : nullptr;
    const Matrix4 to_world = t ? transform_local_to_world(t) : Matrix4::identity();
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const Vector3& p : r->positions) {
        const Vector3 w = t ? to_world.point(p) : p;
        lo = {std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z)};
        hi = {std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z)};
    }
    // Strip half-width is in world units and sharp-corner miters cap at 4x in build_strip.
    const float pad = r->max_half_width() * 4.0f;
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f + pad, (hi.y - lo.y) * 0.5f + pad, (hi.z - lo.z) * 0.5f + pad};
    return true;
}

bool build_line_geometry(const LineRenderer* r, const Vector3& cam_forward, LineGeometry& out) {
    out.positions.clear();
    out.uv.clear();
    out.colors.clear();
    out.indices.clear();
    if (!r || r->positions.size() < 2 || !r->game_object) return false;
    Transform* tr = r->game_object->transform();
    if (!tr) return false;
    // Scratch kept between calls: this runs every frame per line.
    const Matrix4 to_world = transform_local_to_world(tr);
    static std::vector<Vector3> pts;
    static std::vector<float> dist, t;
    pts.clear();
    for (const Vector3& p : r->positions) pts.push_back(r->use_world_space ? p : to_world.point(p));
    const bool loop = r->looped();
    if (loop) pts.push_back(pts.front());
    const size_t n = pts.size();
    dist.assign(n, 0);
    for (size_t i = 1; i < n; i++) dist[i] = dist[i - 1] + length(sub(pts[i], pts[i - 1]));
    const float total = dist[n - 1];
    t.resize(n);
    for (size_t i = 0; i < n; i++) t[i] = total > 0 ? dist[i] / total : float(i) / float(n - 1);
    return build_strip(pts, t, dist, loop, *r, plane_normal(*r, to_world, cam_forward), out);
}

// --- TrailRenderer --------------------------------------------------------------------------------------------------

bool TrailRenderer::update() {
    if (updated_frame == player::state.frame_count) return true;
    updated_frame = player::state.frame_count;
    Transform* tr = game_object ? game_object->transform() : nullptr;
    if (!tr) return true;
    const float now = float(player::state.time);
    points.erase(std::remove_if(points.begin(), points.end(), [&](const Point& p) { return now - p.time > time; }),
                 points.end());
    if (emitting) {
        // A point when the transform has moved minVertexDistance from the last one made, and one to restart an empty
        // trail; only the first point and moves count as activity for autodestruct.
        const Vector3 head = tr->position();
        const bool moved = had_points && length(sub(head, last_point_position)) >= min_vertex_distance;
        if (points.empty() || moved) {
            points.push_back({head, now});
            if (!had_points || moved) last_moved_time = now;
            last_point_position = head;
            had_points = true;
        }
    }
    // Autodestruct: idle (not moved) for `time` once it has had points.
    if (autodestruct && had_points && now - last_moved_time > time) {
        player::destroy(game_object);
        return false;
    }
    return true;
}

void TrailRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    if (points.empty()) {
        center = extents = {0, 0, 0};
        return;
    }
    // The points, and the head (the transform) while emitting.
    Transform* tr = game_object ? game_object->transform() : nullptr;
    const bool head = emitting && tr;
    const Vector3 head_pos = head ? tr->position() : Vector3{0, 0, 0};
    local_bounds_of(
        this,
        [&](const auto& f) {
            for (const Point& p : points) f(p.position);
            if (head) f(head_pos);
        },
        true, max_half_width(), center, extents);
}

bool trail_world_bounds(const TrailRenderer* r, Vector3& center, Vector3& extents) {
    if (!r || r->points.empty()) return false;
    Vector3 lc, le;
    if (r->get_custom_bounds(lc, le)) {
        r->compute_world_bounds(center, extents);
        return true;
    }
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    auto grow = [&](const Vector3& w) {
        lo = {std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z)};
        hi = {std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z)};
    };
    for (const TrailRenderer::Point& p : r->points) grow(p.position);
    if (r->emitting && r->game_object)
        if (Transform* tr = r->game_object->transform()) grow(tr->position());
    const float pad = r->max_half_width() * 4.0f;
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f + pad, (hi.y - lo.y) * 0.5f + pad, (hi.z - lo.z) * 0.5f + pad};
    return true;
}

void update_trails() {
    // Every trail, kept until one is made or destroyed (class_generation); holding a shared_ptr snapshot across the
    // loop guarantees re-entrant creation/destruction cannot invalidate iteration.
    static ClassCache<TrailRenderer> cache(ClassID::TrailRenderer);
    const auto trails = cache.get();
    for (TrailRenderer* tr : *trails) {
        if (tr->is_destroyed() || !tr->enabled) continue;
        GameObject* go = tr->game_object;
        if (!go || go->is_destroyed() || go->persistent_asset || !player::active_in_hierarchy(go)) continue;
        tr->update();  // may queue a destroy (applied after the loop, at flush_pending_destroys)
    }
}

bool build_trail_geometry(TrailRenderer* r, const Vector3& cam_forward, LineGeometry& out) {
    out.positions.clear();
    out.uv.clear();
    out.colors.clear();
    out.indices.clear();
    if (!r || !r->game_object || !r->update()) return false;
    Transform* tr = r->game_object->transform();
    if (!tr || r->points.empty() || r->time <= 0) return false;
    const float now = float(player::state.time);
    // From the head (the transform, now; only while emitting, so a trail that stopped fades where it was) through the
    // points, newest first.
    static std::vector<Vector3> pts;
    static std::vector<float> dist, t;
    pts.clear();
    t.clear();
    if (r->emitting) {
        pts.push_back(tr->position());
        t.push_back(0);
    }
    for (size_t i = r->points.size(); i-- > 0;) {
        const TrailRenderer::Point& p = r->points[i];
        if (!pts.empty() && length(sub(p.position, pts.back())) < 1e-6f) continue;
        pts.push_back(p.position);
        t.push_back(std::clamp((now - p.time) / r->time, 0.0f, 1.0f));
    }
    const size_t n = pts.size();
    if (n < 2) return false;
    dist.assign(n, 0);
    for (size_t i = 1; i < n; i++) dist[i] = dist[i - 1] + length(sub(pts[i], pts[i - 1]));
    return build_strip(pts, t, dist, false, *r, plane_normal(*r, transform_local_to_world(tr), cam_forward), out);
}

}  // namespace radical::render

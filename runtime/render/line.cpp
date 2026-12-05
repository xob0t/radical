// See line.h.
#include "render/line.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "assets/assets.h"
#include "core/log.h"
#include "player/player.h"
#include "render/renderer.h"
#include "serialize/value.h"

namespace radical::render {

namespace {

namespace ser = serialize;

Vector3 sub(const Vector3& a, const Vector3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vector3 add(const Vector3& a, const Vector3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vector3 mul(const Vector3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vector3 cross(const Vector3& a, const Vector3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
float length(const Vector3& a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }
Vector3 normalized(const Vector3& a) {
    const float l = length(a);
    return l > 1e-12f ? mul(a, 1.0f / l) : Vector3{0, 0, 0};
}

// --- loading ----------------------------------------------------------------------------------------------------

struct Reader {
    const ser::TypeTree& tree;
    const ser::Value* at(const ser::Value* v, const char* name) const { return v ? v->field(tree, name) : nullptr; }
    static double num(const ser::Value* v, double def) {
        if (!v) return def;
        switch (v->kind) {
            case ser::Value::Kind::Bool: return v->b ? 1 : 0;
            case ser::Value::Kind::Int: return double(v->i);
            case ser::Value::Kind::UInt: return double(v->u);
            case ser::Value::Kind::Float: return v->f;
            default: return def;
        }
    }
    float f32(const ser::Value* v, const char* name, float def) const { return float(num(at(v, name), def)); }
    int32_t i32(const ser::Value* v, const char* name, int32_t def) const { return int32_t(num(at(v, name), def)); }
    bool flag(const ser::Value* v, const char* name, bool def) const { return num(at(v, name), def ? 1 : 0) != 0; }
    Color color(const ser::Value* o) const {
        return {f32(o, "r", 0), f32(o, "g", 0), f32(o, "b", 0), f32(o, "a", 0)};
    }
    void curve(const ser::Value* v, particles::Curve& out) const {
        const ser::Value* keys = at(v, "m_Curve");
        if (!keys || keys->kind != ser::Value::Kind::Array) return;
        std::vector<NativeKeyframe> k;
        for (const ser::Value& kv : keys->items) {
            NativeKeyframe kf;
            kf.time = f32(&kv, "time", 0);
            kf.value = f32(&kv, "value", 0);
            kf.in_tangent = f32(&kv, "inSlope", 0);
            kf.out_tangent = f32(&kv, "outSlope", 0);
            kf.weighted_mode = i32(&kv, "weightedMode", 0);
            kf.in_weight = f32(&kv, "inWeight", 1.0f / 3);
            kf.out_weight = f32(&kv, "outWeight", 1.0f / 3);
            k.push_back(kf);
        }
        out.set_keys(std::move(k));
    }
    void gradient(const ser::Value* v, particles::Gradient& g) const {
        if (!v) return;
        g.mode = uint8_t(i32(v, "m_Mode", 0));
        g.color_count = uint8_t(std::min(8, std::max(1, i32(v, "m_NumColorKeys", 2))));
        g.alpha_count = uint8_t(std::min(8, std::max(1, i32(v, "m_NumAlphaKeys", 2))));
        char name[16];
        for (int i = 0; i < 8; i++) {
            std::snprintf(name, sizeof name, "key%d", i);
            const Color c = color(at(v, name));
            g.colors[i] = {c.r, c.g, c.b, 1};
            g.alphas[i] = c.a;
            std::snprintf(name, sizeof name, "ctime%d", i);
            g.color_times[i] = float(num(at(v, name), 0)) / 65535.0f;
            std::snprintf(name, sizeof name, "atime%d", i);
            g.alpha_times[i] = float(num(at(v, name), 0)) / 65535.0f;
        }
    }
};

Object* load_line_renderer(ser::ObjectHandle h) {
    ser::Value v;
    if (ser::WalkResult wr = assets::db().walk(h, v); !wr.ok) {
        RWARN("line", "LineRenderer (path id %lld) not loaded: %s", (long long)h.info->path_id, wr.error.c_str());
        return nullptr;
    }
    const ser::TypeTree* tree = h.file->layout(*h.info).tree;
    if (!tree) return nullptr;
    auto* lr = new LineRenderer();
    lr->managed_class = assets::engine_class(int32_t(ClassID::LineRenderer));
    assets::adopt(h, lr);
    load_renderer_fields(lr, h, v, *tree);
    Reader r{*tree};
    if (const ser::Value* pos = r.at(&v, "m_Positions"); pos && pos->kind == ser::Value::Kind::Array)
        for (const ser::Value& p : pos->items) lr->positions.push_back({r.f32(&p, "x", 0), r.f32(&p, "y", 0), r.f32(&p, "z", 0)});
    if (const ser::Value* prm = r.at(&v, "m_Parameters")) {
        lr->width_multiplier = r.f32(prm, "widthMultiplier", 1);
        r.curve(r.at(prm, "widthCurve"), lr->width_curve);
        r.gradient(r.at(prm, "colorGradient"), lr->color_gradient);
        lr->corner_vertices = r.i32(prm, "numCornerVertices", 0);
        lr->cap_vertices = r.i32(prm, "numCapVertices", 0);
        lr->alignment = r.i32(prm, "alignment", 0);
        lr->texture_mode = r.i32(prm, "textureMode", 0);
        if (const ser::Value* ts = r.at(prm, "textureScale")) lr->texture_scale = {r.f32(ts, "x", 1), r.f32(ts, "y", 1)};
        lr->shadow_bias = r.f32(prm, "shadowBias", 0.5f);
        lr->generate_lighting_data = r.flag(prm, "generateLightingData", false);
    }
    lr->use_world_space = r.flag(&v, "m_UseWorldSpace", true);
    lr->loop = r.flag(&v, "m_Loop", false);
    lr->apply_active_color_space = r.flag(&v, "m_ApplyActiveColorSpace", true);
    return lr;
}

void copy_line_fields(const LineRenderer* src, LineRenderer* dst) {
    copy_renderer_fields(src, dst);
    dst->positions = src->positions;
    dst->width_multiplier = src->width_multiplier;
    dst->width_curve = src->width_curve;
    dst->color_gradient = src->color_gradient;
    dst->corner_vertices = src->corner_vertices;
    dst->cap_vertices = src->cap_vertices;
    dst->alignment = src->alignment;
    dst->texture_mode = src->texture_mode;
    dst->texture_scale = src->texture_scale;
    dst->shadow_bias = src->shadow_bias;
    dst->generate_lighting_data = src->generate_lighting_data;
    dst->use_world_space = src->use_world_space;
    dst->loop = src->loop;
    dst->apply_active_color_space = src->apply_active_color_space;
}

Component* make_line_renderer() {
    auto* lr = new LineRenderer();
    lr->managed_class = assets::engine_class(int32_t(ClassID::LineRenderer));
    return lr;
}

Component* clone_line_renderer(const Component* src) {
    auto* dst = static_cast<LineRenderer*>(make_line_renderer());
    copy_line_fields(static_cast<const LineRenderer*>(src), dst);
    return dst;
}

const bool g_registered = [] {
    assets::register_factory(ClassID::LineRenderer, load_line_renderer);
    player::register_component_maker("UnityEngine.LineRenderer", make_line_renderer, clone_line_renderer);
    return true;
}();

}  // namespace

float LineRenderer::width_at(float t) const {
    return width_multiplier * (width_curve.empty() ? 1.0f : width_curve.eval(t));
}

void LineRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (positions.empty()) {
        center = extents = {0, 0, 0};
        return;
    }
    Vector3 lo = positions[0], hi = positions[0];
    for (const Vector3& p : positions) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const float pad = width_multiplier * 0.5f;
    center = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    extents = {(hi.x - lo.x) / 2 + pad, (hi.y - lo.y) / 2 + pad, (hi.z - lo.z) / 2 + pad};
}

bool build_line_geometry(const LineRenderer* r, const Vector3& cam_forward, LineGeometry& out) {
    out.positions.clear();
    out.uv.clear();
    out.colors.clear();
    out.indices.clear();
    if (!r || r->positions.size() < 2 || !r->game_object) return false;
    Transform* t = r->game_object->transform();
    if (!t) return false;
    // The points in world space.
    const Matrix4 to_world = transform_local_to_world(t);
    std::vector<Vector3> pts;
    pts.reserve(r->positions.size() + 1);
    for (const Vector3& p : r->positions) pts.push_back(r->use_world_space ? p : t->transform_point(p));
    if (r->loop) pts.push_back(pts.front());
    const size_t n = pts.size();
    if (n * 2 > 65535) return false;
    std::vector<float> dist(n, 0);
    for (size_t i = 1; i < n; i++) dist[i] = dist[i - 1] + length(sub(pts[i], pts[i - 1]));
    const float total = dist[n - 1];
    // The plane the strip lies in: facing the camera (View), or the transform's XY plane (TransformZ).
    Vector3 normal = r->alignment == 1 ? normalized(Vector3{to_world.at(0, 2), to_world.at(1, 2), to_world.at(2, 2)})
                                       : normalized(cam_forward);
    if (length(normal) == 0) normal = {0, 0, 1};
    out.positions.reserve(2 * n);
    out.uv.reserve(2 * n);
    out.colors.reserve(2 * n);
    for (size_t i = 0; i < n; i++) {
        // The joint's direction: the average of the two segments' (one at the ends; a loop joins its ends).
        Vector3 d;
        if (i == 0) d = r->loop && n > 2 ? add(normalized(sub(pts[1], pts[0])), normalized(sub(pts[n - 1], pts[n - 2])))
                                        : sub(pts[1], pts[0]);
        else if (i == n - 1) d = r->loop && n > 2 ? add(normalized(sub(pts[1], pts[0])), normalized(sub(pts[n - 1], pts[n - 2])))
                                                  : sub(pts[n - 1], pts[n - 2]);
        else d = add(normalized(sub(pts[i], pts[i - 1])), normalized(sub(pts[i + 1], pts[i])));
        const Vector3 side = normalized(cross(normalized(d), normal));
        const float tn = total > 0 ? dist[i] / total : float(i) / float(n - 1);
        const float half = r->width_at(tn) * 0.5f;
        float u;
        switch (r->texture_mode) {
            case 1: u = dist[i] * r->texture_scale.x; break;                // Tile: world units
            case 2: u = float(i) / float(n - 1) * r->texture_scale.x; break;  // DistributePerSegment
            case 3: u = float(i) * r->texture_scale.x; break;                 // RepeatPerSegment
            default: u = tn * r->texture_scale.x; break;                      // Stretch, Static
        }
        const Color c = r->color_gradient.eval(tn);
        out.positions.push_back(sub(pts[i], mul(side, half)));
        out.positions.push_back(add(pts[i], mul(side, half)));
        out.uv.push_back({u, 0});
        out.uv.push_back({u, r->texture_scale.y});
        out.colors.push_back(c);
        out.colors.push_back(c);
    }
    for (size_t i = 0; i + 1 < n; i++) {
        const uint16_t a = uint16_t(2 * i), b = uint16_t(a + 1), c = uint16_t(a + 2), d = uint16_t(a + 3);
        // Clockwise as the camera sees them (Unity's front faces), for materials that cull back faces.
        out.indices.insert(out.indices.end(), {a, d, b, a, c, d});
    }
    return true;
}

}  // namespace radical::render

// See line.h.
#include "render/line.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>

#include "assets/assets.h"
#include "core/log.h"
#include "core/unity_math.h"
#include "player/player.h"
#include "render/renderer.h"
#include "serialize/value.h"

namespace radical::render {

namespace {

namespace ser = serialize;
using unity_math::add;
using unity_math::cross;
using unity_math::length;
using unity_math::normalized;
using unity_math::scale;
using unity_math::sub;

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
    void parameters(const ser::Value* prm, LineParameters& lp) const {
        if (!prm) return;
        lp.width_multiplier = f32(prm, "widthMultiplier", 1);
        curve(at(prm, "widthCurve"), lp.width_curve);
        gradient(at(prm, "colorGradient"), lp.color_gradient);
        lp.corner_vertices = i32(prm, "numCornerVertices", 0);
        lp.cap_vertices = i32(prm, "numCapVertices", 0);
        lp.alignment = i32(prm, "alignment", 0);
        lp.texture_mode = i32(prm, "textureMode", 0);
        if (const ser::Value* ts = at(prm, "textureScale")) lp.texture_scale = {f32(ts, "x", 1), f32(ts, "y", 1)};
        lp.shadow_bias = f32(prm, "shadowBias", 0.5f);
        lp.generate_lighting_data = flag(prm, "generateLightingData", false);
    }
};

bool walk(ser::ObjectHandle h, const char* what, ser::Value& v, const ser::TypeTree*& tree) {
    if (ser::WalkResult wr = assets::db().walk(h, v); !wr.ok) {
        RWARN("line", "%s (path id %lld) not loaded: %s", what, (long long)h.info->path_id, wr.error.c_str());
        return false;
    }
    tree = h.file->layout(*h.info).tree;
    return tree != nullptr;
}

Object* load_line_renderer(ser::ObjectHandle h) {
    ser::Value v;
    const ser::TypeTree* tree = nullptr;
    if (!walk(h, "LineRenderer", v, tree)) return nullptr;
    auto* lr = new LineRenderer();
    lr->managed_class = assets::engine_class(int32_t(ClassID::LineRenderer));
    assets::adopt(h, lr);
    load_renderer_fields(lr, h, v, *tree);
    Reader r{*tree};
    if (const ser::Value* pos = r.at(&v, "m_Positions"); pos && pos->kind == ser::Value::Kind::Array)
        for (const ser::Value& p : pos->items) lr->positions.push_back({r.f32(&p, "x", 0), r.f32(&p, "y", 0), r.f32(&p, "z", 0)});
    r.parameters(r.at(&v, "m_Parameters"), *lr);
    lr->use_world_space = r.flag(&v, "m_UseWorldSpace", true);
    lr->loop = r.flag(&v, "m_Loop", false);
    lr->apply_active_color_space = r.flag(&v, "m_ApplyActiveColorSpace", true);
    return lr;
}

Object* load_trail_renderer(ser::ObjectHandle h) {
    ser::Value v;
    const ser::TypeTree* tree = nullptr;
    if (!walk(h, "TrailRenderer", v, tree)) return nullptr;
    auto* tr = new TrailRenderer();
    tr->managed_class = assets::engine_class(int32_t(ClassID::TrailRenderer));
    assets::adopt(h, tr);
    load_renderer_fields(tr, h, v, *tree);
    Reader r{*tree};
    r.parameters(r.at(&v, "m_Parameters"), *tr);
    tr->time = r.f32(&v, "m_Time", 5);
    tr->min_vertex_distance = r.f32(&v, "m_MinVertexDistance", 0.1f);
    tr->autodestruct = r.flag(&v, "m_Autodestruct", false);
    tr->emitting = r.flag(&v, "m_Emitting", true);
    tr->apply_active_color_space = r.flag(&v, "m_ApplyActiveColorSpace", true);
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
    for (const NativeKeyframe& k : width_curve.keys) m = std::max(m, std::fabs(k.value));
    // Cover cubic Hermite overshoot between keys: f(u) = c0 + u*(c1 + u*(c2 + u*c3)) on [0, 1].
    for (const particles::Curve::Seg& s : width_curve.segs) {
        auto check = [&](float u) {
            if (u > 0.0f && u < 1.0f) {
                const float v = s.c0 + u * (s.c1 + u * (s.c2 + u * s.c3));
                m = std::max(m, std::fabs(v));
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
    return std::fabs(width_multiplier) * m * 0.5f;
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
        const float half = p.width_at(t[i]) * 0.5f * miter;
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

void LineRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (get_custom_bounds(center, extents)) return;
    if (positions.empty()) {
        center = extents = {0, 0, 0};
        return;
    }
    local_bounds_of(
        this, [&](const auto& f) { for (const Vector3& p : positions) f(p); }, use_world_space, max_half_width(), center,
        extents);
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

// Physics2D queries over the Box2D world: raycasts, shape casts, overlaps, closest points and distances.
#include <algorithm>
#include <cmath>
#include <limits>

#include "box2d/b2_distance.h"
#include "box2d/box2d.h"
#include "core/det_math.h"
#include "core/profile.h"
#include "core/unity_math.h"
#include "physics2d/physics2d.h"
#include "physics2d/world_internal.h"

namespace radical::physics2d {

namespace {

using unity_math::kPi;
constexpr float kDeg = unity_math::kDeg2Rad;
// What an infinite query distance becomes: Box2D needs a finite segment.
constexpr float kFar = 100000.0f;

using detail::collider_of;

b2Vec2 to_b2(Vector2 v) { return {v.x, v.y}; }
Vector2 from_b2(b2Vec2 v) { return {v.x, v.y}; }

float query_distance(float d) { return std::isfinite(d) ? std::max(0.0f, std::min(d, kFar)) : kFar; }

// Per-query marks on colliders (Collider2D::query_mark): a query lists each collider once, and keeps each collider's
// nearest hit at Collider2D::query_slot of its output, without a hash set or map. Queries don't nest (no script runs
// inside one), so one mark at a time is enough.
uint32_t g_query_mark = 0;
uint32_t next_mark() {
    if (++g_query_mark == 0) {
        for (Collider2D* c : detail::colliders()) c->query_mark = 0;
        g_query_mark = 1;
    }
    return g_query_mark;
}

// A collider's nearest hit, in `out` once per collider (the mark says which colliders are in it).
template <class OutVec>
void keep_nearest(OutVec& out, uint32_t mark, const Hit& h) {
    Collider2D* c = h.collider;
    if (c->query_mark != mark) {
        c->query_mark = mark;
        c->query_slot = uint32_t(out.size());
        out.push_back(h);
    } else if (h.fraction < out[c->query_slot].fraction) {
        out[c->query_slot] = h;
    }
}

bool hit_before(const Hit& a, const Hit& b) {
    if (a.fraction != b.fraction) return a.fraction < b.fraction;
    return a.collider->instance_id < b.collider->instance_id;
}

template <class OutVec>
void sort_hits(OutVec& out) {
    const size_t n = out.size();
    if (n <= 1) return;
    if (n <= 16) {
        for (size_t i = 1; i < n; i++) {
            const Hit key = out[i];
            size_t j = i;
            while (j > 0 && hit_before(key, out[j - 1])) {
                out[j] = out[j - 1];
                --j;
            }
            out[j] = key;
        }
        return;
    }
    std::sort(out.begin(), out.end(), hit_before);
}

// The query shapes of Physics2D's casts and overlaps, in the local space of a transform at (origin, angle), held in
// place (no heap shape per query).
struct QueryShapes {
    b2CircleShape circles[2];
    b2PolygonShape box;
    const b2Shape* list[3] = {nullptr, nullptr, nullptr};
    int count = 0;
};

void query_shapes(int kind, Vector2 size, int capsule_direction, QueryShapes& out) {
    out.count = 0;
    if (kind == 0) {
        out.circles[0].m_p.SetZero();
        out.circles[0].m_radius = std::max(0.0f, size.x);
        out.list[out.count++] = &out.circles[0];
    } else if (kind == 1) {
        out.box.SetAsBox(std::max(std::fabs(size.x) * 0.5f, b2_linearSlop), std::max(std::fabs(size.y) * 0.5f, b2_linearSlop));
        out.box.m_radius = 0;
        out.list[out.count++] = &out.box;
    } else {
        const bool vertical = capsule_direction == 0;
        const float w = std::fabs(size.x), h = std::fabs(size.y);
        const float r = (vertical ? w : h) * 0.5f;
        const float half = std::max(0.0f, (vertical ? h : w) * 0.5f - r);
        const b2Vec2 axis = vertical ? b2Vec2(0, 1) : b2Vec2(1, 0);
        auto circle = [&](b2Vec2 c) {
            b2CircleShape& s = out.circles[out.count];
            s.m_p = c;
            s.m_radius = r;
            out.list[out.count++] = &s;
        };
        if (half <= b2_linearSlop) {
            circle({0, 0});
            return;
        }
        circle(half * axis);
        circle(-half * axis);
        out.box.SetAsBox(vertical ? r : half, vertical ? half : r);
        out.box.m_radius = 0;
        out.list[out.count++] = &out.box;
    }
}

b2Transform make_xf(Vector2 p, float angle_rad) {
    b2Transform xf;
    xf.Set(to_b2(p), angle_rad);
    return xf;
}

// The layers a query can take (b2DynamicTree::SetQueryLayers, physics2d.cmake): bit n of `solid` for a solid fixture on
// layer n, of `sensor` for a trigger's. The tree walk skips every subtree with neither, so the fixtures on layers the
// filter leaves out (most of an arena-wide box's, often) are never reached one by one. RADICAL_PHYSICS2D_QUERY_LAYERS=0
// takes every layer (the walk as before, for A/B).
struct QueryLayers {
    uint32_t solid = ~0u, sensor = ~0u;
};

bool layer_pruning() {
    static const bool on = [] {
        const char* e = std::getenv("RADICAL_PHYSICS2D_QUERY_LAYERS");
        return !(e && e[0] == '0' && e[1] == 0);
    }();
    return on;
}

QueryLayers layers_of(uint32_t mask, bool triggers) {
    if (!layer_pruning()) return {};
    return {mask, triggers ? mask : 0u};
}

QueryLayers layers_of(const ContactFilter& f) {
    return layers_of(f.use_layer_mask ? uint32_t(f.layer_mask) : ~0u, f.use_triggers);
}

// Every fixture whose fattened box touches `box`, on a layer `layers` takes, to `fn` (b2World::QueryAABB's walk).
template <class Fn>
void query_aabb(const b2AABB& box, QueryLayers layers, Fn&& fn) {
    struct Cb {
        const b2BroadPhase* bp;
        Fn* fn;
        QueryLayers layers;
        bool QueryCallback(int32 proxy_id) {
            (*fn)(static_cast<const b2FixtureProxy*>(bp->GetUserData(proxy_id))->fixture);
            return true;
        }
        bool LayersPass(uint32 solid, uint32 sensor) const {
            return ((solid & layers.solid) | (sensor & layers.sensor)) != 0;
        }
    } cb{&detail::world()->GetContactManager().m_broadPhase, &fn, layers};
    cb.bp->Query(&cb, box);
}

b2AABB point_box(b2Vec2 p) {
    b2AABB box;
    box.lowerBound = p - b2Vec2(b2_linearSlop, b2_linearSlop);
    box.upperBound = p + b2Vec2(b2_linearSlop, b2_linearSlop);
    return box;
}

bool fixture_test_point(b2Fixture* f, b2Vec2 p) { return f->TestPoint(p); }

// What the filter can say from the fixture alone (sensor, layer), before its collider is read (the tree walk's layer
// pruning already left out most of what this rejects; with RADICAL_PHYSICS2D_QUERY_LAYERS=0, all of it). On the Vita
// reading each candidate's collider and GameObject costs more than the rest of the test. filter_collider decides the
// rest.
bool fixture_may_pass(const b2Fixture* fx, const ContactFilter& f) {
    if (!f.use_triggers && fx->IsSensor()) return false;
    if (f.use_layer_mask && !((uint32_t(f.layer_mask) >> detail::fixture_layer(fx)) & 1u)) return false;
    return true;
}

// Whether two boxes overlap, `slop` apart counting: b2TestOverlap counts shapes closer than 10 epsilon as overlapping.
bool boxes_touch(const b2AABB& a, const b2AABB& b) {
    constexpr float slop = 10.0f * b2_epsilon;
    return a.lowerBound.x <= b.upperBound.x + slop && b.lowerBound.x <= a.upperBound.x + slop &&
           a.lowerBound.y <= b.upperBound.y + slop && b.lowerBound.y <= a.upperBound.y + slop;
}

// Shape `a` (child `ca`, its box `abox`) against fixture `f`. The tree hands back every fixture whose fattened box
// (Box2D pads it and stretches it along the motion) touches `abox`; the fixture's own box, which holds its shape where
// it is now, rules most of them out before the GJK test.
bool overlaps(const b2Shape* a, int32 ca, const b2AABB& abox, const b2Transform& xa, b2Fixture* f) {
    for (int32 cb = 0; cb < f->GetShape()->GetChildCount(); cb++)
        if (boxes_touch(abox, f->GetAABB(cb)) &&
            b2TestOverlap(a, ca, f->GetShape(), cb, xa, f->GetBody()->GetTransform()))
            return true;
    return false;
}

struct DepthCollider {
    float z;
    Collider2D* collider;
};

inline bool depth_before(const DepthCollider& a, const DepthCollider& b) {
    if (a.z != b.z) return a.z < b.z;
    return a.collider->instance_id < b.collider->instance_id;
}

// Overlap results in Unity's order: increasing Transform z (the single-result queries return the first), then by
// instance id. Stack-buffered up to 32 colliders (zero heap alloc, reentrant).
template <class OutVec>
void by_depth(OutVec& v) {
    const size_t n = v.size();
    if (n < 2) return;
    SmallBuf<DepthCollider, 32> keyed;
    for (size_t i = 0; i < n; i++) keyed.push_back({detail::depth_of(v[i]), v[i]});
    if (n <= 16) {
        for (size_t i = 1; i < n; i++) {
            const DepthCollider key = keyed[i];
            size_t j = i;
            while (j > 0 && depth_before(key, keyed[j - 1])) {
                keyed[j] = keyed[j - 1];
                --j;
            }
            keyed[j] = key;
        }
    } else {
        std::sort(keyed.begin(), keyed.end(), depth_before);
    }
    for (size_t i = 0; i < n; i++) v[i] = keyed[i].collider;
}

// Adds the collider to an overlap's results once.
template <class OutVec>
void add_once(OutVec& out, uint32_t mark, Collider2D* c) {
    c->query_mark = mark;
    out.push_back(c);
}

// Casts `shapes` (at `starts`) along `dir` for `dist`, keeping each collider's nearest hit; colliders marked with
// `skip_mark` are left out.
template <class OutVec>
void cast_shapes(const b2Shape* const* shapes, const b2Transform* starts, size_t count, b2Vec2 dir, float dist,
                 const ContactFilter& f, uint32_t skip_mark, OutVec& out) {
    const uint32_t mark = next_mark();
    const b2Vec2 translation = dist * dir;
    const bool start_in = settings().queries_start_in_colliders;
    for (size_t i = 0; i < count; i++) {
        const b2Shape* s = shapes[i];
        const b2Transform& xs = starts[i];
        for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
            b2AABB a0, a1;
            s->ComputeAABB(&a0, xs, cs);
            a1 = a0;
            a1.lowerBound += translation;
            a1.upperBound += translation;
            b2AABB swept;
            swept.Combine(a0, a1);
            query_aabb(swept, layers_of(f), [&](b2Fixture* fx) {
                if (!fixture_may_pass(fx, f)) return;
                Collider2D* c = collider_of(fx);
                if (!c || (skip_mark && c->skip_mark == skip_mark) || !filter_collider(c, f)) return;
                for (int32 ct = 0; ct < fx->GetShape()->GetChildCount(); ct++) {
                    const b2Transform& xt = fx->GetBody()->GetTransform();
                    if (b2TestOverlap(s, cs, fx->GetShape(), ct, xs, xt)) {
                        if (!start_in) return;  // a collider the cast starts in is ignored
                        Hit h;
                        h.collider = c;
                        h.centroid = from_b2(xs.p);
                        h.point = from_b2(xs.p);
                        h.normal = {-dir.x, -dir.y};
                        h.distance = 0;
                        h.fraction = 0;
                        if (filter_normal(h.normal, f)) keep_nearest(out, mark, h);
                        return;
                    }
                    b2ShapeCastInput in;
                    in.proxyA.Set(fx->GetShape(), ct);
                    in.proxyB.Set(s, cs);
                    in.transformA = xt;
                    in.transformB = xs;
                    in.translationB = translation;
                    b2ShapeCastOutput o;
                    if (!b2ShapeCast(&o, &in)) continue;
                    Hit h;
                    h.collider = c;
                    h.fraction = o.lambda;
                    h.distance = o.lambda * dist;
                    h.point = from_b2(o.point);
                    // Box2D's normal points from the target into the cast shape's path; Unity's is the target's
                    // surface normal, facing the caster.
                    b2Vec2 n = o.normal;
                    if (b2Dot(n, dir) > 0) n = -n;
                    h.normal = from_b2(n);
                    h.centroid = from_b2(xs.p + h.distance * dir);
                    if (filter_normal(h.normal, f)) keep_nearest(out, mark, h);
                }
            });
        }
    }
}

// The skip marks of collider_cast (its casters and their siblings), apart from the query marks.
uint32_t g_skip_mark = 0;
uint32_t next_skip_mark() {
    if (++g_skip_mark == 0) {
        for (Collider2D* c : detail::colliders()) c->skip_mark = 0;
        g_skip_mark = 1;
    }
    return g_skip_mark;
}

template <class OutVec>
void rescale_fractions(OutVec& out, float distance) {
    if (std::isfinite(distance) && distance > 0)
        for (Hit& h : out) h.fraction = h.distance / distance;
}

}  // namespace

bool filter_collider(const Collider2D* c, const ContactFilter& f) {
    if (!detail::in_world(c)) return false;
    if (c->destroyed || !c->enabled) return false;
    if (!f.use_triggers && c->is_trigger) return false;
    if (f.use_layer_mask && !((uint32_t(f.layer_mask) >> (detail::layer_of(c) & 31)) & 1u)) return false;
    // Physics2D's legacy queries (Raycast(origin, dir, distance, mask) and the like) set a depth range of -inf..inf:
    // every z (NaN too) is inside it, so the Transform's world z, a walk up its parents, isn't needed.
    if (f.use_depth && !(std::isinf(f.min_depth) && std::isinf(f.max_depth) && f.min_depth != f.max_depth)) {
        const float lo = std::min(f.min_depth, f.max_depth), hi = std::max(f.min_depth, f.max_depth);
        const float z = detail::depth_of(c);
        const bool outside = z < lo || z > hi;
        if (f.use_outside_depth ? !outside : outside) return false;
    } else if (f.use_depth && f.use_outside_depth) {
        return false;  // nothing is outside -inf..inf
    }
    return true;
}

bool filter_normal(Vector2 n, const ContactFilter& f) {
    if (!f.use_normal_angle) return true;
    float ang = detmath::atan2(n.y, n.x) / kDeg;
    if (ang < 0) ang += 360.0f;
    const bool inside = ang >= f.min_normal_angle && ang <= f.max_normal_angle;
    return f.use_outside_normal_angle ? !inside : inside;
}

namespace {

inline bool aabb_contains_point_slop(const b2AABB& aabb, const b2Vec2& p) {
    return p.x >= aabb.lowerBound.x - b2_linearSlop && p.x <= aabb.upperBound.x + b2_linearSlop &&
           p.y >= aabb.lowerBound.y - b2_linearSlop && p.y <= aabb.upperBound.y + b2_linearSlop;
}

// Single-walk BVH raycast for all hits: every fixture containing p1 has p1 strictly inside its fat AABB (padded by
// b2_aabbExtension = 0.1) and inside segmentAABB, so b2DynamicTree::RayCast visits all start-in candidates in the same
// tree walk as the ray itself (eliminating the redundant point_box QueryAABB walk when dist > 0).
template <class OutVec>
void raycast_hits(Vector2 origin, b2Vec2 d, float dist, const ContactFilter& f, OutVec& out) {
    const uint32_t mark = next_mark();
    const b2Vec2 p1 = to_b2(origin);
    const Vector2 start_in_normal{-d.x, -d.y};
    const bool start_in_ok = settings().queries_start_in_colliders && filter_normal(start_in_normal, f);
    const QueryLayers layers = layers_of(f);
    const b2Vec2 p2 = p1 + dist * d;

    if (dist <= 0 || (p2 - p1).LengthSquared() <= 0.0f) {
        if (start_in_ok) {
            query_aabb(point_box(p1), layers, [&](b2Fixture* fx) {
                if (!fixture_may_pass(fx, f)) return;
                Collider2D* c = collider_of(fx);
                if (!c || !filter_collider(c, f) || !fixture_test_point(fx, p1)) return;
                Hit h;
                h.collider = c;
                h.centroid = h.point = origin;
                h.normal = start_in_normal;
                keep_nearest(out, mark, h);
            });
        }
        return;
    }

    struct Walk {
        const b2BroadPhase* bp;
        const ContactFilter* f;
        QueryLayers layers;
        Vector2 origin;
        b2Vec2 p1;
        Vector2 start_in_normal;
        float dist;
        uint32_t mark;
        bool start_in_ok;
        OutVec* out;
        bool LayersPass(uint32 solid, uint32 sensor) const {
            return ((solid & layers.solid) | (sensor & layers.sensor)) != 0;
        }
        bool StartBox(b2AABB& box) const {
            if (!start_in_ok) return false;
            box = point_box(p1);
            return true;
        }
        float RayCastCallback(const b2RayCastInput& input, int32 proxy_id) {
            const auto* proxy = static_cast<const b2FixtureProxy*>(bp->GetUserData(proxy_id));
            b2Fixture* fx = proxy->fixture;
            if (!fixture_may_pass(fx, *f)) return -1.0f;
            if (start_in_ok && aabb_contains_point_slop(proxy->aabb, p1) && fixture_test_point(fx, p1)) {
                Collider2D* c = collider_of(fx);
                if (c && filter_collider(c, *f)) {
                    Hit h;
                    h.collider = c;
                    h.centroid = h.point = origin;
                    h.normal = start_in_normal;
                    keep_nearest(*out, mark, h);
                }
                return -1.0f;
            }
            b2RayCastOutput o;
            if (!fx->RayCast(&o, input, proxy->childIndex)) return -1.0f;
            Collider2D* c = collider_of(fx);
            if (!c || !filter_collider(c, *f) || !filter_normal(from_b2(o.normal), *f)) return -1.0f;
            const b2Vec2 point = (1.0f - o.fraction) * input.p1 + o.fraction * input.p2;
            Hit h;
            h.collider = c;
            h.centroid = h.point = from_b2(point);
            h.normal = from_b2(o.normal);
            h.fraction = o.fraction;
            h.distance = o.fraction * dist;
            keep_nearest(*out, mark, h);
            // Returning -1 keeps maxFraction unchanged without making b2DynamicTree recompute segmentAABB.
            return -1.0f;
        }
    } walk{&detail::world()->GetContactManager().m_broadPhase, &f, layers, origin, p1, start_in_normal, dist, mark,
           start_in_ok, &out};

    b2RayCastInput input;
    input.maxFraction = 1.0f;
    input.p1 = p1;
    input.p2 = p2;
    walk.bp->RayCast(&walk, input);
}

// Single-walk BVH raycast for the nearest hit only: tracks `best` directly on stack (no vector or query_mark), and
// clips maxFraction with a small tie-preserving margin so identical-fraction ties still resolve by instance_id.
bool raycast_first_dir(Vector2 origin, b2Vec2 d, float dist, float orig_distance, const ContactFilter& f, Hit& hit) {
    const b2Vec2 p1 = to_b2(origin);
    const Vector2 start_in_normal{-d.x, -d.y};
    const bool start_in_ok = settings().queries_start_in_colliders && filter_normal(start_in_normal, f);
    const QueryLayers layers = layers_of(f);
    const b2Vec2 p2 = p1 + dist * d;
    bool found = false;
    Hit best{};

    if (dist <= 0 || (p2 - p1).LengthSquared() <= 0.0f) {
        if (start_in_ok) {
            query_aabb(point_box(p1), layers, [&](b2Fixture* fx) {
                if (!fixture_may_pass(fx, f)) return;
                Collider2D* c = collider_of(fx);
                if (!c || !filter_collider(c, f) || !fixture_test_point(fx, p1)) return;
                Hit h;
                h.collider = c;
                h.centroid = h.point = origin;
                h.normal = start_in_normal;
                if (!found || hit_before(h, best)) {
                    best = h;
                    found = true;
                }
            });
        }
        if (!found) return false;
        hit = best;
        if (std::isfinite(orig_distance) && orig_distance > 0) hit.fraction = hit.distance / orig_distance;
        return true;
    }

    struct Walk {
        const b2BroadPhase* bp;
        const ContactFilter* f;
        QueryLayers layers;
        Vector2 origin;
        b2Vec2 p1;
        Vector2 start_in_normal;
        float dist;
        bool start_in_ok;
        bool* found;
        Hit* best;
        bool LayersPass(uint32 solid, uint32 sensor) const {
            return ((solid & layers.solid) | (sensor & layers.sensor)) != 0;
        }
        bool StartBox(b2AABB& box) const {
            if (!start_in_ok) return false;
            box = point_box(p1);
            return true;
        }
        float RayCastCallback(const b2RayCastInput& input, int32 proxy_id) {
            const auto* proxy = static_cast<const b2FixtureProxy*>(bp->GetUserData(proxy_id));
            b2Fixture* fx = proxy->fixture;
            if (!fixture_may_pass(fx, *f)) return -1.0f;
            if (start_in_ok && aabb_contains_point_slop(proxy->aabb, p1) && fixture_test_point(fx, p1)) {
                Collider2D* c = collider_of(fx);
                if (c && filter_collider(c, *f)) {
                    Hit h;
                    h.collider = c;
                    h.centroid = h.point = origin;
                    h.normal = start_in_normal;
                    if (!*found || hit_before(h, *best)) {
                        *best = h;
                        *found = true;
                    }
                    // Keep a positive clip margin so any other start-in collider still overlaps segmentAABB for
                    // instance-id tie breaking (0 would terminate the walk immediately).
                    constexpr float clip = 1e-6f;
                    return clip < input.maxFraction ? clip : -1.0f;
                }
                return -1.0f;
            }
            b2RayCastOutput o;
            if (!fx->RayCast(&o, input, proxy->childIndex)) return -1.0f;
            if (*found && o.fraction > best->fraction) return -1.0f;
            Collider2D* c = collider_of(fx);
            if (!c || !filter_collider(c, *f) || !filter_normal(from_b2(o.normal), *f)) return -1.0f;
            const b2Vec2 point = (1.0f - o.fraction) * input.p1 + o.fraction * input.p2;
            Hit h;
            h.collider = c;
            h.centroid = h.point = from_b2(point);
            h.normal = from_b2(o.normal);
            h.fraction = o.fraction;
            h.distance = o.fraction * dist;
            if (!*found || hit_before(h, *best)) {
                *best = h;
                *found = true;
            }
            const float clip = std::min(best->fraction + std::max(best->fraction * 1e-4f, 1e-6f), 1.0f);
            return clip < input.maxFraction ? clip : -1.0f;
        }
    } walk{&detail::world()->GetContactManager().m_broadPhase, &f, layers, origin, p1, start_in_normal, dist,
           start_in_ok, &found, &best};

    b2RayCastInput input;
    input.maxFraction = 1.0f;
    input.p1 = p1;
    input.p2 = p2;
    walk.bp->RayCast(&walk, input);
    if (!found) return false;
    hit = best;
    if (std::isfinite(orig_distance) && orig_distance > 0) hit.fraction = hit.distance / orig_distance;
    return true;
}

bool ray_args(Vector2 origin, Vector2 dir, b2Vec2& d) {
    const float len = detmath::hypot(dir.x, dir.y);
    if (!(len > 0) || !std::isfinite(origin.x) || !std::isfinite(origin.y)) return false;
    d = {dir.x / len, dir.y / len};
    return true;
}

template <class OutVec>
void raycast_impl(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, OutVec& out) {
    out.clear();
    prepare_query();
    b2Vec2 d;
    if (!detail::world() || !ray_args(origin, dir, d)) return;
    raycast_hits(origin, d, query_distance(distance), f, out);
    sort_hits(out);
    rescale_fractions(out, distance);
}

template <class OutVec>
void shape_cast_impl(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                     float distance, const ContactFilter& f, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world()) return;
    const float len = detmath::hypot(dir.x, dir.y);
    if (!(len > 0)) return;
    const b2Vec2 d{dir.x / len, dir.y / len};
    const float dist = query_distance(distance);
    QueryShapes shapes;
    query_shapes(kind, size, capsule_direction, shapes);
    const b2Transform xf = make_xf(origin, angle * kDeg);
    const b2Transform starts[3] = {xf, xf, xf};
    cast_shapes(shapes.list, starts, size_t(shapes.count), d, dist, f, 0, out);
    sort_hits(out);
    for (Hit& h : out) h.centroid = {origin.x + d.x * h.distance, origin.y + d.y * h.distance};
    rescale_fractions(out, distance);
}

template <class OutVec>
void collider_cast_impl(Collider2D* const* casters, size_t caster_count, Vector2 dir, float distance,
                        const ContactFilter& f, bool ignore_siblings, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !casters || caster_count == 0) return;
    const float len = detmath::hypot(dir.x, dir.y);
    if (!(len > 0)) return;
    const b2Vec2 d{dir.x / len, dir.y / len};
    const float dist = query_distance(distance);
    const uint32_t skip = next_skip_mark();
    SmallBuf<const b2Shape*, 32> shapes;
    SmallBuf<b2Transform, 32> starts;
    for (size_t i = 0; i < caster_count; i++) {
        Collider2D* c = casters[i];
        if (!detail::in_world(c)) continue;
        c->skip_mark = skip;
        for (b2Fixture* fx : c->fixtures) {
            shapes.push_back(fx->GetShape());
            starts.push_back(c->host->GetTransform());
        }
        if (ignore_siblings && !c->own_body)
            for (Collider2D* o : detail::colliders())
                if (o->host == c->host) o->skip_mark = skip;
    }
    cast_shapes(shapes.data(), starts.data(), shapes.size(), d, dist, f, skip, out);
    sort_hits(out);
    rescale_fractions(out, distance);
}

template <class OutVec>
void ray_intersection_impl(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world()) return;
    const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (!(len > 0)) return;
    const Vector3 d{dir.x / len, dir.y / len, dir.z / len};
    const float dist = query_distance(distance);
    const Vector3 end{origin.x + d.x * dist, origin.y + d.y * dist, origin.z + d.z * dist};
    b2AABB box;
    box.lowerBound = {std::min(origin.x, end.x) - b2_linearSlop, std::min(origin.y, end.y) - b2_linearSlop};
    box.upperBound = {std::max(origin.x, end.x) + b2_linearSlop, std::max(origin.y, end.y) + b2_linearSlop};
    const uint32_t mark = next_mark();
    query_aabb(box, layers_of(uint32_t(layer_mask), true), [&](b2Fixture* fx) {
        if (!((uint32_t(layer_mask) >> detail::fixture_layer(fx)) & 1u)) return;
        Collider2D* c = collider_of(fx);
        if (!c || !detail::in_world(c) || !((uint32_t(layer_mask) >> (detail::layer_of(c) & 31)) & 1u)) return;
        // Where the ray crosses the collider's plane (its Transform's z).
        const float z = detail::depth_of(c);
        float t;
        if (std::fabs(d.z) > 1e-6f) {
            t = (z - origin.z) / d.z;
        } else {
            t = 0;  // a ray in the XY plane: tested where it starts
        }
        if (t < 0 || t > dist) return;
        const b2Vec2 p{origin.x + d.x * t, origin.y + d.y * t};
        if (!fx->TestPoint(p)) return;
        Hit h;
        h.collider = c;
        h.centroid = h.point = from_b2(p);
        h.normal = {-d.x, -d.y};
        h.distance = t;
        h.fraction = dist > 0 ? t / dist : 0;
        keep_nearest(out, mark, h);
    });
    sort_hits(out);
}

template <class OutVec>
void overlap_point_impl(Vector2 p, const ContactFilter& f, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world()) return;
    const uint32_t mark = next_mark();
    query_aabb(point_box(to_b2(p)), layers_of(f), [&](b2Fixture* fx) {
        if (!fixture_may_pass(fx, f)) return;
        Collider2D* c = collider_of(fx);
        if (!c || c->query_mark == mark || !filter_collider(c, f) || !fx->TestPoint(to_b2(p))) return;
        add_once(out, mark, c);
    });
    by_depth(out);
}

template <class OutVec>
void overlap_shape_impl(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction,
                        const ContactFilter& f, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world()) return;
    QueryShapes shapes;
    query_shapes(kind, size, capsule_direction, shapes);
    const b2Transform xf = make_xf(center, angle * kDeg);
    const uint32_t mark = next_mark();
    for (int i = 0; i < shapes.count; i++) {
        const b2Shape* s = shapes.list[i];
        for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
            b2AABB box;
            s->ComputeAABB(&box, xf, cs);
            query_aabb(box, layers_of(f), [&](b2Fixture* fx) {
                if (!fixture_may_pass(fx, f)) return;
                Collider2D* c = collider_of(fx);
                if (!c || c->query_mark == mark || !filter_collider(c, f) || !overlaps(s, cs, box, xf, fx)) return;
                add_once(out, mark, c);
            });
        }
    }
    by_depth(out);
}

// Profile counters of a query's parts (RADICAL_PROFILE=1), null otherwise.
profile::Counter* query_counter(profile::Counter*& slot, const char* name) {
    if (!profile::enabled()) return nullptr;
    if (!slot) slot = profile::counter(name);
    return slot;
}

template <class OutVec>
void overlap_collider_impl(const Collider2D* self, const ContactFilter& f, OutVec& out) {
    out.clear();
    {
        static profile::Counter* p_prepare = nullptr;
        profile::Scope timed(query_counter(p_prepare, "physics2d: query prepare"));
        prepare_query();
    }
    if (!detail::world() || !detail::in_world(self)) return;
    static profile::Counter* p_overlap = nullptr;
    profile::Scope timed(query_counter(p_overlap, "physics2d: overlap_collider"));
    const uint32_t mark = next_mark();
    for (b2Fixture* mine : self->fixtures) {
        const b2Transform& xf = mine->GetBody()->GetTransform();
        for (int32 cs = 0; cs < mine->GetShape()->GetChildCount(); cs++) {
            const b2AABB& box = mine->GetAABB(cs);
            query_aabb(box, layers_of(f), [&](b2Fixture* fx) {
                // Unity leaves out the colliders on the caller's own Rigidbody2D (they never contact each other);
                // a collider without one has a static body of its own, shared with nothing. (A collider's fixtures
                // are on its host body, so the fixture's body tells it.)
                if (fx->GetBody() == mine->GetBody() || !fixture_may_pass(fx, f)) return;
                Collider2D* c = collider_of(fx);
                if (!c || c->query_mark == mark || !filter_collider(c, f) || !overlaps(mine->GetShape(), cs, box, xf, fx))
                    return;
                add_once(out, mark, c);
            });
        }
    }
    by_depth(out);
}

}  // namespace

void raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, std::vector<Hit>& out) {
    raycast_impl(origin, dir, distance, f, out);
}

void raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, SmallBuf<Hit, 32>& out) {
    raycast_impl(origin, dir, distance, f, out);
}

std::vector<Hit> raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f) {
    std::vector<Hit> out;
    raycast_impl(origin, dir, distance, f, out);
    return out;
}

bool raycast_first(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, Hit& hit) {
    prepare_query();
    b2Vec2 d;
    if (!detail::world() || !ray_args(origin, dir, d)) return false;
    return raycast_first_dir(origin, d, query_distance(distance), distance, f, hit);
}

void linecast(Vector2 a, Vector2 b, const ContactFilter& f, SmallBuf<Hit, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !std::isfinite(a.x) || !std::isfinite(a.y)) return;
    const Vector2 delta{b.x - a.x, b.y - a.y};
    const float len = detmath::hypot(delta.x, delta.y);
    if (!(len > 0)) return;
    const b2Vec2 d{delta.x / len, delta.y / len};
    raycast_hits(a, d, query_distance(len), f, out);
    sort_hits(out);
    rescale_fractions(out, len);
}

bool linecast_first(Vector2 a, Vector2 b, const ContactFilter& f, Hit& hit) {
    prepare_query();
    if (!detail::world() || !std::isfinite(a.x) || !std::isfinite(a.y)) return false;
    const Vector2 delta{b.x - a.x, b.y - a.y};
    const float len = detmath::hypot(delta.x, delta.y);
    if (!(len > 0)) return false;
    const b2Vec2 d{delta.x / len, delta.y / len};
    return raycast_first_dir(a, d, query_distance(len), len, f, hit);
}

void shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                float distance, const ContactFilter& f, std::vector<Hit>& out) {
    shape_cast_impl(kind, origin, size, angle, capsule_direction, dir, distance, f, out);
}

void shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                float distance, const ContactFilter& f, SmallBuf<Hit, 32>& out) {
    shape_cast_impl(kind, origin, size, angle, capsule_direction, dir, distance, f, out);
}

std::vector<Hit> shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                            float distance, const ContactFilter& f) {
    std::vector<Hit> out;
    shape_cast_impl(kind, origin, size, angle, capsule_direction, dir, distance, f, out);
    return out;
}

std::vector<Hit> collider_cast(const std::vector<Collider2D*>& casters, Vector2 dir, float distance,
                               const ContactFilter& f, bool ignore_siblings) {
    std::vector<Hit> out;
    collider_cast_impl(casters.data(), casters.size(), dir, distance, f, ignore_siblings, out);
    return out;
}

void collider_cast(Collider2D* const* casters, size_t caster_count, Vector2 dir, float distance,
                   const ContactFilter& f, bool ignore_siblings, SmallBuf<Hit, 32>& out) {
    collider_cast_impl(casters, caster_count, dir, distance, f, ignore_siblings, out);
}

std::vector<Hit> ray_intersection(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask) {
    std::vector<Hit> out;
    ray_intersection_impl(origin, dir, distance, layer_mask, out);
    return out;
}

void ray_intersection(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask, SmallBuf<Hit, 32>& out) {
    ray_intersection_impl(origin, dir, distance, layer_mask, out);
}

void overlap_point(Vector2 p, const ContactFilter& f, std::vector<Collider2D*>& out) {
    overlap_point_impl(p, f, out);
}

void overlap_point(Vector2 p, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out) {
    overlap_point_impl(p, f, out);
}

std::vector<Collider2D*> overlap_point(Vector2 p, const ContactFilter& f) {
    std::vector<Collider2D*> out;
    overlap_point_impl(p, f, out);
    return out;
}

Collider2D* overlap_point_first(Vector2 p, const ContactFilter& f) {
    prepare_query();
    if (!detail::world()) return nullptr;
    Collider2D* best = nullptr;
    float best_z = 0.0f;
    const b2Vec2 bp = to_b2(p);
    query_aabb(point_box(bp), layers_of(f), [&](b2Fixture* fx) {
        if (!fixture_may_pass(fx, f)) return;
        Collider2D* c = collider_of(fx);
        if (!c || c == best || !filter_collider(c, f) || !fx->TestPoint(bp)) return;
        const float z = detail::depth_of(c);
        if (!best || depth_before({z, c}, {best_z, best})) {
            best = c;
            best_z = z;
        }
    });
    return best;
}

void overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction, const ContactFilter& f,
                   std::vector<Collider2D*>& out) {
    overlap_shape_impl(kind, center, size, angle, capsule_direction, f, out);
}

void overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction, const ContactFilter& f,
                   SmallBuf<Collider2D*, 32>& out) {
    overlap_shape_impl(kind, center, size, angle, capsule_direction, f, out);
}

std::vector<Collider2D*> overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction,
                                       const ContactFilter& f) {
    std::vector<Collider2D*> out;
    overlap_shape_impl(kind, center, size, angle, capsule_direction, f, out);
    return out;
}

Collider2D* overlap_shape_first(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction,
                                const ContactFilter& f) {
    prepare_query();
    if (!detail::world()) return nullptr;
    QueryShapes shapes;
    query_shapes(kind, size, capsule_direction, shapes);
    const b2Transform xf = make_xf(center, angle * kDeg);
    Collider2D* best = nullptr;
    float best_z = 0.0f;
    for (int i = 0; i < shapes.count; i++) {
        const b2Shape* s = shapes.list[i];
        for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
            b2AABB box;
            s->ComputeAABB(&box, xf, cs);
            query_aabb(box, layers_of(f), [&](b2Fixture* fx) {
                if (!fixture_may_pass(fx, f)) return;
                Collider2D* c = collider_of(fx);
                if (!c || c == best || !filter_collider(c, f) || !overlaps(s, cs, box, xf, fx)) return;
                const float z = detail::depth_of(c);
                if (!best || depth_before({z, c}, {best_z, best})) {
                    best = c;
                    best_z = z;
                }
            });
        }
    }
    return best;
}

void overlap_collider(const Collider2D* self, const ContactFilter& f, std::vector<Collider2D*>& out) {
    overlap_collider_impl(self, f, out);
}

void overlap_collider(const Collider2D* self, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out) {
    overlap_collider_impl(self, f, out);
}

std::vector<Collider2D*> overlap_collider(const Collider2D* self, const ContactFilter& f) {
    std::vector<Collider2D*> out;
    overlap_collider_impl(self, f, out);
    return out;
}

bool collider_overlap_point(const Collider2D* c, Vector2 p) {
    prepare_query();
    if (!detail::in_world(c)) return false;
    for (b2Fixture* fx : c->fixtures)
        if (fx->TestPoint(to_b2(p))) return true;
    return false;
}

bool collider_bounds(const Collider2D* c, Vector2& lo, Vector2& hi) {
    prepare_query();
    if (!c || !c->host || c->fixtures.empty()) return false;
    bool any = false;
    b2AABB all;
    all.lowerBound = all.upperBound = b2Vec2(0, 0);
    for (b2Fixture* fx : c->fixtures) {
        const b2Shape* s = fx->GetShape();
        for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
            b2AABB box;
            s->ComputeAABB(&box, c->host->GetTransform(), cs);
            // Box2D pads polygons and edges by their skin; Unity's bounds are the shape's own.
            if (s->GetType() == b2Shape::e_polygon || s->GetType() == b2Shape::e_edge) {
                const float skin = std::min(b2_polygonRadius, 0.5f * (box.upperBound.x - box.lowerBound.x));
                box.lowerBound += b2Vec2(skin, skin);
                box.upperBound -= b2Vec2(skin, skin);
            }
            if (!any) all = box;
            else all.Combine(box);
            any = true;
        }
    }
    if (!any) return false;
    lo = from_b2(all.lowerBound);
    hi = from_b2(all.upperBound);
    return true;
}

Vector2 closest_point(const Collider2D* c, Vector2 p) {
    prepare_query();
    if (!detail::in_world(c)) return p;
    const b2Vec2 bp = to_b2(p);
    float best = std::numeric_limits<float>::infinity();
    Vector2 out = p;
    b2CircleShape point;
    point.m_radius = 0;
    for (b2Fixture* fx : c->fixtures) {
        if (fx->TestPoint(bp)) return p;
        for (int32 cs = 0; cs < fx->GetShape()->GetChildCount(); cs++) {
            b2DistanceInput in;
            in.proxyA.Set(fx->GetShape(), cs);
            in.proxyB.Set(&point, 0);
            in.transformA = fx->GetBody()->GetTransform();
            in.transformB = make_xf(p, 0);
            in.useRadii = true;
            b2SimplexCache cache;
            cache.count = 0;
            b2DistanceOutput o;
            b2Distance(&o, &cache, &in);
            if (o.distance < best) {
                best = o.distance;
                out = from_b2(o.pointA);
            }
        }
    }
    return out;
}

Distance collider_distance(const Collider2D* a, const Collider2D* b) {
    prepare_query();
    Distance d;
    if (!detail::in_world(a) || !detail::in_world(b)) return d;
    float best = std::numeric_limits<float>::infinity();
    for (b2Fixture* fa : a->fixtures) {
        for (b2Fixture* fb : b->fixtures) {
            for (int32 ca = 0; ca < fa->GetShape()->GetChildCount(); ca++) {
                for (int32 cb = 0; cb < fb->GetShape()->GetChildCount(); cb++) {
                    b2DistanceInput in;
                    in.proxyA.Set(fa->GetShape(), ca);
                    in.proxyB.Set(fb->GetShape(), cb);
                    in.transformA = fa->GetBody()->GetTransform();
                    in.transformB = fb->GetBody()->GetTransform();
                    in.useRadii = true;
                    b2SimplexCache cache;
                    cache.count = 0;
                    b2DistanceOutput o;
                    b2Distance(&o, &cache, &in);
                    if (o.distance >= best) continue;
                    best = o.distance;
                    d.point_a = from_b2(o.pointA);
                    d.point_b = from_b2(o.pointB);
                    d.distance = o.distance;
                    // ColliderDistance2D.normal points from pointB to pointA.
                    b2Vec2 n = o.pointA - o.pointB;
                    if (n.Normalize() > 0) d.normal = from_b2(n);
                }
            }
        }
    }
    d.valid = std::isfinite(best);
    return d;
}

}  // namespace radical::physics2d

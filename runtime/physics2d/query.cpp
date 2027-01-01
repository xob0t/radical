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

inline bool float_before(float a, float b) {
    const bool an = std::isnan(a), bn = std::isnan(b);
    if (an != bn) return !an;  // non-NaN values before NaN
    return a < b;
}

bool hit_before(const Hit& a, const Hit& b) {
    if (float_before(a.fraction, b.fraction)) return true;
    if (float_before(b.fraction, a.fraction)) return false;
    const float za = detail::depth_of(a.collider);
    const float zb = detail::depth_of(b.collider);
    if (float_before(za, zb)) return true;
    if (float_before(zb, za)) return false;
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
        auto circle = [&](int idx, b2Vec2 c) {
            b2CircleShape& s = out.circles[idx];
            s.m_p = c;
            s.m_radius = r;
            out.list[out.count++] = &s;
        };
        if (half <= b2_linearSlop) {
            circle(0, {0, 0});
            return;
        }
        out.box.SetAsBox(vertical ? r : half, vertical ? half : r);
        out.box.m_radius = 0;
        out.list[out.count++] = &out.box;
        circle(0, half * axis);
        circle(1, -half * axis);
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

// Returns true when at least one in-world multi-fixture collider exists on a layer/sensor-kind accepted by `f`,
// and writes the pruned QueryLayers mask for the queriesStartInColliders=false exclusion walk into `out_layers`.
inline bool multi_fixture_start_in_layers(const ContactFilter& f, QueryLayers full_layers, QueryLayers& out_layers) {
    uint32_t mf_solid = 0, mf_sensor = 0;
    detail::multi_fixture_layers(mf_solid, mf_sensor);
    const uint32_t query_mask = f.use_layer_mask ? uint32_t(f.layer_mask) : ~0u;
    const uint32_t need_solid = query_mask & mf_solid;
    const uint32_t need_sensor = f.use_triggers ? (query_mask & mf_sensor) : 0u;
    if ((need_solid | need_sensor) == 0u) return false;
    out_layers = layer_pruning() ? QueryLayers{need_solid, need_sensor} : full_layers;
    return true;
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
    if (float_before(a.z, b.z)) return true;
    if (float_before(b.z, a.z)) return false;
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

// Box2D contact manifold for two overlapping shapes: point (mean of world contact points) and normal (from target A
// to caster B), matching Unity's overlapping shape-cast results. Returns false if Box2D produces no manifold points.
bool overlap_manifold(const b2Shape* target, int32 ct, const b2Transform& xt, const b2Shape* caster, int32 cs,
                      const b2Transform& xs, float caster_radius_override, Vector2& out_point, Vector2& out_normal) {
    b2EdgeShape target_edge, caster_edge;
    const b2Shape* sa = target;
    const b2Shape* sb = caster;
    if (sa->GetType() == b2Shape::e_chain) {
        static_cast<const b2ChainShape*>(sa)->GetChildEdge(&target_edge, ct);
        sa = &target_edge;
    }
    if (sb->GetType() == b2Shape::e_chain) {
        static_cast<const b2ChainShape*>(sb)->GetChildEdge(&caster_edge, cs);
        sb = &caster_edge;
    }

    const b2Shape::Type ta = sa->GetType();
    const b2Shape::Type tb = sb->GetType();
    b2Manifold m{};
    bool flipped = false;
    if (ta == b2Shape::e_circle && tb == b2Shape::e_circle) {
        b2CollideCircles(&m, static_cast<const b2CircleShape*>(sa), xt, static_cast<const b2CircleShape*>(sb), xs);
    } else if (ta == b2Shape::e_polygon && tb == b2Shape::e_circle) {
        b2CollidePolygonAndCircle(&m, static_cast<const b2PolygonShape*>(sa), xt, static_cast<const b2CircleShape*>(sb),
                                  xs);
    } else if (ta == b2Shape::e_circle && tb == b2Shape::e_polygon) {
        b2CollidePolygonAndCircle(&m, static_cast<const b2PolygonShape*>(sb), xs, static_cast<const b2CircleShape*>(sa),
                                  xt);
        flipped = true;
    } else if (ta == b2Shape::e_polygon && tb == b2Shape::e_polygon) {
        b2CollidePolygons(&m, static_cast<const b2PolygonShape*>(sa), xt, static_cast<const b2PolygonShape*>(sb), xs);
    } else if (ta == b2Shape::e_edge && tb == b2Shape::e_circle) {
        b2CollideEdgeAndCircle(&m, static_cast<const b2EdgeShape*>(sa), xt, static_cast<const b2CircleShape*>(sb), xs);
    } else if (ta == b2Shape::e_circle && tb == b2Shape::e_edge) {
        b2CollideEdgeAndCircle(&m, static_cast<const b2EdgeShape*>(sb), xs, static_cast<const b2CircleShape*>(sa), xt);
        flipped = true;
    } else if (ta == b2Shape::e_edge && tb == b2Shape::e_polygon) {
        b2CollideEdgeAndPolygon(&m, static_cast<const b2EdgeShape*>(sa), xt, static_cast<const b2PolygonShape*>(sb),
                                xs);
    } else if (ta == b2Shape::e_polygon && tb == b2Shape::e_edge) {
        b2CollideEdgeAndPolygon(&m, static_cast<const b2EdgeShape*>(sb), xs, static_cast<const b2PolygonShape*>(sa),
                                xt);
        flipped = true;
    } else {
        return false;
    }
    if (m.pointCount <= 0) return false;

    const float ra = sa->m_radius;
    const float rb = (tb == b2Shape::e_polygon && caster_radius_override >= 0.0f) ? caster_radius_override : sb->m_radius;
    b2WorldManifold wm{};
    if (!flipped) {
        wm.Initialize(&m, xt, ra, xs, rb);
        out_normal = from_b2(wm.normal);
    } else {
        wm.Initialize(&m, xs, rb, xt, ra);
        out_normal = {-wm.normal.x, -wm.normal.y};
    }
    if (m.pointCount == 1) {
        out_point = from_b2(wm.points[0]);
    } else {
        out_point = from_b2(0.5f * (wm.points[0] + wm.points[1]));
    }
    return true;
}

template <class Buf>
inline bool contains_collider(const Buf& buf, const Collider2D* c) {
    for (size_t i = 0; i < buf.size(); i++)
        if (buf[i] == c) return true;
    return false;
}

// Casts `shapes` (at `starts`) along `dir` for `dist`, keeping each collider's nearest hit; colliders marked with
// `skip_mark` are left out. When displacement is zero (zero direction or zero distance), still tests overlapping
// colliders when `queriesStartInColliders` is enabled. All constituent sub-shapes of the caster are resolved per target
// fixture child before applying `filter_normal`, so a multi-shape primitive (such as a capsule) cannot leak a secondary
// sub-shape's normal when its primary hit is rejected by `ContactFilter2D.useNormalAngle`.
template <class OutVec>
void cast_shapes(const b2Shape* const* shapes, const b2Transform* starts, size_t count, b2Vec2 dir, float dist,
                 const ContactFilter& f, uint32_t skip_mark, float poly_radius_override, OutVec& out,
                 int start_in_override = -1) {
    if (count == 0) return;
    const uint32_t mark = next_mark();
    const b2Vec2 translation = dist * dir;
    const bool has_sweep = translation.LengthSquared() > 0.0f;
    const bool start_in =
        start_in_override >= 0 ? (start_in_override != 0) : settings().queries_start_in_colliders;
    if (!has_sweep && !start_in) return;

    b2AABB start_box{};
    b2AABB swept{};
    bool has_box = false;
    for (size_t i = 0; i < count; i++) {
        const b2Shape* s = shapes[i];
        const b2Transform& xs = starts[i];
        for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
            b2AABB a0;
            s->ComputeAABB(&a0, xs, cs);
            b2AABB box = a0;
            if (has_sweep) {
                b2AABB a1 = a0;
                a1.lowerBound += translation;
                a1.upperBound += translation;
                box.Combine(a0, a1);
            }
            if (!has_box) {
                start_box = a0;
                swept = box;
                has_box = true;
            } else {
                start_box.Combine(a0);
                swept.Combine(box);
            }
        }
    }
    if (!has_box) return;

    // When queriesStartInColliders is false, pre-collect multi-fixture colliders (such as CapsuleCollider2D or
    // decomposed PolygonCollider2D) that already overlap the starting pose so internal seams between their fixtures
    // cannot produce spurious hits later in the sweep. Skip the BVH walk in O(1) when no multi-fixture collider
    // exists on the queried layers, and prune to multi-fixture layers otherwise.
    SmallBuf<Collider2D*, 8> start_in_excluded;
    const QueryLayers layers = layers_of(f);
    QueryLayers mf_layers{};
    if (!start_in && multi_fixture_start_in_layers(f, layers, mf_layers)) {
        detail::note_start_in_aabb_walk_for_test();
        query_aabb(start_box, mf_layers, [&](b2Fixture* fx) {
            if (!fixture_may_pass(fx, f)) return;
            Collider2D* c = collider_of(fx);
            if (!c || !c->multi_fixture || (skip_mark && c->skip_mark == skip_mark) ||
                contains_collider(start_in_excluded, c) || !filter_collider(c, f))
                return;
            const b2Transform& xt = fx->GetBody()->GetTransform();
            const b2Shape* target = fx->GetShape();
            for (int32 ct = 0; ct < target->GetChildCount(); ct++) {
                for (size_t i = 0; i < count; i++) {
                    const b2Shape* s = shapes[i];
                    const b2Transform& xs = starts[i];
                    for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
                        if (b2TestOverlap(s, cs, target, ct, xs, xt)) {
                            start_in_excluded.push_back(c);
                            return;
                        }
                    }
                }
            }
        });
    }

    query_aabb(swept, layers, [&](b2Fixture* fx) {
        if (!fixture_may_pass(fx, f)) return;
        Collider2D* c = collider_of(fx);
        if (!c || (skip_mark && c->skip_mark == skip_mark) ||
            (!start_in_excluded.empty() && contains_collider(start_in_excluded, c)) || !filter_collider(c, f))
            return;
        const b2Transform& xt = fx->GetBody()->GetTransform();
        const b2Shape* target = fx->GetShape();
        for (int32 ct = 0; ct < target->GetChildCount(); ct++) {
            bool overlapped = false;
            Hit overlap_hit{};
            bool swept_any = false;
            Hit best_sweep{};
            for (size_t i = 0; i < count && !overlapped; i++) {
                const b2Shape* s = shapes[i];
                const b2Transform& xs = starts[i];
                for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
                    if (b2TestOverlap(s, cs, target, ct, xs, xt)) {
                        overlapped = true;
                        if (start_in) {
                            overlap_hit.collider = c;
                            overlap_hit.centroid = from_b2(xs.p);
                            if (!overlap_manifold(target, ct, xt, s, cs, xs, poly_radius_override, overlap_hit.point,
                                                  overlap_hit.normal)) {
                                overlap_hit.point = from_b2(xs.p);
                                overlap_hit.normal = has_sweep ? Vector2{-dir.x, -dir.y} : Vector2{0.0f, 0.0f};
                            }
                            overlap_hit.distance = 0;
                            overlap_hit.fraction = 0;
                        }
                        break;
                    }
                    if (!has_sweep) continue;
                    b2ShapeCastInput in;
                    in.proxyA.Set(target, ct);
                    in.proxyB.Set(s, cs);
                    in.transformA = xt;
                    in.transformB = xs;
                    in.translationB = translation;
                    b2ShapeCastOutput o;
                    if (!b2ShapeCast(&o, &in)) continue;
                    if (!swept_any || o.lambda < best_sweep.fraction) {
                        swept_any = true;
                        best_sweep.collider = c;
                        best_sweep.fraction = o.lambda;
                        best_sweep.distance = o.lambda * dist;
                        best_sweep.point = from_b2(o.point);
                        // Box2D's normal points from the target into the cast shape's path; Unity's is the target's
                        // surface normal, facing the caster.
                        b2Vec2 n = o.normal;
                        if (b2Dot(n, dir) > 0) n = -n;
                        if (n.x == 0.0f) n.x = 0.0f;
                        if (n.y == 0.0f) n.y = 0.0f;
                        best_sweep.normal = from_b2(n);
                        best_sweep.centroid = from_b2(xs.p + best_sweep.distance * dir);
                    }
                }
            }
            if (overlapped) {
                if (start_in && filter_normal(overlap_hit.normal, f)) keep_nearest(out, mark, overlap_hit);
                continue;
            }
            if (swept_any && filter_normal(best_sweep.normal, f)) keep_nearest(out, mark, best_sweep);
        }
    });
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

// Single-walk BVH raycast for all hits (or up to `max_hits` nearest hits when bounded): every fixture containing p1
// has p1 strictly inside its fat AABB (padded by b2_aabbExtension = 0.1) and inside segmentAABB, so
// b2DynamicTree::RayCast visits all start-in candidates in the same tree walk as the ray itself (eliminating the
// redundant point_box QueryAABB walk when dist > 0). When `max_hits != SIZE_MAX`, clips BVH maxFraction once
// `max_hits` distinct colliders have been found (with a tie-preserving margin so depth/instance_id tie breaking stays
// identical to an unclipped walk).
template <class OutVec>
void raycast_hits(Vector2 origin, b2Vec2 d, float dist, const ContactFilter& f, OutVec& out,
                  int start_in_override = -1, size_t max_hits = SIZE_MAX) {
    if (max_hits == 0) return;
    const uint32_t mark = next_mark();
    const b2Vec2 p1 = to_b2(origin);
    const b2Vec2 p2 = p1 + dist * d;
    const bool zero_seg = dist <= 0.0f || (p2 - p1).LengthSquared() <= 0.0f;
    const Vector2 start_in_normal =
        zero_seg ? Vector2{0.0f, 0.0f} : Vector2{d.x == 0.0f ? 0.0f : -d.x, d.y == 0.0f ? 0.0f : -d.y};
    const bool start_in_ok =
        start_in_override >= 0 ? (start_in_override != 0) : settings().queries_start_in_colliders;
    const QueryLayers layers = layers_of(f);

    if (zero_seg) {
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

    // When queriesStartInColliders is false, pre-collect multi-fixture colliders containing p1 so internal seams
    // between their fixtures (e.g. CapsuleCollider2D box/cap seams or decomposed PolygonCollider2D pieces) are ignored.
    // Skip this BVH walk in O(1) when no multi-fixture collider exists on the queried layers, and prune to
    // multi-fixture layers otherwise.
    SmallBuf<Collider2D*, 8> start_in_excluded;
    QueryLayers mf_layers{};
    if (!start_in_ok && multi_fixture_start_in_layers(f, layers, mf_layers)) {
        detail::note_start_in_aabb_walk_for_test();
        query_aabb(point_box(p1), mf_layers, [&](b2Fixture* fx) {
            if (!fixture_may_pass(fx, f)) return;
            Collider2D* c = collider_of(fx);
            if (!c || !c->multi_fixture || contains_collider(start_in_excluded, c) || !filter_collider(c, f)) return;
            if (fixture_test_point(fx, p1)) start_in_excluded.push_back(c);
        });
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
        const SmallBuf<Collider2D*, 8>* start_in_excluded;
        OutVec* out;
        size_t max_hits;
        bool have_kth = false;
        float kth_fraction = 1.0f;
        bool LayersPass(uint32 solid, uint32 sensor) const {
            return ((solid & layers.solid) | (sensor & layers.sensor)) != 0;
        }
        bool StartBox(b2AABB& box) const {
            if (!start_in_ok) return false;
            box = point_box(p1);
            return true;
        }
        float update_kth_clip(float current_max_fraction) {
            const size_t n = out->size();
            if (n == max_hits) {
                float mx = (*out)[0].fraction;
                for (size_t i = 1; i < n; i++)
                    if ((*out)[i].fraction > mx) mx = (*out)[i].fraction;
                kth_fraction = mx;
            } else {
                SmallBuf<float, 32> fracs;
                for (size_t i = 0; i < n; i++) fracs.push_back((*out)[i].fraction);
                std::nth_element(fracs.begin(), fracs.begin() + std::ptrdiff_t(max_hits - 1), fracs.end());
                kth_fraction = fracs[max_hits - 1];
            }
            have_kth = true;
            const float clip = std::min(kth_fraction + std::max(kth_fraction * 1e-4f, 1e-6f), 1.0f);
            return clip < current_max_fraction ? clip : -1.0f;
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
                    if (max_hits != SIZE_MAX && out->size() >= max_hits && (!have_kth || 0.0f < kth_fraction))
                        return update_kth_clip(input.maxFraction);
                }
                return -1.0f;
            }
            b2RayCastOutput o;
            if (!fx->RayCast(&o, input, proxy->childIndex)) return -1.0f;
            if (have_kth && o.fraction > kth_fraction) return -1.0f;
            Collider2D* c = collider_of(fx);
            if (!c || (!start_in_excluded->empty() && contains_collider(*start_in_excluded, c)) ||
                !filter_collider(c, *f) || !filter_normal(from_b2(o.normal), *f))
                return -1.0f;
            const b2Vec2 point = (1.0f - o.fraction) * input.p1 + o.fraction * input.p2;
            Hit h;
            h.collider = c;
            h.centroid = h.point = from_b2(point);
            h.normal = from_b2(o.normal);
            h.fraction = o.fraction;
            h.distance = o.fraction * dist;
            keep_nearest(*out, mark, h);
            if (max_hits != SIZE_MAX && out->size() >= max_hits && (!have_kth || h.fraction < kth_fraction))
                return update_kth_clip(input.maxFraction);
            // Returning -1 keeps maxFraction unchanged without making b2DynamicTree recompute segmentAABB.
            return -1.0f;
        }
    } walk{&detail::world()->GetContactManager().m_broadPhase, &f, layers, origin, p1, start_in_normal, dist, mark,
           start_in_ok, &start_in_excluded, &out, max_hits};

    b2RayCastInput input;
    input.maxFraction = 1.0f;
    input.p1 = p1;
    input.p2 = p2;
    walk.bp->RayCast(&walk, input);
}

// Single-walk BVH raycast for the nearest hit only: tracks `best` directly on stack (no vector or query_mark), and
// clips maxFraction with a small tie-preserving margin so identical-fraction ties still resolve by instance_id.
bool raycast_first_dir(Vector2 origin, b2Vec2 d, float dist, float orig_distance, const ContactFilter& f, Hit& hit,
                       int start_in_override = -1) {
    const b2Vec2 p1 = to_b2(origin);
    const b2Vec2 p2 = p1 + dist * d;
    const bool zero_seg = dist <= 0.0f || (p2 - p1).LengthSquared() <= 0.0f;
    const Vector2 start_in_normal =
        zero_seg ? Vector2{0.0f, 0.0f} : Vector2{d.x == 0.0f ? 0.0f : -d.x, d.y == 0.0f ? 0.0f : -d.y};
    const bool start_in_ok =
        start_in_override >= 0 ? (start_in_override != 0) : settings().queries_start_in_colliders;
    const QueryLayers layers = layers_of(f);
    bool found = false;
    Hit best{};

    if (zero_seg) {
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

    SmallBuf<Collider2D*, 8> start_in_excluded;
    QueryLayers mf_layers{};
    if (!start_in_ok && multi_fixture_start_in_layers(f, layers, mf_layers)) {
        detail::note_start_in_aabb_walk_for_test();
        query_aabb(point_box(p1), mf_layers, [&](b2Fixture* fx) {
            if (!fixture_may_pass(fx, f)) return;
            Collider2D* c = collider_of(fx);
            if (!c || !c->multi_fixture || contains_collider(start_in_excluded, c) || !filter_collider(c, f)) return;
            if (fixture_test_point(fx, p1)) start_in_excluded.push_back(c);
        });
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
        const SmallBuf<Collider2D*, 8>* start_in_excluded;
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
            if (!c || (!start_in_excluded->empty() && contains_collider(*start_in_excluded, c)) ||
                !filter_collider(c, *f) || !filter_normal(from_b2(o.normal), *f))
                return -1.0f;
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
           start_in_ok, &start_in_excluded, &found, &best};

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

// Validates direction and distance for shape and collider casts (Unity semantics):
// - Non-finite direction, NaN distance, and -Infinity distance produce no hits.
// - Zero or tiny direction (< b2_epsilon) yields a zero-displacement cast (still hitting overlapping colliders when
//   queriesStartInColliders is true).
// - Finite negative distance flips direction and uses |distance|.
bool prepare_cast_motion(Vector2 dir, float distance, b2Vec2& out_d, float& out_dist, float& out_abs_distance) {
    if (!std::isfinite(dir.x) || !std::isfinite(dir.y)) return false;
    if (std::isnan(distance) || (std::isinf(distance) && distance < 0.0f)) return false;
    const float len = detmath::hypot(dir.x, dir.y);
    if (len < b2_epsilon) {
        out_d = {0.0f, 0.0f};
        out_dist = 0.0f;
        out_abs_distance = 0.0f;
        return true;
    }
    b2Vec2 d{dir.x / len, dir.y / len};
    float abs_d = distance;
    if (distance < 0.0f) {
        d = -d;
        abs_d = -distance;
    }
    out_d = d;
    out_abs_distance = abs_d;
    out_dist = std::isfinite(abs_d) ? std::min(abs_d, kFar) : kFar;
    return true;
}

// Validates origin and prepares direction and distance for Raycast:
// - Non-finite origin is rejected (prevents NaN point-test UB).
// - Zero, tiny, or non-finite direction, or zero/NaN/-Inf distance, degenerates to a zero-length ray at `origin`
//   (matching Unity's NormalizeSafe + start-in-collider check).
// - Finite negative distance casts in the opposite direction with positive distance/fraction.
bool prepare_ray_motion(Vector2 origin, Vector2 dir, float distance, b2Vec2& out_d, float& out_dist,
                        float& out_abs_distance) {
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y)) return false;
    if (!std::isfinite(dir.x) || !std::isfinite(dir.y) || std::isnan(distance) ||
        (std::isinf(distance) && distance < 0.0f) || distance == 0.0f) {
        out_d = {0.0f, 0.0f};
        out_dist = 0.0f;
        out_abs_distance = 0.0f;
        return true;
    }
    const float len = detmath::hypot(dir.x, dir.y);
    if (len < b2_epsilon) {
        out_d = {0.0f, 0.0f};
        out_dist = 0.0f;
        out_abs_distance = 0.0f;
        return true;
    }
    b2Vec2 d{dir.x / len, dir.y / len};
    float abs_d = distance;
    if (distance < 0.0f) {
        d = -d;
        abs_d = -distance;
    }
    out_d = d;
    out_abs_distance = abs_d;
    out_dist = std::isfinite(abs_d) ? std::min(abs_d, kFar) : kFar;
    return true;
}

template <class OutVec>
void raycast_impl(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, OutVec& out,
                  int start_in_override = -1) {
    out.clear();
    prepare_query();
    b2Vec2 d;
    float dist = 0.0f, abs_distance = 0.0f;
    if (!detail::world() || !prepare_ray_motion(origin, dir, distance, d, dist, abs_distance)) return;
    raycast_hits(origin, d, dist, f, out, start_in_override);
    sort_hits(out);
    rescale_fractions(out, abs_distance);
}

template <class OutVec>
void shape_cast_impl(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                     float distance, const ContactFilter& f, OutVec& out, int start_in_override = -1) {
    out.clear();
    prepare_query();
    if (!detail::world()) return;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(size.x) || !std::isfinite(size.y) ||
        !std::isfinite(angle))
        return;
    b2Vec2 d;
    float dist = 0.0f, abs_distance = 0.0f;
    if (!prepare_cast_motion(dir, distance, d, dist, abs_distance)) return;
    QueryShapes shapes;
    query_shapes(kind, size, capsule_direction, shapes);
    const b2Transform xf = make_xf(origin, angle * kDeg);
    const b2Transform starts[3] = {xf, xf, xf};
    // BoxCast's query polygon carries m_radius=0 for sweep/overlap parity, while Unity's overlap manifold uses the
    // standard polygon radius (matching BoxCollider2D).
    const float radius_override = kind == 1 ? b2_polygonRadius : -1.0f;
    cast_shapes(shapes.list, starts, size_t(shapes.count), d, dist, f, 0, radius_override, out, start_in_override);
    sort_hits(out);
    for (Hit& h : out) h.centroid = {origin.x + d.x * h.distance, origin.y + d.y * h.distance};
    rescale_fractions(out, abs_distance);
}

template <class OutVec>
void collider_cast_impl(Collider2D* const* casters, size_t caster_count, Vector2 dir, float distance,
                        const ContactFilter& f, bool ignore_siblings, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !casters || caster_count == 0) return;
    b2Vec2 d;
    float dist = 0.0f, abs_distance = 0.0f;
    if (!prepare_cast_motion(dir, distance, d, dist, abs_distance)) return;
    const uint32_t skip = next_skip_mark();
    for (size_t i = 0; i < caster_count; i++) {
        Collider2D* c = casters[i];
        if (!detail::in_world(c)) continue;
        c->skip_mark = skip;
        if (ignore_siblings && !c->own_body)
            for (Collider2D* o : detail::colliders())
                if (o->host == c->host) o->skip_mark = skip;
    }
    for (size_t i = 0; i < caster_count; i++) {
        Collider2D* c = casters[i];
        if (!detail::in_world(c) || c->fixtures.empty()) continue;
        SmallBuf<const b2Shape*, 32> shapes;
        SmallBuf<b2Transform, 32> starts;
        b2PolygonShape capsule_box;
        bool has_capsule_box = false;
        if (c->class_id == ClassID::CapsuleCollider2D) {
            // Put the capsule's center box ahead of its end-cap circles with m_radius = 0 (matching CapsuleCast in
            // query_shapes) so AABB, b2TestOverlap, overlap_manifold, and b2ShapeCast all use the exact capsule width
            // (2*r) consistently.
            for (b2Fixture* fx : c->fixtures) {
                if (fx->GetShape()->GetType() == b2Shape::e_polygon) {
                    if (!has_capsule_box) {
                        capsule_box = *static_cast<const b2PolygonShape*>(fx->GetShape());
                        capsule_box.m_radius = 0.0f;
                        has_capsule_box = true;
                        shapes.push_back(&capsule_box);
                    } else {
                        shapes.push_back(fx->GetShape());
                    }
                    starts.push_back(c->host->GetTransform());
                }
            }
            for (b2Fixture* fx : c->fixtures) {
                if (fx->GetShape()->GetType() != b2Shape::e_polygon) {
                    shapes.push_back(fx->GetShape());
                    starts.push_back(c->host->GetTransform());
                }
            }
        } else {
            for (b2Fixture* fx : c->fixtures) {
                shapes.push_back(fx->GetShape());
                starts.push_back(c->host->GetTransform());
            }
        }
        cast_shapes(shapes.data(), starts.data(), shapes.size(), d, dist, f, skip, -1.0f, out);
    }
    sort_hits(out);
    rescale_fractions(out, abs_distance);
}

template <class OutVec>
void ray_intersection_impl(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask, OutVec& out) {
    out.clear();
    prepare_query();
    if (!detail::world()) return;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
        !std::isfinite(dir.x) || !std::isfinite(dir.y) || !std::isfinite(dir.z))
        return;
    if (!(distance > 0.0f)) return;
    const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (!(len >= b2_epsilon)) return;
    const Vector3 d{dir.x / len, dir.y / len, dir.z / len};
    // A ray parallel to the XY plane never intersects a collider's Z plane (verified in conformance probe physics2d-core).
    if (std::fabs(d.z) <= 1e-6f) return;
    const bool hit_triggers = settings().queries_hit_triggers;
    const float dist = query_distance(distance);
    const Vector3 end{origin.x + d.x * dist, origin.y + d.y * dist, origin.z + d.z * dist};
    b2AABB box;
    box.lowerBound = {std::min(origin.x, end.x) - b2_linearSlop, std::min(origin.y, end.y) - b2_linearSlop};
    box.upperBound = {std::max(origin.x, end.x) + b2_linearSlop, std::max(origin.y, end.y) + b2_linearSlop};
    const uint32_t mark = next_mark();
    query_aabb(box, layers_of(uint32_t(layer_mask), hit_triggers), [&](b2Fixture* fx) {
        if (!hit_triggers && fx->IsSensor()) return;
        if (!((uint32_t(layer_mask) >> detail::fixture_layer(fx)) & 1u)) return;
        Collider2D* c = collider_of(fx);
        if (!c || !detail::in_world(c) || (!hit_triggers && c->is_trigger) ||
            !((uint32_t(layer_mask) >> (detail::layer_of(c) & 31)) & 1u))
            return;
        // Where the ray crosses the collider's plane (its Transform's z).
        const float z = detail::depth_of(c);
        const float t = (z - origin.z) / d.z;
        if (t < 0 || t > dist) return;
        const b2Vec2 p{origin.x + d.x * t, origin.y + d.y * t};
        if (!fx->TestPoint(p)) return;
        Hit h;
        h.collider = c;
        h.centroid = h.point = from_b2(p);
        h.normal = {-d.x, -d.y};
        h.distance = t;
        h.fraction = std::isfinite(distance) ? (distance > 0.0f ? t / distance : 0.0f) : t;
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

void raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, std::vector<Hit>& out,
             int start_in_colliders_override) {
    raycast_impl(origin, dir, distance, f, out, start_in_colliders_override);
}

void raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, SmallBuf<Hit, 32>& out,
             int start_in_colliders_override) {
    raycast_impl(origin, dir, distance, f, out, start_in_colliders_override);
}

void raycast_limited(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, size_t max_hits,
                     SmallBuf<Hit, 32>& out, int start_in_colliders_override) {
    out.clear();
    if (max_hits == 0) {
        prepare_query();
        return;
    }
    if (max_hits == 1) {
        Hit h;
        if (raycast_first(origin, dir, distance, f, h, start_in_colliders_override)) out.push_back(h);
        return;
    }
    prepare_query();
    b2Vec2 d;
    float dist = 0.0f, abs_distance = 0.0f;
    if (!detail::world() || !prepare_ray_motion(origin, dir, distance, d, dist, abs_distance)) return;
    raycast_hits(origin, d, dist, f, out, start_in_colliders_override, max_hits);
    sort_hits(out);
    out.truncate(max_hits);
    rescale_fractions(out, abs_distance);
}

std::vector<Hit> raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f,
                         int start_in_colliders_override) {
    std::vector<Hit> out;
    raycast_impl(origin, dir, distance, f, out, start_in_colliders_override);
    return out;
}

bool raycast_first(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f, Hit& hit,
                   int start_in_colliders_override) {
    prepare_query();
    b2Vec2 d;
    float dist = 0.0f, abs_distance = 0.0f;
    if (!detail::world() || !prepare_ray_motion(origin, dir, distance, d, dist, abs_distance)) return false;
    return raycast_first_dir(origin, d, dist, abs_distance, f, hit, start_in_colliders_override);
}

void linecast(Vector2 a, Vector2 b, const ContactFilter& f, SmallBuf<Hit, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !std::isfinite(a.x) || !std::isfinite(a.y)) return;
    const Vector2 delta{b.x - a.x, b.y - a.y};
    const float len = detmath::hypot(delta.x, delta.y);
    if (!std::isfinite(delta.x) || !std::isfinite(delta.y) || len < b2_epsilon) {
        raycast_hits(a, {0.0f, 0.0f}, 0.0f, f, out);
        sort_hits(out);
        return;
    }
    const b2Vec2 d{delta.x / len, delta.y / len};
    raycast_hits(a, d, query_distance(len), f, out);
    sort_hits(out);
    rescale_fractions(out, len);
}

void linecast_limited(Vector2 a, Vector2 b, const ContactFilter& f, size_t max_hits, SmallBuf<Hit, 32>& out) {
    out.clear();
    if (max_hits == 0) {
        prepare_query();
        return;
    }
    if (max_hits == 1) {
        Hit h;
        if (linecast_first(a, b, f, h)) out.push_back(h);
        return;
    }
    prepare_query();
    if (!detail::world() || !std::isfinite(a.x) || !std::isfinite(a.y)) return;
    const Vector2 delta{b.x - a.x, b.y - a.y};
    const float len = detmath::hypot(delta.x, delta.y);
    if (!std::isfinite(delta.x) || !std::isfinite(delta.y) || len < b2_epsilon) {
        raycast_hits(a, {0.0f, 0.0f}, 0.0f, f, out, -1, max_hits);
        sort_hits(out);
        out.truncate(max_hits);
        return;
    }
    const b2Vec2 d{delta.x / len, delta.y / len};
    raycast_hits(a, d, query_distance(len), f, out, -1, max_hits);
    sort_hits(out);
    out.truncate(max_hits);
    rescale_fractions(out, len);
}

bool linecast_first(Vector2 a, Vector2 b, const ContactFilter& f, Hit& hit) {
    prepare_query();
    if (!detail::world() || !std::isfinite(a.x) || !std::isfinite(a.y)) return false;
    const Vector2 delta{b.x - a.x, b.y - a.y};
    const float len = detmath::hypot(delta.x, delta.y);
    if (!std::isfinite(delta.x) || !std::isfinite(delta.y) || len < b2_epsilon) {
        return raycast_first_dir(a, {0.0f, 0.0f}, 0.0f, 0.0f, f, hit);
    }
    const b2Vec2 d{delta.x / len, delta.y / len};
    return raycast_first_dir(a, d, query_distance(len), len, f, hit);
}

void shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                float distance, const ContactFilter& f, std::vector<Hit>& out, int start_in_colliders_override) {
    shape_cast_impl(kind, origin, size, angle, capsule_direction, dir, distance, f, out, start_in_colliders_override);
}

void shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                float distance, const ContactFilter& f, SmallBuf<Hit, 32>& out, int start_in_colliders_override) {
    shape_cast_impl(kind, origin, size, angle, capsule_direction, dir, distance, f, out, start_in_colliders_override);
}

std::vector<Hit> shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                            float distance, const ContactFilter& f, int start_in_colliders_override) {
    std::vector<Hit> out;
    shape_cast_impl(kind, origin, size, angle, capsule_direction, dir, distance, f, out, start_in_colliders_override);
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

namespace {

inline Vector2 clean_normal(b2Vec2 n) {
    return {n.x == 0.0f ? 0.0f : n.x, n.y == 0.0f ? 0.0f : n.y};
}

// Resolves a Box2D contact edge into (self_col, other_col, self_is_a) for a single collider, a collider pair,
// or a Rigidbody2D. Returns false if the contact does not belong to the queried target.
bool match_contact_edge(const b2Contact* ct, const Collider2D* only_self, const Collider2D* only_other,
                        const Rigidbody2D* only_rb, Collider2D*& self_col, Collider2D*& other_col, bool& self_is_a) {
    if (!ct || !ct->IsTouching()) return false;
    const b2Fixture* fa = ct->GetFixtureA();
    const b2Fixture* fb = ct->GetFixtureB();
    Collider2D* ca = collider_of(fa);
    Collider2D* cb = collider_of(fb);
    if (!ca || !cb || ca == cb) return false;

    if (only_self) {
        if (only_other) {
            if (ca == only_self && cb == only_other) {
                self_is_a = true;
                self_col = ca;
                other_col = cb;
            } else if (cb == only_self && ca == only_other) {
                self_is_a = false;
                self_col = cb;
                other_col = ca;
            } else {
                return false;
            }
        } else {
            if (ca == only_self) {
                self_is_a = true;
                self_col = ca;
                other_col = cb;
            } else if (cb == only_self) {
                self_is_a = false;
                self_col = cb;
                other_col = ca;
            } else {
                return false;
            }
        }
        return true;
    }

    if (only_rb) {
        const bool a_mine = (fa->GetBody() == only_rb->body);
        const bool b_mine = (fb->GetBody() == only_rb->body);
        if (a_mine == b_mine) return false;
        self_is_a = a_mine;
        self_col = self_is_a ? ca : cb;
        other_col = self_is_a ? cb : ca;
        return detail::in_world(self_col) && self_col->attached_id == only_rb->instance_id;
    }
    return false;
}

void collect_contact_points(const b2Body* host_body, const Collider2D* only_self, const Collider2D* only_other,
                            const Rigidbody2D* only_rb, const ContactFilter& f, SmallBuf<ContactResult, 32>& out) {
    if (!host_body) return;
    for (const b2ContactEdge* edge = host_body->GetContactList(); edge; edge = edge->next) {
        const b2Contact* ct = edge->contact;
        Collider2D* self_col = nullptr;
        Collider2D* other_col = nullptr;
        bool self_is_a = false;
        if (!match_contact_edge(ct, only_self, only_other, only_rb, self_col, other_col, self_is_a)) continue;
        // Triggers never generate physical contact points (even when ContactFilter2D.useTriggers is true).
        if (self_col->is_trigger || other_col->is_trigger) continue;
        if (!filter_collider(other_col, f)) continue;

        const b2Manifold* m = ct->GetManifold();
        if (!m || m->pointCount <= 0) continue;
        b2WorldManifold wm{};
        ct->GetWorldManifold(&wm);
        // Box2D's normal points from fixture A to fixture B; Unity's points from other toward self.
        const Vector2 normal = clean_normal(self_is_a ? -wm.normal : wm.normal);
        if (!filter_normal(normal, f)) continue;

        const b2Body* self_body = self_is_a ? ct->GetFixtureA()->GetBody() : ct->GetFixtureB()->GetBody();
        const b2Body* other_body = self_is_a ? ct->GetFixtureB()->GetBody() : ct->GetFixtureA()->GetBody();
        const float friction = ct->GetFriction();
        const float bounciness = ct->GetRestitution();
        const int32_t enabled = ct->IsEnabled() ? 1 : 0;

        for (int32 i = 0; i < m->pointCount; i++) {
            const b2Vec2 pt = wm.points[i];
            const b2Vec2 v_other = other_body->GetLinearVelocityFromWorldPoint(pt);
            const b2Vec2 v_self = self_body->GetLinearVelocityFromWorldPoint(pt);
            ContactResult cp;
            cp.point = {pt.x, pt.y};
            cp.normal = normal;
            cp.relative_velocity = {v_other.x - v_self.x, v_other.y - v_self.y};
            cp.friction = friction;
            cp.bounciness = bounciness;
            cp.separation = wm.separations[i];
            cp.normal_impulse = m->points[i].normalImpulse;
            cp.tangent_impulse = m->points[i].tangentImpulse;
            cp.collider = other_col->instance_id;
            cp.other_collider = self_col->instance_id;
            cp.rigidbody = other_col->attached_id;
            cp.other_rigidbody = self_col->attached_id;
            cp.enabled = enabled;
            out.push_back(cp);
        }
    }
}

void collect_solid_contact_colliders(const b2Body* host_body, const Collider2D* only_self, const Rigidbody2D* only_rb,
                                     const ContactFilter& f, uint32_t mark, SmallBuf<Collider2D*, 32>& out) {
    if (!host_body) return;
    for (const b2ContactEdge* edge = host_body->GetContactList(); edge; edge = edge->next) {
        const b2Contact* ct = edge->contact;
        Collider2D* self_col = nullptr;
        Collider2D* other_col = nullptr;
        bool self_is_a = false;
        if (!match_contact_edge(ct, only_self, nullptr, only_rb, self_col, other_col, self_is_a)) continue;
        if (other_col->query_mark == mark || !filter_collider(other_col, f)) continue;
        if (f.use_normal_angle) {
            const b2Manifold* m = ct->GetManifold();
            if (!m || m->pointCount <= 0) continue;
            b2WorldManifold wm{};
            ct->GetWorldManifold(&wm);
            const Vector2 normal = clean_normal(self_is_a ? -wm.normal : wm.normal);
            if (!filter_normal(normal, f)) continue;
        }
        add_once(out, mark, other_col);
    }
}

}  // namespace

void collider_contacts(const Collider2D* c, const ContactFilter& f, SmallBuf<ContactResult, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !detail::in_world(c) || !c->host || c->is_trigger) return;
    collect_contact_points(c->host, c, nullptr, nullptr, f, out);
}

void collider_pair_contacts(const Collider2D* a, const Collider2D* b, const ContactFilter& f,
                            SmallBuf<ContactResult, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !detail::in_world(a) || !detail::in_world(b) || a == b || !a->host || !b->host ||
        a->is_trigger || b->is_trigger)
        return;
    collect_contact_points(a->host, a, b, nullptr, f, out);
}

void rigidbody_contacts(const Rigidbody2D* rb, const ContactFilter& f, SmallBuf<ContactResult, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !rb || rb->destroyed || rb->destroying || !rb->body || !rb->simulated) return;
    collect_contact_points(rb->body, nullptr, nullptr, rb, f, out);
}

void collider_contact_colliders(const Collider2D* c, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !detail::in_world(c) || !c->host) return;
    const uint32_t mark = next_mark();
    if (!c->is_trigger) collect_solid_contact_colliders(c->host, c, nullptr, f, mark, out);
    // Trigger pairs have no contact normal; include them when normal-angle filtering is off and either side is a
    // trigger (filter_collider still enforces ContactFilter2D.useTriggers on the contacted collider).
    if (!f.use_normal_angle && (c->is_trigger || f.use_triggers)) {
        SmallBuf<Collider2D*, 32> trig_others;
        detail::touching_trigger_colliders(c, trig_others);
        for (Collider2D* other : trig_others) {
            if (!other || other->query_mark == mark || !filter_collider(other, f)) continue;
            add_once(out, mark, other);
        }
    }
}

void rigidbody_contact_colliders(const Rigidbody2D* rb, const ContactFilter& f, SmallBuf<Collider2D*, 32>& out) {
    out.clear();
    prepare_query();
    if (!detail::world() || !rb || rb->destroyed || rb->destroying || !rb->body || !rb->simulated) return;
    const uint32_t mark = next_mark();
    collect_solid_contact_colliders(rb->body, nullptr, rb, f, mark, out);
    if (!f.use_normal_angle) {
        const uint32_t skip = next_skip_mark();
        SmallBuf<Collider2D*, 32> trig_others;
        for (const b2Fixture* fx = rb->body->GetFixtureList(); fx; fx = fx->GetNext()) {
            Collider2D* mine = collider_of(fx);
            if (!mine || mine->skip_mark == skip || !detail::in_world(mine) || mine->attached_id != rb->instance_id)
                continue;
            mine->skip_mark = skip;
            if (!mine->is_trigger && !f.use_triggers) continue;
            trig_others.clear();
            detail::touching_trigger_colliders(mine, trig_others);
            for (Collider2D* other : trig_others) {
                if (!other || other->host == rb->body || other->query_mark == mark || !filter_collider(other, f))
                    continue;
                add_once(out, mark, other);
            }
        }
    }
}

}  // namespace radical::physics2d

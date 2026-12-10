// Physics2D queries over the Box2D world: raycasts, shape casts, overlaps, closest points and distances.
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "box2d/b2_distance.h"
#include "box2d/box2d.h"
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

// The query shapes of Physics2D's casts and overlaps, in the local space of a transform at (origin, angle).
void query_shapes(int kind, Vector2 size, int capsule_direction, std::vector<std::unique_ptr<b2Shape>>& out) {
    if (kind == 0) {
        auto c = std::make_unique<b2CircleShape>();
        c->m_radius = std::max(0.0f, size.x);
        out.push_back(std::move(c));
    } else if (kind == 1) {
        auto p = std::make_unique<b2PolygonShape>();
        p->SetAsBox(std::max(std::fabs(size.x) * 0.5f, b2_linearSlop), std::max(std::fabs(size.y) * 0.5f, b2_linearSlop));
        p->m_radius = 0;
        out.push_back(std::move(p));
    } else {
        const bool vertical = capsule_direction == 0;
        const float w = std::fabs(size.x), h = std::fabs(size.y);
        const float r = (vertical ? w : h) * 0.5f;
        const float half = std::max(0.0f, (vertical ? h : w) * 0.5f - r);
        const b2Vec2 axis = vertical ? b2Vec2(0, 1) : b2Vec2(1, 0);
        auto circle = [&](b2Vec2 c) {
            auto s = std::make_unique<b2CircleShape>();
            s->m_p = c;
            s->m_radius = r;
            out.push_back(std::move(s));
        };
        if (half <= b2_linearSlop) {
            circle({0, 0});
            return;
        }
        circle(half * axis);
        circle(-half * axis);
        auto p = std::make_unique<b2PolygonShape>();
        p->SetAsBox(vertical ? r : half, vertical ? half : r);
        p->m_radius = 0;
        out.push_back(std::move(p));
    }
}

b2Transform make_xf(Vector2 p, float angle_rad) {
    b2Transform xf;
    xf.Set(to_b2(p), angle_rad);
    return xf;
}

template <class Fn>
void query_aabb(const b2AABB& box, Fn&& fn) {
    struct Cb final : b2QueryCallback {
        Fn* fn;
        bool ReportFixture(b2Fixture* f) override {
            (*fn)(f);
            return true;
        }
    } cb;
    cb.fn = &fn;
    detail::world()->QueryAABB(&cb, box);
}

b2AABB point_box(b2Vec2 p) {
    b2AABB box;
    box.lowerBound = p - b2Vec2(b2_linearSlop, b2_linearSlop);
    box.upperBound = p + b2Vec2(b2_linearSlop, b2_linearSlop);
    return box;
}

bool fixture_test_point(b2Fixture* f, b2Vec2 p) { return f->TestPoint(p); }

bool overlaps(const b2Shape* a, const b2Transform& xa, b2Fixture* f) {
    for (int32 ca = 0; ca < a->GetChildCount(); ca++)
        for (int32 cb = 0; cb < f->GetShape()->GetChildCount(); cb++)
            if (b2TestOverlap(a, ca, f->GetShape(), cb, xa, f->GetBody()->GetTransform())) return true;
    return false;
}

// Overlap results in Unity's order: increasing Transform z (the single-result queries return the first), then by
// instance id.
std::vector<Collider2D*> by_depth(std::vector<Collider2D*> v) {
    std::vector<std::pair<float, Collider2D*>> keyed;
    keyed.reserve(v.size());
    for (Collider2D* c : v) keyed.push_back({detail::depth_of(c), c});
    std::sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second->instance_id < b.second->instance_id;
    });
    for (size_t i = 0; i < v.size(); i++) v[i] = keyed[i].second;
    return v;
}

std::vector<Hit> sorted(std::unordered_map<Collider2D*, Hit>& best) {
    std::vector<Hit> out;
    out.reserve(best.size());
    for (auto& kv : best) out.push_back(kv.second);
    std::sort(out.begin(), out.end(), [](const Hit& a, const Hit& b) {
        if (a.fraction != b.fraction) return a.fraction < b.fraction;
        return a.collider->instance_id < b.collider->instance_id;
    });
    return out;
}

void keep_nearest(std::unordered_map<Collider2D*, Hit>& best, const Hit& h) {
    auto it = best.find(h.collider);
    if (it == best.end() || h.fraction < it->second.fraction) best[h.collider] = h;
}

// Casts `shapes` (at `start`) along `dir` for `dist`, keeping each collider's nearest hit.
void cast_shapes(const std::vector<const b2Shape*>& shapes, const std::vector<b2Transform>& starts, b2Vec2 dir,
                 float dist, const ContactFilter& f, const std::unordered_set<const Collider2D*>& skip,
                 std::unordered_map<Collider2D*, Hit>& best) {
    const b2Vec2 translation = dist * dir;
    const bool start_in = settings().queries_start_in_colliders;
    for (size_t i = 0; i < shapes.size(); i++) {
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
            query_aabb(swept, [&](b2Fixture* fx) {
                Collider2D* c = collider_of(fx);
                if (!c || skip.count(c) || !filter_collider(c, f)) return;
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
                        if (filter_normal(h.normal, f)) keep_nearest(best, h);
                        return;
                    }
                    b2ShapeCastInput in;
                    in.proxyA.Set(fx->GetShape(), ct);
                    in.proxyB.Set(s, cs);
                    in.transformA = xt;
                    in.transformB = xs;
                    in.translationB = translation;
                    b2ShapeCastOutput out;
                    if (!b2ShapeCast(&out, &in)) continue;
                    Hit h;
                    h.collider = c;
                    h.fraction = out.lambda;
                    h.distance = out.lambda * dist;
                    h.point = from_b2(out.point);
                    // Box2D's normal points from the target into the cast shape's path; Unity's is the target's
                    // surface normal, facing the caster.
                    b2Vec2 n = out.normal;
                    if (b2Dot(n, dir) > 0) n = -n;
                    h.normal = from_b2(n);
                    h.centroid = from_b2(xs.p + h.distance * dir);
                    if (filter_normal(h.normal, f)) keep_nearest(best, h);
                }
            });
        }
    }
}

}  // namespace

bool filter_collider(const Collider2D* c, const ContactFilter& f) {
    if (!detail::in_world(c)) return false;
    if (c->destroyed || !c->enabled) return false;
    if (!f.use_triggers && c->is_trigger) return false;
    if (f.use_layer_mask && !((uint32_t(f.layer_mask) >> (detail::layer_of(c) & 31)) & 1u)) return false;
    if (f.use_depth) {
        const float lo = std::min(f.min_depth, f.max_depth), hi = std::max(f.min_depth, f.max_depth);
        const float z = detail::depth_of(c);
        const bool outside = z < lo || z > hi;
        if (f.use_outside_depth ? !outside : outside) return false;
    }
    return true;
}

bool filter_normal(Vector2 n, const ContactFilter& f) {
    if (!f.use_normal_angle) return true;
    float ang = std::atan2(n.y, n.x) / kDeg;
    if (ang < 0) ang += 360.0f;
    const bool inside = ang >= f.min_normal_angle && ang <= f.max_normal_angle;
    return f.use_outside_normal_angle ? !inside : inside;
}

std::vector<Hit> raycast(Vector2 origin, Vector2 dir, float distance, const ContactFilter& f) {
    prepare_query();
    if (!detail::world()) return {};
    const float len = std::hypot(dir.x, dir.y);
    if (!(len > 0) || !std::isfinite(origin.x) || !std::isfinite(origin.y)) return {};
    const b2Vec2 d{dir.x / len, dir.y / len};
    const float dist = query_distance(distance);
    const b2Vec2 p1 = to_b2(origin);
    std::unordered_map<Collider2D*, Hit> best;
    if (settings().queries_start_in_colliders) {
        query_aabb(point_box(p1), [&](b2Fixture* fx) {
            Collider2D* c = collider_of(fx);
            if (!c || !filter_collider(c, f) || !fixture_test_point(fx, p1)) return;
            Hit h;
            h.collider = c;
            h.centroid = h.point = origin;
            h.normal = {-d.x, -d.y};
            if (filter_normal(h.normal, f)) keep_nearest(best, h);
        });
    }
    if (dist > 0) {
        struct Cb final : b2RayCastCallback {
            const ContactFilter* f;
            float dist;
            std::unordered_map<Collider2D*, Hit>* best;
            float ReportFixture(b2Fixture* fx, const b2Vec2& point, const b2Vec2& normal, float fraction) override {
                Collider2D* c = collider_of(fx);
                if (!c || !filter_collider(c, *f) || !filter_normal(from_b2(normal), *f)) return -1;
                Hit h;
                h.collider = c;
                h.centroid = h.point = from_b2(point);
                h.normal = from_b2(normal);
                h.fraction = fraction;
                h.distance = fraction * dist;
                keep_nearest(*best, h);
                return 1;
            }
        } cb;
        cb.f = &f;
        cb.dist = dist;
        cb.best = &best;
        detail::world()->RayCast(&cb, p1, p1 + dist * d);
    }
    std::vector<Hit> out = sorted(best);
    if (std::isfinite(distance) && distance > 0)
        for (Hit& h : out) h.fraction = h.distance / distance;
    return out;
}

std::vector<Hit> shape_cast(int kind, Vector2 origin, Vector2 size, float angle, int capsule_direction, Vector2 dir,
                            float distance, const ContactFilter& f) {
    prepare_query();
    if (!detail::world()) return {};
    const float len = std::hypot(dir.x, dir.y);
    if (!(len > 0)) return {};
    const b2Vec2 d{dir.x / len, dir.y / len};
    const float dist = query_distance(distance);
    std::vector<std::unique_ptr<b2Shape>> owned;
    query_shapes(kind, size, capsule_direction, owned);
    std::vector<const b2Shape*> shapes;
    std::vector<b2Transform> starts;
    for (const auto& s : owned) {
        shapes.push_back(s.get());
        starts.push_back(make_xf(origin, angle * kDeg));
    }
    std::unordered_map<Collider2D*, Hit> best;
    cast_shapes(shapes, starts, d, dist, f, {}, best);
    std::vector<Hit> out = sorted(best);
    for (Hit& h : out) h.centroid = {origin.x + d.x * h.distance, origin.y + d.y * h.distance};
    if (std::isfinite(distance) && distance > 0)
        for (Hit& h : out) h.fraction = h.distance / distance;
    return out;
}

std::vector<Hit> collider_cast(const std::vector<Collider2D*>& casters, Vector2 dir, float distance,
                               const ContactFilter& f, bool ignore_siblings) {
    prepare_query();
    if (!detail::world()) return {};
    const float len = std::hypot(dir.x, dir.y);
    if (!(len > 0)) return {};
    const b2Vec2 d{dir.x / len, dir.y / len};
    const float dist = query_distance(distance);
    std::unordered_set<const Collider2D*> skip;
    std::vector<const b2Shape*> shapes;
    std::vector<b2Transform> starts;
    for (Collider2D* c : casters) {
        if (!detail::in_world(c)) continue;
        skip.insert(c);
        for (b2Fixture* fx : c->fixtures) {
            shapes.push_back(fx->GetShape());
            starts.push_back(c->host->GetTransform());
        }
        if (ignore_siblings && !c->own_body)
            for (Collider2D* o : detail::colliders())
                if (o->host == c->host) skip.insert(o);
    }
    std::unordered_map<Collider2D*, Hit> best;
    cast_shapes(shapes, starts, d, dist, f, skip, best);
    std::vector<Hit> out = sorted(best);
    if (std::isfinite(distance) && distance > 0)
        for (Hit& h : out) h.fraction = h.distance / distance;
    return out;
}

std::vector<Hit> ray_intersection(Vector3 origin, Vector3 dir, float distance, int32_t layer_mask) {
    prepare_query();
    if (!detail::world()) return {};
    const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (!(len > 0)) return {};
    const Vector3 d{dir.x / len, dir.y / len, dir.z / len};
    const float dist = query_distance(distance);
    const Vector3 end{origin.x + d.x * dist, origin.y + d.y * dist, origin.z + d.z * dist};
    b2AABB box;
    box.lowerBound = {std::min(origin.x, end.x) - b2_linearSlop, std::min(origin.y, end.y) - b2_linearSlop};
    box.upperBound = {std::max(origin.x, end.x) + b2_linearSlop, std::max(origin.y, end.y) + b2_linearSlop};
    std::unordered_map<Collider2D*, Hit> best;
    query_aabb(box, [&](b2Fixture* fx) {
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
        keep_nearest(best, h);
    });
    return sorted(best);
}

std::vector<Collider2D*> overlap_point(Vector2 p, const ContactFilter& f) {
    prepare_query();
    std::vector<Collider2D*> out;
    if (!detail::world()) return out;
    std::unordered_set<Collider2D*> seen;
    query_aabb(point_box(to_b2(p)), [&](b2Fixture* fx) {
        Collider2D* c = collider_of(fx);
        if (!c || seen.count(c) || !filter_collider(c, f) || !fx->TestPoint(to_b2(p))) return;
        seen.insert(c);
        out.push_back(c);
    });
    return by_depth(std::move(out));
}

std::vector<Collider2D*> overlap_shape(int kind, Vector2 center, Vector2 size, float angle, int capsule_direction,
                                       const ContactFilter& f) {
    prepare_query();
    std::vector<Collider2D*> out;
    if (!detail::world()) return out;
    std::vector<std::unique_ptr<b2Shape>> shapes;
    query_shapes(kind, size, capsule_direction, shapes);
    const b2Transform xf = make_xf(center, angle * kDeg);
    std::unordered_set<Collider2D*> seen;
    for (const auto& s : shapes) {
        for (int32 cs = 0; cs < s->GetChildCount(); cs++) {
            b2AABB box;
            s->ComputeAABB(&box, xf, cs);
            query_aabb(box, [&](b2Fixture* fx) {
                Collider2D* c = collider_of(fx);
                if (!c || seen.count(c) || !filter_collider(c, f) || !overlaps(s.get(), xf, fx)) return;
                seen.insert(c);
                out.push_back(c);
            });
        }
    }
    return by_depth(std::move(out));
}

std::vector<Collider2D*> overlap_collider(const Collider2D* self, const ContactFilter& f) {
    prepare_query();
    std::vector<Collider2D*> out;
    if (!detail::world() || !detail::in_world(self)) return out;
    std::unordered_set<Collider2D*> seen;
    for (b2Fixture* mine : self->fixtures) {
        const b2Transform& xf = mine->GetBody()->GetTransform();
        for (int32 cs = 0; cs < mine->GetShape()->GetChildCount(); cs++) {
            query_aabb(mine->GetAABB(cs), [&](b2Fixture* fx) {
                Collider2D* c = collider_of(fx);
                // Unity leaves out the colliders on the caller's own Rigidbody2D (they never contact each other);
                // a collider without one has a static body of its own, shared with nothing.
                if (!c || c == self || c->host == self->host || seen.count(c) || !filter_collider(c, f) ||
                    !overlaps(mine->GetShape(), xf, fx))
                    return;
                seen.insert(c);
                out.push_back(c);
            });
        }
    }
    return by_depth(std::move(out));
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

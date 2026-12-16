// Predict a single agent's encounters with static NavMesh walls in the surface's XZ plane.
#include "navigation/surface.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "core/unity_math.h"

namespace radical::navigation {
namespace {

using namespace unity_math;

// Unity's four avoidance qualities sample concentric rings in velocity space.
// Alternate rings are offset by half a sector. Generate the unit patterns once.
struct Pattern {
    std::array<Vector3, 1 + 7 * 3> offsets{};
    int count = 1, rounds;

    Pattern(int sectors, int rings, int rounds) : rounds(rounds) {
        for (int ring = 0; ring < rings; ++ring) {
            const float radius = float(rings - ring) / rings;
            for (int i = 0; i < sectors; ++i) {
                const auto angle = detmath::sincos((2 * i + ring % 2) * kPi / sectors);
                offsets[count++] = {radius * angle.c, 0, radius * angle.s};
            }
        }
    }
};

// Detour orders each boundary with walkable space on its right. Only test
// outward crossings. A baked edge already includes the agent clearance.
float wall_time(const Boundary& boundary, Vector3 v, const Vector3* corner = nullptr) {
    float first = INFINITY;
    for (int i = 0; i < boundary.count; ++i) {
        const auto& a = boundary.edges[i].origin;
        const auto& edge = boundary.edges[i].delta;
        const float denom = cross(v, edge).y;
        if (denom <= 1e-7f) continue;
        // A funnel leg can graze a wall exactly at its endpoint. Continue
        // looking for a wall beyond the turn, and keep both edges when
        // testing alternate velocities.
        if (corner && (length(sub(a, *corner)) < 1e-5f ||
                       length(sub(add(a, edge), *corner)) < 1e-5f)) continue;
        const float time = cross(a, edge).y;
        const float along = cross(a, v).y;
        if (time >= 0 && time <= denom && along >= 0 && along <= denom)
            first = std::min(first, time / denom);
    }
    return first;
}

Vector3 choose_velocity(const Boundary& boundary, Vector3 desired, Vector3 current, int quality) {
    static const Pattern patterns[] = {{5, 2, 1}, {5, 2, 2}, {7, 2, 3}, {7, 3, 3}};
    const Pattern& pattern = patterns[quality - 1];
    const float speed = length(desired);
    const Vector3 side{-desired.z, 0, desired.x};
    // Measured from a single walker approaching a wall from either direction.
    // The small lateral bias resolves symmetric choices consistently.
    Vector3 center = add(scale(desired, 0.7f), scale(side, -0.04f));
    float spread = 0.3f;
    for (int round = 0; round < pattern.rounds; ++round) {
        Vector3 best = center;
        float best_cost = INFINITY;
        for (int i = 0; i < pattern.count; ++i) {
            const Vector3 p = pattern.offsets[i];
            const Vector3 candidate = add(center, add(scale(desired, spread * p.x), scale(side, spread * p.z)));
            if (dot(candidate, candidate) > speed * speed * 1.00001f) continue;

            // Approximate Unity's ranking with a Detour-style penalty for
            // time to contact, deviation from the path and a change of velocity.
            float cost = (length(sub(desired, candidate)) + 0.5f * length(sub(current, candidate))) / speed;
            const float time = wall_time(boundary, candidate);
            if (time <= 1) cost += 1.25f * (1 / (0.1f + 0.8f * time) - 1 / 1.1f);
            if (cost < best_cost) {
                best_cost = cost;
                best = candidate;
            }
        }
        center = best;
        spread *= 0.5f;
    }
    return center;
}

}  // namespace

Vector3 avoid_walls(Vector3 point, Vector3 current, Vector3 desired, int quality, int area_mask, int agent_type,
                    const Vector3* target, Boundary* cache, float range) {
    const float speed = unity_math::length(desired);
    if (quality < 1 || quality > 4 || !(speed > 0) || !std::isfinite(speed)) return desired;
    Boundary boundary;
    const Surface* surface = local_boundary(boundary, point, speed, area_mask, agent_type, cache, range);
    if (!surface || !boundary.count) return desired;
    const auto& q = surface->rotation;
    const Quaternion inverse{-q.x, -q.y, -q.z, q.w};
    const Vector3 heading = rotate(inverse, desired);
    Vector3 corner = target ? rotate(inverse, sub(*target, point)) : Vector3{};
    corner.y = 0;
    if (wall_time(boundary, heading, target ? &corner : nullptr) > 1) return desired;
    current.y = 0;
    return rotate(q, choose_velocity(boundary, heading, rotate(inverse, current), quality));
}

}  // namespace radical::navigation

// Predict a single agent's encounters with static NavMesh walls in the surface's XZ plane.
#include "navigation/surface.h"

#include <algorithm>
#include <array>
#include <cmath>

#include "core/unity_math.h"

namespace radical::navigation {
namespace {

using namespace unity_math;

// Generate each ring from the projected heading. Unity advances the angle
// one sector at a time. Rotating a fixed pattern instead changes low bits
// of the velocity and can flip the next tangent contact.
struct Pattern {
    std::array<Vector3, 7 * 3> offsets;
    int count = 0, rounds;

    Pattern(Vector3 desired, int quality) {
        const int sectors = quality <= 2 ? 5 : 7;
        const int rings = quality == 4 ? 3 : 2;
        rounds = std::min(quality, 3);
        const float heading = detmath::atan2(desired.z, desired.x);
        const float sector = (2 * kPi) / sectors;
        for (int ring = 0; ring < rings; ++ring) {
            const float radius = float(rings - ring) / rings;
            float angle = heading + (ring % 2) * sector * 0.5f;
            for (int i = 0; i < sectors; ++i, angle += sector) {
                const auto sc = detmath::sincos(angle);
                offsets[count++] = {radius * sc.c, 0, radius * sc.s};
            }
        }
    }
};

// At a grazing bend Unity treats a very close wall as 2.5 cm away. Keep
// the segment parallel to itself. Dropping it altogether lets steeper rays
// cross the wall. Only adjust the current query, never the cached geometry.
void separate_walls(Boundary& boundary) {
    constexpr float clearance = 0.025f;
    for (int i = 0; i < boundary.count; ++i) {
        auto& edge = boundary.edges[i];
        const float span = length(edge.delta);
        const float distance = cross(edge.origin, edge.delta).y;
        // At a snapped edge, rounding the projected point can leave it
        // fractionally outside the polygon.
        if (std::abs(distance) >= clearance * span) continue;
        const Vector3 normal{-edge.delta.z, 0, edge.delta.x};
        edge.origin = add(edge.origin, scale(normal, (clearance - distance / span) / span));
    }
}

// Detour orders each boundary with walkable space on its right. Only test
// outward crossings. A baked edge already includes the agent clearance.
float wall_time(const Boundary& boundary, Vector3 v, const Vector3* corner = nullptr) {
    float first = INFINITY;
    for (int i = 0; i < boundary.count; ++i) {
        const auto& a = boundary.edges[i].origin;
        const auto& edge = boundary.edges[i].delta;
        const float denom = cross(v, edge).y;
        if (denom <= 1e-7f) continue;
        // Carving can split walls at artificial seams. Skip the steering
        // endpoint there, but keep both edges when testing samples.
        if (corner && (length(sub(a, *corner)) < 1e-5f ||
                       length(sub(add(a, edge), *corner)) < 1e-5f)) continue;
        // Match the ray/segment parameters in Unity. At a grazing endpoint
        // multiplying by the reciprocal can round to exactly 1 even if the
        // numerator is slightly larger than the denominator.
        const float inverse = 1 / denom;
        const float time = cross(a, edge).y * inverse;
        const float along = cross(a, v).y * inverse;
        if (time >= 0 && time <= 1 && along >= 0 && along <= 1)
            first = std::min(first, time);
    }
    return first;
}

float time_cost(float time) {
    // Keep the common cost for a clear ray. Subtracting it changes the
    // tie between symmetric samples at the first glancing contact.
    return 10 / (0.1f + std::min(time, 1.f));
}

Vector3 choose_velocity(const Boundary& boundary, Vector3 desired, Vector3 current, int quality,
                        float speed, float time) {
    const Pattern pattern(desired, quality);
    const Vector3 side{-desired.z, 0, desired.x};
    // Measured from a single walker approaching a wall from either direction.
    // The small lateral bias resolves symmetric choices consistently.
    Vector3 center = add(scale(desired, 0.7f), scale(side, -0.04f));
    // The centre follows the horizontal projection of the steering vector.
    // On slopes the ring radii and velocity cap still use the configured speed.
    float spread = 0.3f * speed;
    // A distant contact can leave the original heading as the best coarse
    // sample. Refine around that direction, without a lateral bias. The
    // biased centre locates the rings but isn't itself a candidate.
    Vector3 best = desired;
    float best_cost = 0.5f * length(sub(current, desired)) / speed + time_cost(time);
    for (int round = 0; round < pattern.rounds; ++round) {
        for (int i = 0; i < pattern.count; ++i) {
            const Vector3 p = pattern.offsets[i];
            const Vector3 candidate = add(center, scale(p, spread));
            if (dot(candidate, candidate) > speed * speed * 1.00001f) continue;

            // Approximate Unity's ranking with a Detour-style penalty for
            // time to contact, deviation from the path and a change of velocity.
            float cost = (length(sub(desired, candidate)) + 0.5f * length(sub(current, candidate))) / speed;
            cost += time_cost(wall_time(boundary, candidate));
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
                    const Vector3* target, Boundary* cache, float range, float max_speed) {
    const float speed = unity_math::length(desired);
    if (quality < 1 || quality > 4 || !(speed > 0) || !std::isfinite(speed)) return desired;
    Boundary boundary;
    const Surface* surface = local_boundary(boundary, point, speed, area_mask, agent_type, cache, range);
    if (!surface || !boundary.count) return desired;
    const auto& q = surface->rotation;
    const Quaternion inverse{-q.x, -q.y, -q.z, q.w};
    const Vector3 heading = rotate(inverse, desired);
    if (!surface->carved) separate_walls(boundary);
    Vector3 corner = target ? rotate(inverse, sub(*target, point)) : Vector3{};
    corner.y = 0;
    const float time = wall_time(boundary, heading, target && surface->carved ? &corner : nullptr);
    if (time >= 1) return desired;
    current.y = 0;
    if (!(max_speed > 0) || !std::isfinite(max_speed)) max_speed = speed;
    return rotate(q, choose_velocity(boundary, heading, rotate(inverse, current), quality, max_speed, time));
}

}  // namespace radical::navigation

// Static, upright NavMesh surfaces. The simulation position is the agent pivot in world space.
// Paths and queries use the point on the surface below it.
#include "navigation/agent.h"

#include <algorithm>
#include <cmath>

#include "core/class_cache.h"
#include "core/unity_math.h"
#include "navigation/surface.h"
#include "player/active.h"

namespace radical::navigation {
namespace {

using namespace unity_math;

ClassCache<Agent> agents(ClassID::NavMeshAgent);
constexpr float kCornerDistance = 0.01f;

bool finite(Vector3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

float distance(Vector3 a, Vector3 b) { return length(sub(a, b)); }

void face(Transform& t, Vector3 velocity, float max_degrees) {
    if (max_degrees <= 0 || (velocity.x == 0 && velocity.z == 0)) return;
    const Vector3 forward = t.transform_direction({0, 0, 1});
    const float yaw = detmath::atan2(forward.x, forward.z);
    const float turn = std::remainder(detmath::atan2(velocity.x, velocity.z) - yaw, 2 * kPi);
    const float limit = max_degrees * kDeg2Rad;
    t.set_rotation(axis_angle({0, 1, 0}, yaw + std::clamp(turn, -limit, limit)));
}

}  // namespace

using namespace unity_math;

bool Agent::active() const {
    return !destroying && enabled && !persistent_asset && player::active_in_hierarchy_for_scripts(game_object) &&
           !game_object->destroying && game_object->transform();
}

Vector3 Agent::foot(Vector3 point) const {
    point.y -= settings.base_offset;
    return point;
}

bool Agent::project(Vector3 target, Vector3& result) const {
    Hit hit;
    const float range = std::max(settings.height, 2 * settings.radius);
    if (!finite(target) || !sample_position(foot(target), range, int(settings.area_mask), hit, settings.agent_type))
        return false;
    result = hit.position;
    result.y += settings.base_offset;
    return true;
}

void Agent::stamp_transform_sync(const Transform* t) {
    sync_global_tgen = transform_change_generation();
    sync_tr_ver = (t && !t->parent) ? t->transform_version : 0;
}

void Agent::write_position() {
    if (!update_position) return;
    Transform* t = game_object->transform();
    t->set_position(position);
    last_transform = t->position();
    stamp_transform_sync(t);
    projection_pending = false;
}

void Agent::set_update_position(bool value) {
    if (value == update_position) return;
    update_position = value;
    if (value && on_mesh()) write_position();
}

void Agent::reset_path() {
    path = {};
    corner = 0;
    path_stale = pending = false;
    velocity = desired = next_velocity = {};
}

void Agent::detach() {
    reset_path();
    manual = bound = stopped = false;
    sync_global_tgen = 0;
    sync_tr_ver = 0;
}

bool Agent::stale() const {
    return has_path() && (path_stale || mesh_revision != revision() || area_mask != settings.area_mask ||
                          agent_type != settings.agent_type);
}

void Agent::bind() {
    mesh_revision = revision();
    area_mask = settings.area_mask;
    agent_type = settings.agent_type;
    offset = settings.base_offset;
    bound = true;
    // A loaded agent already has a projected simulation position while paused. Its
    // authored Transform remains visible until the first advancing AIUpdate.
    const Transform* t = game_object->transform();
    last_transform = t->position();
    stamp_transform_sync(t);
    projection_pending = true;
    boundary = {};
    move_hint_surface = nullptr;
    move_hint_ref = 0;
    move_hint_rev = 0;
}

void Agent::place_added() {
    // AddComponent places an active agent immediately.
    if (on_mesh()) write_position();
}

Vector3 Agent::next_position() {
    if (!on_mesh()) return {};
    sync_transform();
    return bound ? position : Vector3{};
}

bool Agent::on_mesh() {
    if (!active()) {
        if (bound) detach();
        return false;
    }
    if (bound && mesh_revision == revision() && area_mask == settings.area_mask && agent_type == settings.agent_type) {
        if (offset != settings.base_offset) {
            position.y += settings.base_offset - offset;
            offset = settings.base_offset;
            write_position();
        }
        return true;
    }

    // Revalidate even a stationary agent when a scene is unloaded or its query filter changes.
    Vector3 start = bound ? position : game_object->transform()->position();
    if (!project(start, position)) {
        detach();
        return false;
    }
    if (stale()) {
        // A carve can change a remote part of this surface. With auto-repath
        // off, keep the existing corners if every remaining segment is valid.
        bool keep = !settings.auto_repath && !path_stale && area_mask == settings.area_mask &&
                    agent_type == settings.agent_type;
        Vector3 from = foot(position);
        for (size_t i = corner; keep && i < path.corners.size(); ++i) {
            const Vector3 to = path.corners[i];
            Path segment;
            keep = calculate_path(from, to, int(area_mask), segment, agent_type) &&
                   segment.status == Status::Complete && segment.corners.size() <= 2 &&
                   distance(to, segment.corners.back()) < 0.001f;
            from = to;
        }
        path_stale = !keep;
        if (settings.auto_repath) pending = true;
    }
    bind();
    return true;
}

bool Agent::warp(Vector3 target) {
    if (!active() || !project(target, position)) return false;
    reset_path();
    manual = false;
    // Warp moves the Transform to the requested point, even with updatePosition off.
    // Its projected point is reported separately by nextPosition.
    game_object->transform()->set_position(target);
    bind();
    return true;
}

bool Agent::calculate(Vector3 target, Path& result) {
    result = {};
    return on_mesh() && finite(target) &&
           calculate_path(foot(position), target, int(settings.area_mask), result, settings.agent_type);
}

bool Agent::set_destination(Vector3 target) {
    if (!finite(target) || !on_mesh()) return false;
    requested = target;
    pending = true;
    return true;
}

Vector3 Agent::destination() {
    if (!on_mesh()) return {INFINITY, INFINITY, INFINITY};
    return pending || has_path() ? requested : position;
}

Vector3 Agent::steering_target() const {
    return has_path() ? path.corners[corner] : position;
}

float Agent::remaining_distance() const {
    if (pending) return INFINITY;
    if (!has_path()) return 0;
    float d = distance(foot(position), steering_target());
    for (size_t i = corner + 1; i < path.corners.size(); ++i)
        d += distance(path.corners[i - 1], path.corners[i]);
    return d;
}

bool Agent::reports_path() const {
    // hasPath goes false near the goal, even though path.corners and
    // remainingDistance still describe the final leg. Coasting can expose it again.
    return has_path() && (corner + 1 < path.corners.size() ||
                          distance(foot(position), path.corners.back()) > kCornerDistance);
}

void Agent::advance_corners() {
    const Vector3 point = foot(position);
    while (has_path()) {
        const Vector3 target = steering_target();
        // Unity drops an intermediate corner within a centimetre even if
        // inertia hasn't carried the agent across the outgoing line yet.
        const bool bend = corner > 0 && corner + 1 < path.corners.size();
        if (corner > 0 && !bend && !settings.auto_braking && settings.stopping_distance == 0) break;
        if (distance(point, target) > (bend ? kCornerDistance : 0.001f)) {
            if (!bend) break;
            // With inertia the agent need not touch a corner. Once it crosses the
            // outgoing segment's line in XZ the next leg is visible around the turn.
            const Vector3 outgoing = sub(path.corners[corner + 1], target);
            const Vector3 incoming = sub(target, path.corners[corner - 1]);
            const float turn = cross(incoming, outgoing).y;
            const float side = cross(sub(target, point), outgoing).y;
            if (turn == 0 ? dot(sub(target, point), incoming) > 0 : turn * side > 0) break;
        }
        ++corner;
    }
}

bool Agent::set_path(const Path& value) {
    if (!on_mesh() || value.status == Status::Invalid || value.corners.empty() ||
        distance(foot(position), value.corners.front()) > std::max(0.1f, settings.radius))
        return false;
    path = value;
    requested = path.corners.back();
    path_stale = pending = false;
    corner = 0;
    advance_corners();
    return true;
}

Path Agent::copy_path() const {
    Path result;
    result.status = path.status;
    if (has_path()) {
        result.corners.push_back(foot(position));
        result.corners.insert(result.corners.end(), path.corners.begin() + corner, path.corners.end());
    }
    return result;
}

bool Agent::sample_path(int mask, float limit, Hit& hit) const {
    hit = {};
    if (!has_path() || !(limit >= 0)) return false;
    // Static paths expose straight corners. Inspect the outgoing segment at each corner and the
    // requested point. Area transitions inside a straight segment aren't in this representation.
    Vector3 point = foot(position);
    float travelled = 0;
    for (size_t i = corner;; ++i) {
        if (!sample_position(point, settings.height, int(settings.area_mask), hit, settings.agent_type)) return false;
        hit.distance = travelled;
        hit.hit = travelled < limit && (i == path.corners.size() || !(hit.mask & mask));
        if (hit.hit || travelled >= limit) return hit.hit;
        const Vector3 delta = sub(path.corners[i], point);
        const float span = length(delta);
        if (span >= limit - travelled) {
            point = add(point, scale(normalized(delta), limit - travelled));
            travelled = limit;
        } else {
            point = path.corners[i];
            travelled += span;
        }
    }
}

void Agent::move(Vector3 delta) {
    if (on_mesh()) set_next_position(add(position, delta));
}

void Agent::set_next_position(Vector3 point) {
    if (!on_mesh()) return;
    Vector3 target;
    if (!project(point, target)) return;
    // Nearest alone can jump a gap or a wall. Accept only a direct, connected segment.
    Path segment;
    if (!calculate(foot(target), segment) || segment.status != Status::Complete || segment.corners.size() > 2)
        return;
    position = target;
    write_position();
    if (has_path() && !pending) pending = true;
}

void Agent::set_velocity(Vector3 value) {
    if (!finite(value) || !on_mesh()) return;
    manual_velocity = value;
    manual = true;
}

void Agent::sync_transform_active() {
    if (!bound || !update_position) return;
    const Transform* t = game_object->transform();
    const uint64_t g_tgen = transform_change_generation();
    if (sync_global_tgen == g_tgen || (!t->parent && sync_tr_ver != 0 && t->transform_version == sync_tr_ver)) return;
    const Vector3 current = t->position();
    if ((current.x == last_transform.x && current.y == last_transform.y && current.z == last_transform.z) ||
        distance(current, last_transform) <= 1e-6f) {
        stamp_transform_sync(t);
        return;
    }
    if (!project(current, position)) {
        detach();
        return;
    }
    last_transform = current;
    stamp_transform_sync(t);
    projection_pending = true;
    if (has_path()) pending = true;
}

void Agent::sync_transform() {
    if (!bound || !update_position || !active()) return;
    sync_transform_active();
}

void Agent::step(float dt) {
    if (!on_mesh()) return;
    sync_transform_active();
    if (!bound || !(dt > 0)) return;
    if (projection_pending) write_position();
    // Queue requests until AIUpdate so scripts can observe pathPending and replace the target during Update.
    if (pending) {
        Path result;
        const Vector3 target = requested;
        if (!calculate(target, result) || !set_path(result)) {
            reset_path();
        } else {
            requested = target;
        }
    }
    if (manual) {
        manual = false;
        const Vector3 start = position;
        desired = manual_velocity;
        move(scale(desired, dt));
        velocity = scale(sub(position, start), 1 / dt);
        next_velocity = velocity;
    } else if (!has_path() || stopped || path_stale) {
        velocity = desired = next_velocity = {};
    } else {
        const float accel = std::max(0.f, settings.acceleration);
        float speed = std::max(0.f, settings.speed);
        const float carried = length(next_velocity);
        const float distance_to_move = carried * dt;
        const float goal_distance = distance(foot(position), path.corners.back());

        // Unity scales the two-radius braking range with the fraction of cruising
        // speed already reached. Use direct distance to the endpoint, even around a
        // corner. A fresh request from rest can accelerate inside this range.
        const bool braking = settings.auto_braking && speed > 0 &&
                             goal_distance * speed < 2 * settings.radius * carried;
        if (braking && goal_distance > 0) {
            // Recompute the deceleration required to arrive at rest each tick.
            speed = std::max(0.f, carried - dt * carried * carried / (2 * goal_distance));
        } else if (goal_distance < settings.stopping_distance) {
            // Outside automatic braking the stopping distance requests zero
            // speed. The agent keeps its path and sheds momentum normally.
            speed = 0;
        }
        const Vector3 target_corner = steering_target();
        desired = scale(normalized(sub(target_corner, foot(position))), speed);
        // Unity's avoidance solver steers horizontally, including on a slope.
        if (settings.avoidance_type != 0) {
            desired.y = 0;
            // Static boundary avoidance releases on the last leg. A wall past
            // the destination must not slow a direct approach.
            if (corner + 1 < path.corners.size() && !braking)
                desired = avoid_walls(foot(position), next_velocity, desired, settings.avoidance_type,
                                     int(settings.area_mask), settings.agent_type,
                                     &boundary, speed + settings.radius, speed);
        }

        // AIUpdate translates with the previous tick's planned velocity. Accelerate the
        // vector for the next tick from the unrounded plan, even for tiny time steps.
        const Vector3 start = position;
        // Snap only on the final leg. An intermediate corner may still separate
        // two nearby points on opposite sides of an obstacle.
        // Without braking or a stop radius Unity carries momentum past the
        // destination and steers back even if hasPath was false for one tick.
        bool arriving = (settings.auto_braking || settings.stopping_distance > 0) &&
                        corner + 1 == path.corners.size() && distance_to_move >= goal_distance;
        const Vector3 target = arriving ? add(path.corners.back(), {0, settings.base_offset, 0})
                                       : add(position, scale(next_velocity, dt));
        if (!arriving && target.x == start.x && target.y == start.y && target.z == start.z) {
            // Zero displacement this tick: position stays on the current surface point.
        } else if (!arriving && distance_to_move <= settings.radius) {
            PolyHint hint{static_cast<Surface*>(move_hint_surface), dtPolyRef(move_hint_ref), move_hint_rev};
            if (!hint.ref && boundary.surface && boundary.polygon) {
                hint = {const_cast<Surface*>(static_cast<const Surface*>(boundary.surface)),
                        dtPolyRef(boundary.polygon), boundary.revision};
            }
            if (move_on_surface(foot(start), foot(target), int(settings.area_mask), settings.agent_type, position,
                                &hint)) {
                move_hint_surface = hint.surface;
                move_hint_ref = uint32_t(hint.ref);
                move_hint_rev = hint.revision;
                position.y += settings.base_offset;
            } else if (!project(target, position)) {
                reset_path();
                return;
            }
        } else if (!project(target, position)) {
            reset_path();
            return;
        }
        // A long step can land beyond a thin cut while carrying velocity
        // from the previous route. Check connectivity before crossing a gap.
        if (distance_to_move > settings.radius) {
            Path segment;
            if (!calculate_path(foot(start), foot(position), int(settings.area_mask), segment, settings.agent_type) ||
                segment.status != Status::Complete || segment.corners.size() > 2) {
                position = start;
                next_velocity = {};
                arriving = false;
            }
        }
        if (arriving) {
            corner = path.corners.size();
            velocity = desired = next_velocity = {};
            write_position();
            return;
        }
        const Vector3 change = sub(desired, next_velocity);
        const float magnitude = length(change);
        // Automatic braking supplies its own deceleration, which can exceed
        // the acceleration limit used for ordinary steering.
        if (braking || magnitude <= accel * dt) next_velocity = desired;
        else next_velocity = add(next_velocity, scale(change, accel * dt / magnitude));
        advance_corners();
        velocity = scale(sub(position, start), 1 / dt);
        write_position();
    }
    if (update_rotation) face(*game_object->transform(), velocity, settings.angular_speed * dt);
}

void update_agents(float dt) {
    const auto& view = agents.view();
    if (view.empty()) return;
    for (Agent* a : view) a->step(dt);
}

void sync_agents() {
    const auto& view = agents.view();
    if (view.empty()) return;
    for (Agent* a : view) a->sync_transform();
}

}  // namespace radical::navigation

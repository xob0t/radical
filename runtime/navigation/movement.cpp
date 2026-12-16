// Static, upright NavMesh surfaces. The simulation position is the agent pivot in world space.
// Paths and queries use the point on the surface below it.
#include "navigation/agent.h"

#include <algorithm>
#include <cmath>

#include "core/class_cache.h"
#include "core/unity_math.h"
#include "player/active.h"

namespace radical::navigation {
namespace {

using namespace unity_math;

ClassCache<Agent> agents(ClassID::NavMeshAgent);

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

void Agent::write_position() {
    if (!update_position) return;
    Transform* t = game_object->transform();
    t->set_position(position);
    last_transform = t->position();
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
    velocity = desired = {};
    travel_speed = 0;
}

void Agent::detach() {
    reset_path();
    manual = bound = stopped = false;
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
    write_position();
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
        path_stale = true;
        if (settings.auto_repath) pending = true;
    }
    bind();
    return true;
}

bool Agent::warp(Vector3 target) {
    if (!active() || !project(target, position)) return false;
    reset_path();
    manual = false;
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

void Agent::advance_corners() {
    while (has_path() && distance(foot(position), steering_target()) <= 0.001f) ++corner;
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

void Agent::sync_transform() {
    if (!bound || !update_position || !active()) return;
    Vector3 current = game_object->transform()->position();
    if (distance(current, last_transform) <= 1e-6f) return;
    if (!project(current, position)) {
        detach();
        return;
    }
    write_position();
    if (has_path()) pending = true;
}

void Agent::step(float dt) {
    if (!on_mesh()) return;
    sync_transform();
    if (!bound) return;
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
    if (!(dt > 0)) return;
    if (manual) {
        manual = false;
        const Vector3 start = position;
        desired = manual_velocity;
        move(scale(desired, dt));
        velocity = scale(sub(position, start), 1 / dt);
        travel_speed = length(velocity);
    } else if (!has_path() || stopped || path_stale) {
        velocity = desired = {};
        travel_speed = 0;
    } else {
        const float available = remaining_distance() - std::max(0.f, settings.stopping_distance);
        if (available <= 0.001f) {
            corner = path.corners.size();
            velocity = desired = {};
            travel_speed = 0;
            return;
        }
        const float accel = std::max(0.f, settings.acceleration);
        float speed = std::max(0.f, settings.speed);
        if (settings.auto_braking) speed = std::min(speed, std::sqrt(2 * accel * available));
        // At small scaled time steps the displacement can round to zero. Don't lose accumulated acceleration.
        travel_speed += std::clamp(speed - travel_speed, -accel * dt, accel * dt);
        desired = scale(normalized(sub(steering_target(), foot(position))), speed);
        float budget = std::min(travel_speed * dt, available);
        const Vector3 start = position;
        while (has_path() && budget > 0) {
            const Vector3 offset = sub(steering_target(), foot(position));
            const float span = length(offset);
            const float step = std::min(budget, span);
            if (!project(add(position, scale(normalized(offset), step)), position)) {
                reset_path();
                return;
            }
            budget -= step;
            if (step < span) break;
            ++corner;
        }
        advance_corners();
        velocity = scale(sub(position, start), 1 / dt);
        write_position();
    }
    if (update_rotation) face(*game_object->transform(), velocity, settings.angular_speed * dt);
}

void update_agents(float dt) {
    for (Agent* a : agents.view()) a->step(dt);
}

void sync_agents() {
    for (Agent* a : agents.view()) a->sync_transform();
}

}  // namespace radical::navigation

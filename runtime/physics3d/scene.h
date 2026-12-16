// Single-threaded CPU physics. No SDK types or managed objects cross this boundary.
#pragma once

#include "core/math.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace radical::physics3d {

struct Pose {
    Vector3 position{};
    Quaternion rotation{0, 0, 0, 1};
};

struct Box { Vector3 half_extents; };
struct Sphere { float radius; };
struct Capsule { float radius, half_segment; };  // local Y, excluding the round ends
using Shape = std::variant<Box, Sphere, Capsule>;

enum class Motion { Static, Dynamic, Kinematic };
using BodyId = uint32_t;  // scene-local, never reused within a scene
constexpr BodyId no_body = 0;

struct Body {
    Shape shape;
    Pose pose{};
    Motion motion = Motion::Static;
    float mass = 1;  // kg, dynamic bodies
    unsigned layer = 0;  // 0..31
    uint32_t collision_mask = ~0u;  // both bodies must accept the other's layer
};

struct Hit {
    BodyId body;
    float distance;
    Vector3 point, normal;
};

enum class InitialOverlap { Include, Exclude };

enum class ControllerId : uint32_t {};  // scene-local, distinct from body IDs
constexpr ControllerId no_controller{};

struct CapsuleController {
    Vector3 position{};  // world centre, upright along Y
    float radius = 0.5f;
    float height = 2;  // total including both hemispheres, strictly greater than 2 * radius
    float skin_width = 0.05f;  // additional contact clearance
    float step_offset = 0.3f;
    float slope_limit_degrees = 45;
    unsigned layer = 0;
    uint32_t collision_mask = ~0u;
};

struct ControllerMove {
    enum Collision : uint8_t { Sides = 1, Above = 2, Below = 4 };
    Vector3 position;  // new centre
    uint8_t flags;  // collision bits for this move only
    bool grounded() const { return (flags & Below) != 0; }
};

class Scene {
public:
    static std::unique_ptr<Scene> create(Vector3 gravity = {0, -9.81f, 0});
    ~Scene();
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    bool empty() const;
    BodyId add(const Body& body);  // no_body on invalid input or failure
    bool remove(BodyId id);
    std::optional<Pose> pose(BodyId id) const;
    bool set_velocity(BodyId id, Vector3 velocity);  // dynamic, m/s
    bool move_kinematic(BodyId id, Pose target);    // reached on the next step
    bool set_gravity(Vector3 gravity);
    bool step(float seconds);  // one synchronous step, including fetchResults

    ControllerId add_controller(const CapsuleController& capsule);  // no_controller on failure
    bool remove_controller(ControllerId id);
    std::optional<Vector3> controller_position(ControllerId id) const;
    // Immediate sweep and slide. Supply displacement in metres, including any gravity.
    std::optional<ControllerMove> move_controller(ControllerId id, Vector3 displacement, float seconds,
                                                  float min_distance = 0.0001f);

    // Query masks select layers independently of simulation filtering. Directions are normalized
    // internally. By default, hits include initial overlaps (distance zero, point unspecified).
    std::optional<Hit> raycast(Vector3 origin, Vector3 direction, float distance, uint32_t mask = ~0u,
                               InitialOverlap initial = InitialOverlap::Include) const;
    std::optional<Hit> sweep(const Shape& shape, Pose start, Vector3 direction, float distance,
                             uint32_t mask = ~0u, InitialOverlap initial = InitialOverlap::Include) const;
    std::vector<BodyId> overlap(const Shape& shape, Pose pose, uint32_t mask = ~0u) const;

private:
    Scene();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace radical::physics3d

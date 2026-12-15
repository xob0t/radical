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

class Scene {
public:
    static std::unique_ptr<Scene> create(Vector3 gravity = {0, -9.81f, 0});
    ~Scene();
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    BodyId add(const Body& body);  // no_body on invalid input or failure
    bool remove(BodyId id);
    std::optional<Pose> pose(BodyId id) const;
    bool set_velocity(BodyId id, Vector3 velocity);  // dynamic, m/s
    bool move_kinematic(BodyId id, Pose target);    // reached on the next step
    bool step(float seconds);  // one synchronous step, including fetchResults

    // Query masks select layers independently of simulation filtering. Directions are normalized
    // internally. Closest hits include initial overlaps (distance zero, point unspecified).
    std::optional<Hit> raycast(Vector3 origin, Vector3 direction, float distance, uint32_t mask = ~0u) const;
    std::optional<Hit> sweep(const Shape& shape, Pose start, Vector3 direction, float distance,
                             uint32_t mask = ~0u) const;
    std::vector<BodyId> overlap(const Shape& shape, Pose pose, uint32_t mask = ~0u) const;

private:
    Scene();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace radical::physics3d

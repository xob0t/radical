// Authored surface properties shared by the collider loaders and the CPU scene.
#pragma once

#include <cstdint>
#include <optional>
#include <tuple>

namespace radical::serialize {
class SerializedFile;
namespace unity { struct PPtr; }
}

namespace radical::physics3d {

// Unity 6's serialized numbers. Older assets use PhysX order for Multiply and Minimum.
enum class Combine : int32_t { Average = 0, Multiply = 1, Minimum = 2, Maximum = 3 };

struct Surface {
    float static_friction = 0.6f, dynamic_friction = 0.6f, bounciness = 0;
    Combine friction_combine = Combine::Average, bounce_combine = Combine::Average;

    auto values() const {
        return std::tie(static_friction, dynamic_friction, bounciness, friction_combine, bounce_combine);
    }
    bool operator==(const Surface& other) const { return values() == other.values(); }
    bool operator<(const Surface& other) const { return values() < other.values(); }
};

// A missing or unresolved reference inherits the project default.
std::optional<Surface> load_surface(serialize::SerializedFile* file, const serialize::unity::PPtr& material);

}  // namespace radical::physics3d

#pragma once

#include <memory>

namespace radical::serialize { struct ObjectHandle; }

namespace radical::navigation {
struct Surface;
constexpr int kNavMeshSettings = 196;

// Resolve while the serialized scene table is live. Publish only after the scene gets its handle.
std::shared_ptr<Surface> load_settings(serialize::ObjectHandle settings);
void activate(int scene, std::shared_ptr<Surface> surface);
void deactivate(int scene);
}  // namespace radical::navigation

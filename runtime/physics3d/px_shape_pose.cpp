#include "NpActor.h"
#include "NpShape.h"

namespace radical {
namespace physics3d {

// Reads PhysX's exact internal shape world pose (Cm::getDynamicGlobalPoseAligned on the stored
// mBody2World / mBody2Actor without getGlobalPose() round-trip loss), matching NpSceneQueries.cpp.
physx::PxTransform exact_shape_world_pose(const physx::PxShape& shape, const physx::PxRigidActor& actor) {
    PX_ALIGN(16, physx::PxTransform) out;
    physx::NpActor::getGlobalPose(out, static_cast<const physx::NpShape&>(shape), actor);
    return out;
}

}  // namespace physics3d
}  // namespace radical

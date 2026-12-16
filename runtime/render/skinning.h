// CPU deformation for scene meshes. The source mesh keeps its original channels and indices.
#pragma once

#include <cfloat>
#include <vector>

#include "render/matrix.h"

namespace radical::render {

class Mesh;
class SkinnedMeshRenderer;

// Unity stores one box per bind pose in the corresponding bone's local space.
struct BoneBounds {
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool empty() const { return lo.x > hi.x || lo.y > hi.y || lo.z > hi.z; }
    void include(Vector3 p);
    void bounds(Vector3& center, Vector3& extents) const;
};

struct SkinnedVertex {
    Vector3 position, normal;
    Vector4 tangent;
};

// Deform into the draw's local space, once for all submeshes. False without usable skin data.
bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices);

}  // namespace radical::render

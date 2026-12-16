// CPU deformation for scene meshes. The source mesh keeps its original channels and indices.
#pragma once

#include <vector>

#include "render/matrix.h"

namespace radical::render {

class Mesh;
class SkinnedMeshRenderer;

struct SkinnedVertex {
    Vector3 position, normal;
    Vector4 tangent;
};

// Deform into the draw's local space, once for all submeshes. False without usable skin data.
bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices);

}  // namespace radical::render

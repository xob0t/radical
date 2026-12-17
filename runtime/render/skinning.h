// CPU deformation for scene meshes. The source mesh keeps its original channels and indices.
#pragma once

#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

// Compact 24-byte layout used when the source mesh has no tangent channel (channel 2):
// saves 40% CPU write bandwidth and GPU vertex buffer traffic while keeping position/normal
// offsets identical to SkinnedVertex (consumed directly by Mesh::geometry()).
struct SkinnedPosNormal {
    Vector3 position, normal;
};
static_assert(sizeof(SkinnedPosNormal) == 24, "SkinnedPosNormal is 24 bytes");
static_assert(offsetof(SkinnedPosNormal, position) == offsetof(SkinnedVertex, position),
              "SkinnedPosNormal::position offset must match SkinnedVertex");
static_assert(offsetof(SkinnedPosNormal, normal) == offsetof(SkinnedVertex, normal),
              "SkinnedPosNormal::normal offset must match SkinnedVertex");

// Pre-evaluated local-space bone pose matrices (`world.inverse() * bone_world[i] * bind_poses[i]`)
// for one SkinnedMeshRenderer draw. Comparing `poses` and `valid` lets callers skip CPU vertex
// skinning and reuse a cached GPU vertex buffer whenever every bone's local-space pose is unchanged.
struct SkinBonePoses {
    std::vector<Matrix4> poses;
    std::vector<uint8_t> valid;  // 1 if bone[i] resolved and alive, 0 otherwise (poses[i] zeroed)

    bool matches(const SkinBonePoses& other) const {
        return poses.size() == other.poses.size() && valid.size() == other.valid.size() &&
               (valid.empty() || std::memcmp(valid.data(), other.valid.data(), valid.size()) == 0) &&
               (poses.empty() || std::memcmp(poses.data(), other.poses.data(), poses.size() * sizeof(Matrix4)) == 0);
    }
};

namespace detail {
struct TransformWorldCache;
}

// If `mesh` is a single-bone rigid skinned mesh (`rigid_single_bone_index() >= 0`) and `skin` has
// at least one bone slot, computes the effective rigid world matrix (`bone_k_world * bind_poses[k]`,
// or `world` if bone `k` is out of range / null / destroyed) into `out_world` and returns true
// (no CPU skinning).
bool try_rigid_single_bone_world(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                                 Matrix4& out_world, detail::TransformWorldCache* tcache = nullptr);

// Evaluates local-space bone pose matrices for `mesh` and `skin` relative to `world`.
// Returns false when `mesh` or `skin` lacks usable skin data.
bool compute_skin_bone_poses(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                             SkinBonePoses& out, detail::TransformWorldCache* tcache = nullptr);

// Deforms `mesh` using precomputed `poses` into packed bytes (`out_bytes`), selecting stride 40
// (`SkinnedVertex`) when `mesh` has a non-empty tangent channel (channel 2) or stride 24
// (`SkinnedPosNormal`) otherwise. False without usable skin data.
bool skin_vertices_packed(const Mesh& mesh, const SkinBonePoses& poses,
                          std::vector<uint8_t>& out_bytes, uint32_t& out_stride);

// Deform into the draw's local space, once for all submeshes. False without usable skin data.
bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices, detail::TransformWorldCache* tcache = nullptr);

}  // namespace radical::render

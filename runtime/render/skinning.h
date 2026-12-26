// CPU deformation for scene meshes. The source mesh keeps its original channels and indices.
#pragma once

#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "render/matrix.h"

namespace radical::gfx { class Program; }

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

    bool matches(const SkinBonePoses& other, float eps = 0.0f) const {
        if (poses.size() != other.poses.size() || valid.size() != other.valid.size()) return false;
        if (!valid.empty() && std::memcmp(valid.data(), other.valid.data(), valid.size()) != 0) return false;
        if (poses.empty()) return true;
        if (eps <= 0.0f) {
            return std::memcmp(poses.data(), other.poses.data(), poses.size() * sizeof(Matrix4)) == 0;
        }
        const size_t n = poses.size();
        for (size_t i = 0; i < n; ++i) {
            if (!valid[i]) continue;
            const float* a = poses[i].m;
            const float* b = other.poses[i].m;
            if (!(std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps && std::fabs(a[2] - b[2]) <= eps &&
                  std::fabs(a[4] - b[4]) <= eps && std::fabs(a[5] - b[5]) <= eps && std::fabs(a[6] - b[6]) <= eps &&
                  std::fabs(a[8] - b[8]) <= eps && std::fabs(a[9] - b[9]) <= eps && std::fabs(a[10] - b[10]) <= eps &&
                  std::fabs(a[12] - b[12]) <= eps && std::fabs(a[13] - b[13]) <= eps &&
                  std::fabs(a[14] - b[14]) <= eps)) {
                return false;
            }
        }
        return true;
    }
};

// Per-bone TransformWorldCache version stamp so unchanged skeletons skip bone matrix inversion,
// 2*N affine matrix multiplies, and N*16 pose float comparisons on cross-frame pose hits.
struct SkinBoneWorldStamp {
    uint32_t tcache_epoch = 0;
    uint32_t root_world_ver = 0;
    uint64_t graveyard_epoch = 0;
    std::vector<uint32_t> bone_world_vers;  // 0 = null/destroyed bone
    bool valid = false;

    void clear() {
        tcache_epoch = 0;
        root_world_ver = 0;
        graveyard_epoch = 0;
        bone_world_vers.clear();
        valid = false;
    }
};

// Four unsigned indices and four normalized IEEE binary16 weights. Shader divides
// by the decoded sum to remove the final half rounding error.
struct GpuSkinVertex {
    uint8_t indices[4];
    uint16_t weights[4];
};
static_assert(sizeof(GpuSkinVertex) == 12);
bool pack_gpu_skin_stream(const Mesh& mesh, std::vector<GpuSkinVertex>& out);
bool pack_skin_palette(const SkinBonePoses& poses, std::vector<Vector4>& rows);
bool gpu_skin_enabled();
bool supports_gpu_skin(const gfx::Program* vs, size_t bones, bool enabled);

// Opt-in pose-change tolerance from RADICAL_SKIN_POSE_EPS (default 0.0f = exact memcmp).
float skin_pose_epsilon();
// Test hook: non-negative sets an explicit override; negative restores RADICAL_SKIN_POSE_EPS.
void set_skin_pose_epsilon_for_test(float eps);
// Test hooks: count slow pose_bounds() recomputations (cache misses).
uint64_t pose_bounds_recomputes_for_test();
void reset_pose_bounds_recomputes_for_test();
// Test hooks: shared-skeleton per-frame root-inverse and bone-pose cache hits.
uint64_t skin_root_inv_cache_hits_for_test();
uint64_t skin_bone_local_cache_hits_for_test();
void reset_skin_frame_cache_stats_for_test();

// Releases cached per-Mesh pre-packed skinning stream when a Mesh retires or is destroyed.
void forget_mesh_skin_cache(const Mesh* mesh);
// Releases cached resolved bone Transform* pointers when a SkinnedMeshRenderer retires or is destroyed.
void forget_skinned_renderer_cache(const SkinnedMeshRenderer* skin);

namespace detail {
struct TransformWorldCache;
struct SkinJob {
    const Mesh* mesh;
    const SkinBonePoses* poses;
    uint8_t* output;
    bool success = false;
};
// Synchronous. Outputs are disjoint, write-only ranges of vertex_count * skin_stride bytes.
uint32_t skin_stride(const Mesh& mesh);
void skin_vertex_batch(SkinJob* jobs, size_t count, bool parallel);
void set_parallel_skin_for_test(int mode);  // -1: cached environment, 0: serial, 1: parallel
size_t skin_worker_count_for_test();
size_t skin_chunk_count_for_test();

uint64_t bone_bounds_epoch() noexcept;
}

void shutdown_skin_workers();

// If `mesh` is a single-bone rigid skinned mesh (`rigid_single_bone_index() >= 0`) and `skin` has
// at least one bone slot, computes the effective rigid world matrix (`bone_k_world * bind_poses[k]`,
// or `world` if bone `k` is out of range / null / destroyed) into `out_world` and returns true
// (no CPU skinning).
bool try_rigid_single_bone_world(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                                 Matrix4& out_world, detail::TransformWorldCache* tcache = nullptr);

// Fast O(bones) check using TransformWorldCache versions: returns true only when `root_world_ver`
// and every bound bone's world_ver match `stamp` (guaranteeing bit-identical local-space bone poses).
bool check_skin_bones_unchanged(const Mesh& mesh, const SkinnedMeshRenderer& skin, uint64_t bone_hash,
                                uint32_t root_world_ver, detail::TransformWorldCache* tcache,
                                const SkinBoneWorldStamp& stamp);

// Evaluates local-space bone pose matrices for `mesh` and `skin` relative to `world`.
// Returns false when `mesh` or `skin` lacks usable skin data.
bool compute_skin_bone_poses(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                             SkinBonePoses& out, detail::TransformWorldCache* tcache = nullptr,
                             uint64_t precomputed_bone_hash = 0, uint32_t root_world_ver = 0,
                             SkinBoneWorldStamp* out_stamp = nullptr);

// Deforms `mesh` using precomputed `poses` into packed bytes (`out_bytes`), selecting stride 40
// (`SkinnedVertex`) when `mesh` has a non-empty tangent channel (channel 2) or stride 24
// (`SkinnedPosNormal`) otherwise. False without usable skin data.
bool skin_vertices_packed(const Mesh& mesh, const SkinBonePoses& poses,
                          std::vector<uint8_t>& out_bytes, uint32_t& out_stride);

// Deform into the draw's local space, once for all submeshes. False without usable skin data.
bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices, detail::TransformWorldCache* tcache = nullptr);

// Unity's SkinnedMeshRenderer.BakeMesh(dst, useScale): snapshots the renderer's current pose
// (positions, normals, tangents, plus non-deformed channels and submesh indices) into `dst`.
// When `use_scale` is false, vertices are baked without the renderer Transform's scale; when true,
// the renderer Transform's scale is baked into the vertices. Safe when `&dst == sharedMesh`.
bool bake_skinned_mesh(const SkinnedMeshRenderer& skin, Mesh& dst, bool use_scale = false);

}  // namespace radical::render

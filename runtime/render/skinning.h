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
    std::vector<uint8_t> valid;  // 1 for live, evaluated slots. Unused slots may be skipped.
    bool all_affine_row3 = false;  // Exact (0,0,0,1) for every valid pose.
    bool sparse = false;  // Ignore unevaluated slots even for exact comparisons.

    bool matches(const SkinBonePoses& other, float eps = 0.0f) const {
        if (poses.size() != other.poses.size() || valid.size() != other.valid.size()) return false;
        if (!valid.empty() && std::memcmp(valid.data(), other.valid.data(), valid.size()) != 0) return false;
        if (poses.empty()) return true;
        if (eps <= 0.0f && !sparse && !other.sparse &&
            std::memcmp(poses.data(), other.poses.data(), poses.size() * sizeof(Matrix4)) == 0) {
            return true;
        }
        const size_t n = poses.size();
        for (size_t i = 0; i < n; ++i) {
            if (!valid[i]) continue;
            const float* a = poses[i].m;
            const float* b = other.poses[i].m;
            if (eps <= 0.0f) {
                // Inverting even an identity root can introduce negative zero
                // in the world path. Accept only exact values across paths.
                if (std::memcmp(a, b, sizeof(Matrix4))) {
                    for (size_t j = 0; j < 16; ++j)
                        if (a[j] != b[j]) return false;
                }
                continue;
            }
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

// A nonzero plan identifies the exact ordered set of local transforms that contributed
// to this pose. World-space fallback stamps instead record TransformWorldCache versions.
struct SkinBoneWorldStamp {
    uint32_t tcache_epoch = 0;
    uint32_t root_world_ver = 0;
    uint64_t graveyard_epoch = 0;
    std::vector<uint32_t> bone_world_vers;  // 0 = unused, null or destroyed bone
    uint64_t local_plan = 0;
    std::vector<uint64_t> local_versions;
    bool sparse = false;  // World versions cover only slots used by the packed mesh.
    bool valid = false;

    void clear() {
        tcache_epoch = 0;
        root_world_ver = 0;
        graveyard_epoch = 0;
        bone_world_vers.clear();
        sparse = false;
        local_plan = 0;
        local_versions.clear();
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
// Only passes reading NORMAL need restrictions on the linear part of each affine pose.
// Pass a non-null `needs_scaled` flag to allow different uniform scales between bones in the
// same influence group (requires a shader that corrects normals per influence).
bool pack_skin_palette(const Mesh& mesh, const SkinBonePoses& poses, std::vector<Vector4>& rows,
                       bool need_normals = true, bool* needs_scaled = nullptr);
inline bool pack_skin_palette(const Mesh& mesh, const SkinBonePoses& poses, std::vector<Vector4>& rows,
                              bool* needs_scaled) {
    return pack_skin_palette(mesh, poses, rows, true, needs_scaled);
}
bool gpu_skin_enabled();
bool supports_gpu_skin(const gfx::Program* vs, size_t bones, bool enabled);

// Opt-in pose-change tolerance from RADICAL_SKIN_POSE_EPS (default 0.0f = exact).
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
enum class OrthoKind : uint8_t { Orthonormal, UniformOrtho, General };
struct SkinNormals {
    std::vector<Matrix4> matrices;
    OrthoKind kind = OrthoKind::Orthonormal;
    float inv_scale = 1;
};

struct SkinPoseJob {
    const SkinnedMeshRenderer* skin = nullptr;
    const Mesh* mesh = nullptr;
    Matrix4 world{};
    uint32_t root_world_ver = 0;
    const SkinBonePoses* previous = nullptr;
    SkinBonePoses poses;
    SkinBoneWorldStamp stamp;
    SkinNormals normals;
    bool can_reuse = false;
    bool unchanged = false;
    bool success = false;
    // GPU-skinning palette jobs skip CPU normal-matrix inversion and pack 3x4 palette rows on workers.
    bool skip_normals = false;
    bool pack_palette = false;
    bool allow_scaled_palette = false;
    bool palette_ok = false;
    bool palette_needs_scaled = false;
    std::vector<Vector4>* palette_rows = nullptr;
};
void prepare_skin_poses(SkinPoseJob** jobs, size_t count, TransformWorldCache* tcache);
size_t skin_pose_groups_for_test();
uint64_t packed_skin_worker_lookups_for_test();

struct SkinJob {
    const Mesh* mesh;
    const SkinBonePoses* poses;
    uint8_t* output;
    bool success = false;
    const SkinNormals* normals = nullptr;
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

// Local plans tolerate rigid root motion. World-space fallback requires matching world versions.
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

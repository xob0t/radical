#include "render/skinning.h"

#include <algorithm>
#include <cmath>

#include "core/unity_math.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/sprite.h"

namespace radical::render {
namespace {

struct Bone {
    Matrix4 pose, normal;
    bool valid = false;
};

Vector3 unit(Vector3 v) {
    const float length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (length == 0) return {};
    return {v.x / length, v.y / length, v.z / length};
}

void accumulate(Vector3& dst, Vector3 v, float weight) {
    dst.x += v.x * weight;
    dst.y += v.y * weight;
    dst.z += v.z * weight;
}

}  // namespace

void BoneBounds::include(Vector3 p) {
    lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
    hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
}

void BoneBounds::bounds(Vector3& center, Vector3& extents) const {
    center = unity_math::scale(unity_math::add(lo, hi), 0.5f);
    extents = unity_math::scale(unity_math::sub(hi, lo), 0.5f);
}

void Mesh::set_bone_bounds(const std::vector<BoneBounds>& bounds) {
    if (bounds.size() != bind_poses().size()) return;
    extra().bone_bounds = bounds;
    extra().bone_bounds_revision = revision();
}

const std::vector<BoneBounds>& Mesh::bone_bounds() const {
    static const std::vector<BoneBounds> empty;
    const auto& binds = bind_poses();
    if (binds.empty()) return empty;
    auto& boxes = extra_->bone_bounds;
    if (extra_->bone_bounds_revision == revision()) return boxes;

    // Meshes without m_BonesAABB and meshes edited at runtime need the same boxes. A blended
    // vertex contributes its full bind position to every influencing bone, not its weighted pose.
    const MeshBlob *positions = channel(0), *weights = channel(12), *indices = channel(13);
    if (!positions || !indices || !has_cpu_data()) return empty;
    boxes.assign(binds.size(), {});
    for (int v = 0; v < vertex_count(); ++v) {
        float p[4], ids[4], w[4]{1};
        positions->read_floats(v, p);
        indices->read_floats(v, ids);
        if (weights) weights->read_floats(v, w);
        for (int j = 0; j < 4 && j < indices->dim; ++j) {
            if (!(w[j] > 0 && std::isfinite(w[j]) && ids[j] >= 0 && ids[j] < float(binds.size()))) continue;
            const size_t i = size_t(ids[j]);
            boxes[i].include(binds[i].point({p[0], p[1], p[2]}));
        }
    }
    extra_->bone_bounds_revision = revision();
    return boxes;
}

namespace {

// Union in the requested space. Rotating an already merged local box would inflate it.
bool pose_bounds(const SkinnedMeshRenderer& skin, bool local, Vector3& center, Vector3& extents) {
    const Mesh* mesh = skin.active_mesh();
    if (!mesh || skin.bone_ids.empty()) return false;
    const auto& boxes = mesh->bone_bounds();
    const Matrix4 inverse = local ? transform_world_to_local(skin.render_transform()) : Matrix4::identity();
    BoneBounds result;
    bool any_bone = false;
    for (size_t i = 0; i < std::min(boxes.size(), skin.bone_ids.size()); ++i) {
        if (boxes[i].empty()) continue;
        auto* bone = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        // Unity uses identity for a null slot but falls back to authored bounds without a rig.
        if (bone && bone->is_destroyed()) bone = nullptr;
        any_bone |= bone != nullptr;
        const Matrix4 world = transform_local_to_world(bone);
        Vector3 c, e, tc, te;
        boxes[i].bounds(c, e);
        detail::transform_aabb(local ? inverse * world : world, c, e, tc, te);
        result.include(unity_math::sub(tc, te));
        result.include(unity_math::add(tc, te));
    }
    if (!any_bone || result.empty()) return false;
    result.bounds(center, extents);
    return true;
}

uint64_t root_version(const Transform* t) {
    uint64_t version = 0;
    for (; t; t = t->parent) version = std::max(version, t->transform_version);
    return version;
}

}  // namespace

void SkinnedMeshRenderer::compute_local_bounds(Vector3& center, Vector3& extents) const {
    if (update_when_offscreen && pose_bounds(*this, true, center, extents)) return;
    Renderer::compute_local_bounds(center, extents);
}

void SkinnedMeshRenderer::compute_world_bounds(Vector3& center, Vector3& extents) const {
    // Unity restores localBounds immediately on switching off, but a world box already
    // evaluated this frame remains observable until the next frame or a root transform change.
    if (!update_when_offscreen && dynamic_world_frame_ == frame_number() &&
        dynamic_root_version_ == root_version(render_transform())) {
        center = dynamic_center_;
        extents = dynamic_extents_;
        return;
    }
    if (update_when_offscreen && pose_bounds(*this, false, center, extents)) {
        dynamic_world_frame_ = frame_number();
        dynamic_root_version_ = root_version(render_transform());
        dynamic_center_ = center;
        dynamic_extents_ = extents;
        return;
    }
    Renderer::compute_world_bounds(center, extents);
}

bool skin_vertices(const Mesh& mesh, const SkinnedMeshRenderer& skin, const Matrix4& world,
                   std::vector<SkinnedVertex>& vertices) {
    const auto& binds = mesh.bind_poses();
    const size_t count = std::min(binds.size(), skin.bone_ids.size());
    const MeshBlob *positions = mesh.channel(0), *normals = mesh.channel(1), *tangents = mesh.channel(2);
    const MeshBlob *weights = mesh.channel(12), *indices = mesh.channel(13);
    if (!positions || !indices || !count || !mesh.vertex_count() || !mesh.has_cpu_data()) return false;

    // Bind poses map mesh space into each joint's space. Cancel the object matrix that the
    // material will apply, so a moving root (even one outside the renderer) is applied once.
    const Matrix4 local = world.inverse();
    static std::vector<Bone> bones;
    bones.assign(count, Bone{});
    for (size_t i = 0; i < count; ++i) {
        auto* t = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        if (!t || t->is_destroyed()) continue;
        Bone& b = bones[i];
        b.pose = local * transform_local_to_world(t) * binds[i];
        if (normals) {
            const float* m = b.pose.m;
            if (m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f) {
                const float c00 = m[5] * m[10] - m[9] * m[6];
                const float c01 = -(m[1] * m[10] - m[9] * m[2]);
                const float c02 = m[1] * m[6] - m[5] * m[2];
                const float det = m[0] * c00 + m[4] * c01 + m[8] * c02;
                if (det != 0.0f) {
                    const float inv = 1.0f / det;
                    // Transpose of upper 3x3 inverse stored into b.normal (column-major):
                    b.normal.m[0] = c00 * inv;
                    b.normal.m[4] = c01 * inv;
                    b.normal.m[8] = c02 * inv;
                    b.normal.m[1] = -(m[4] * m[10] - m[8] * m[6]) * inv;
                    b.normal.m[5] = (m[0] * m[10] - m[8] * m[2]) * inv;
                    b.normal.m[9] = -(m[0] * m[6] - m[4] * m[2]) * inv;
                    b.normal.m[2] = (m[4] * m[9] - m[8] * m[5]) * inv;
                    b.normal.m[6] = -(m[0] * m[9] - m[8] * m[1]) * inv;
                    b.normal.m[10] = (m[0] * m[5] - m[4] * m[1]) * inv;
                } else {
                    b.normal = Matrix4::identity();
                }
            } else {
                const Matrix4 inv = b.pose.inverse();
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 3; ++c) b.normal.at(r, c) = inv.at(c, r);
            }
        }
        b.valid = true;
    }

    const size_t nv = size_t(mesh.vertex_count());
    vertices.resize(nv);
    const bool fast_pos = (positions->format == gfx::AttribFormat::Float32 && positions->dim == 3);
    const bool fast_nrm = (normals && normals->format == gfx::AttribFormat::Float32 && normals->dim == 3);
    const bool fast_tan = (tangents && tangents->format == gfx::AttribFormat::Float32 && tangents->dim == 4);
    const bool fast_wt = (weights && weights->format == gfx::AttribFormat::Float32 && weights->dim == 4);
    const bool fast_idx_u32 = (indices->format == gfx::AttribFormat::UInt32 || indices->format == gfx::AttribFormat::SInt32) && indices->dim == 4;
    const bool fast_idx_u16 = (indices->format == gfx::AttribFormat::UInt16 && indices->dim == 4);
    const bool fast_idx_u8 = (indices->format == gfx::AttribFormat::UInt8 && indices->dim == 4);
    const float* pos_f = fast_pos ? reinterpret_cast<const float*>(positions->data()) : nullptr;
    const float* nrm_f = fast_nrm ? reinterpret_cast<const float*>(normals->data()) : nullptr;
    const float* tan_f = fast_tan ? reinterpret_cast<const float*>(tangents->data()) : nullptr;
    const float* wt_f = fast_wt ? reinterpret_cast<const float*>(weights->data()) : nullptr;
    const uint32_t* idx_u32 = fast_idx_u32 ? reinterpret_cast<const uint32_t*>(indices->data()) : nullptr;
    const uint16_t* idx_u16 = fast_idx_u16 ? reinterpret_cast<const uint16_t*>(indices->data()) : nullptr;
    const uint8_t* idx_u8 = fast_idx_u8 ? reinterpret_cast<const uint8_t*>(indices->data()) : nullptr;
    const int n_inf = std::min<int>(4, indices->dim);
    const Bone* bones_p = bones.data();

    for (size_t v = 0; v < nv; ++v) {
        float p[4], n[4]{}, t[4]{}, w[4]{1, 0, 0, 0};
        if (fast_pos) {
            const float* src = pos_f + v * 3;
            p[0] = src[0]; p[1] = src[1]; p[2] = src[2];
        } else {
            positions->read_floats(v, p);
        }
        if (fast_nrm) {
            const float* src = nrm_f + v * 3;
            n[0] = src[0]; n[1] = src[1]; n[2] = src[2];
        } else if (normals) {
            normals->read_floats(v, n);
        }
        if (fast_tan) {
            const float* src = tan_f + v * 4;
            t[0] = src[0]; t[1] = src[1]; t[2] = src[2]; t[3] = src[3];
        } else if (tangents) {
            tangents->read_floats(v, t);
        }
        if (fast_wt) {
            const float* src = wt_f + v * 4;
            w[0] = src[0]; w[1] = src[1]; w[2] = src[2]; w[3] = src[3];
        } else if (weights) {
            weights->read_floats(v, w);
        }

        uint32_t bi[4]{};
        bool bi_ok[4]{};
        if (fast_idx_u32) {
            const uint32_t* src = idx_u32 + v * 4;
            for (int j = 0; j < 4; ++j) {
                bi[j] = src[j];
                bi_ok[j] = (src[j] < count);
            }
        } else if (fast_idx_u16) {
            const uint16_t* src = idx_u16 + v * 4;
            for (int j = 0; j < 4; ++j) {
                bi[j] = src[j];
                bi_ok[j] = (src[j] < count);
            }
        } else if (fast_idx_u8) {
            const uint8_t* src = idx_u8 + v * 4;
            for (int j = 0; j < 4; ++j) {
                bi[j] = src[j];
                bi_ok[j] = (src[j] < count);
            }
        } else {
            float ids[4]{};
            indices->read_floats(v, ids);
            for (int j = 0; j < n_inf; ++j) {
                if (ids[j] >= 0.0f && ids[j] < float(count)) {
                    bi[j] = uint32_t(ids[j]);
                    bi_ok[j] = true;
                }
            }
        }

        const Vector3 vp{p[0], p[1], p[2]};
        const Vector3 vn{n[0], n[1], n[2]};
        const Vector3 vt{t[0], t[1], t[2]};
        Vector3 pos{}, normal{}, tangent{};
        float sum = 0;
        for (int j = 0; j < n_inf; ++j) {
            const float wj = w[j];
            if (!(wj > 0.0f) || !bi_ok[j] || !std::isfinite(wj)) continue;
            const Bone& b = bones_p[bi[j]];
            if (!b.valid) continue;
            accumulate(pos, b.pose.point(vp), wj);
            if (normals) accumulate(normal, b.normal.vector(vn), wj);
            if (tangents) accumulate(tangent, b.pose.vector(vt), wj);
            sum += wj;
        }
        // Missing/destroyed joints leave their slots intact. Renormalize surviving influences
        // and keep the original vertex when none remain.
        if (sum == 0.0f) {
            vertices[v] = {vp, vn, {t[0], t[1], t[2], t[3]}};
            continue;
        }
        const float inv_sum = 1.0f / sum;
        if (tangents) tangent = unit(tangent);
        vertices[v] = {{pos.x * inv_sum, pos.y * inv_sum, pos.z * inv_sum}, normals ? unit(normal) : normal,
                       {tangent.x, tangent.y, tangent.z, t[3]}};
    }
    return true;
}

}  // namespace radical::render

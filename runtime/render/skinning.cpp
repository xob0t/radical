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
    std::vector<Bone> bones(count);
    for (size_t i = 0; i < count; ++i) {
        auto* t = fast_object_cast<Transform>(find_object(skin.bone_ids[i]));
        if (!t || t->is_destroyed()) continue;
        Bone& b = bones[i];
        b.pose = local * transform_local_to_world(t) * binds[i];
        if (normals) {
            const Matrix4 inv = b.pose.inverse();
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) b.normal.at(r, c) = inv.at(c, r);
        }
        b.valid = true;
    }

    vertices.resize(mesh.vertex_count());
    for (size_t v = 0; v < vertices.size(); ++v) {
        float p[4], n[4]{}, t[4]{}, ids[4], w[4]{1};  // one influence can omit BlendWeight
        positions->read_floats(v, p);
        if (normals) normals->read_floats(v, n);
        if (tangents) tangents->read_floats(v, t);
        indices->read_floats(v, ids);
        if (weights) weights->read_floats(v, w);
        Vector3 pos{}, normal{}, tangent{};
        float sum = 0;
        for (int j = 0; j < 4 && j < indices->dim; ++j) {
            if (!(w[j] > 0 && std::isfinite(w[j]) && ids[j] >= 0 && ids[j] < float(count))) continue;
            const Bone& b = bones[size_t(ids[j])];
            if (!b.valid) continue;
            accumulate(pos, b.pose.point({p[0], p[1], p[2]}), w[j]);
            if (normals) accumulate(normal, b.normal.vector({n[0], n[1], n[2]}), w[j]);
            if (tangents) accumulate(tangent, b.pose.vector({t[0], t[1], t[2]}), w[j]);
            sum += w[j];
        }
        // Missing/destroyed joints leave their slots intact. Renormalize surviving influences
        // and keep the original vertex when none remain.
        if (sum == 0) {
            vertices[v] = {{p[0], p[1], p[2]}, {n[0], n[1], n[2]}, {t[0], t[1], t[2], t[3]}};
            continue;
        }
        if (tangents) tangent = unit(tangent);
        vertices[v] = {{pos.x / sum, pos.y / sum, pos.z / sum}, normals ? unit(normal) : normal,
                       {tangent.x, tangent.y, tangent.z, t[3]}};
    }
    return true;
}

}  // namespace radical::render

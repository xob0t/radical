#include "render/skinning.h"

#include <algorithm>
#include <cmath>

#include "render/objects.h"
#include "render/renderer.h"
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

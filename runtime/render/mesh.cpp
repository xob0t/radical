// Mesh: channels and submeshes set from scripts, uploaded as one interleaved vertex stream.
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>

#include "assets/assets.h"
#include "core/log.h"
#include "render/objects.h"
#include "render/renderer.h"

namespace radical::render {

namespace {

gfx::Semantic channel_semantic(int ch, uint8_t& index) {
    index = 0;
    switch (ch) {
        case 0: return gfx::Semantic::Position;
        case 1: return gfx::Semantic::Normal;
        case 2: return gfx::Semantic::Tangent;
        case 3: return gfx::Semantic::Color;
        case 12: return gfx::Semantic::BlendWeight;
        case 13: return gfx::Semantic::BlendIndices;
    }
    index = uint8_t(ch - 4);
    return gfx::Semantic::TexCoord;
}

size_t element_size(const Mesh::Channel& c) { return gfx::attrib_format_bytes(c.format) * size_t(c.dim); }

bool read_position(const Mesh& m, uint32_t i, Vector3& p) {
    const Mesh::Channel& c = m.channels[0];
    if (!c.present || c.format != gfx::AttribFormat::Float32 || c.dim < 2 || i >= uint32_t(m.vertex_count)) return false;
    const float* f = reinterpret_cast<const float*>(c.data.data() + size_t(i) * element_size(c));
    p = {f[0], f[1], c.dim > 2 ? f[2] : 0.0f};
    return true;
}

void bounds_of(const Mesh& m, const std::vector<uint32_t>* idx, int base, Vector3& center, Vector3& extents) {
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool any = false;
    auto add = [&](uint32_t i) {
        Vector3 p;
        if (!read_position(m, i, p)) return;
        any = true;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    };
    if (idx)
        for (uint32_t i : *idx) add(uint32_t(int64_t(i) + base));
    else
        for (int i = 0; i < m.vertex_count; i++) add(uint32_t(i));
    if (!any) {
        center = extents = {0, 0, 0};
        return;
    }
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
}

}  // namespace

void Mesh::set_channel(int ch, gfx::AttribFormat format, int dim, const uint8_t* data, int count) {
    if (ch < 0 || ch >= 14) return;
    Channel& c = channels[ch];
    if (count <= 0) {
        if (ch == 0) {
            clear(false);
            return;
        }
        c = Channel();
        vertices_dirty = true;
        return;
    }
    if (ch == 0) {
        if (count != vertex_count) {
            // A new vertex count: other channels keep their data, cut or padded with zeros.
            for (int k = 1; k < 14; k++)
                if (channels[k].present) channels[k].data.resize(size_t(count) * element_size(channels[k]), 0);
            vertex_count = count;
        }
    } else if (count != vertex_count) {
        static int logged = 0;
        if (logged++ < 8)
            RWARN("mesh", "'%s': channel %d set with %d elements, but the mesh has %d vertices (ignored, as Unity does)",
                  name.c_str(), ch, count, vertex_count);
        return;
    }
    c.present = true;
    c.format = format;
    c.dim = dim;
    c.data.assign(data, data + size_t(count) * element_size(c));
    vertices_dirty = true;
}

void Mesh::set_indices(int submesh, int topology, const uint32_t* idx, int count, bool calc_bounds, int base_vertex) {
    for (int i = 0; i < count; i++)
        if (int64_t(idx[i]) + base_vertex >= vertex_count || int64_t(idx[i]) + base_vertex < 0) {
            RWARN("mesh", "'%s': failed setting triangles: index %u references vertex %lld of %d", name.c_str(), idx[i],
                  (long long)(int64_t(idx[i]) + base_vertex), vertex_count);
            return;
        }
    if (submesh < 0) {
        submeshes.resize(1);
        submesh = 0;
    } else if (size_t(submesh) >= submeshes.size()) {
        submeshes.resize(size_t(submesh) + 1);
    }
    SubMesh& s = submeshes[size_t(submesh)];
    s.topology = topology;
    s.indices.assign(idx, idx + count);
    s.base_vertex = base_vertex;
    bounds_of(*this, &s.indices, base_vertex, s.center, s.extents);
    if (calc_bounds) recalculate_bounds();
    indices_dirty = true;
}

void Mesh::recalculate_bounds() {
    if (submeshes.empty()) {
        bounds_of(*this, nullptr, 0, center, extents);
        return;
    }
    Vector3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    bool any = false;
    for (SubMesh& s : submeshes) {
        bounds_of(*this, &s.indices, s.base_vertex, s.center, s.extents);
        if (s.indices.empty()) continue;
        any = true;
        lo = {std::min(lo.x, s.center.x - s.extents.x), std::min(lo.y, s.center.y - s.extents.y),
              std::min(lo.z, s.center.z - s.extents.z)};
        hi = {std::max(hi.x, s.center.x + s.extents.x), std::max(hi.y, s.center.y + s.extents.y),
              std::max(hi.z, s.center.z + s.extents.z)};
    }
    if (!any) {
        center = extents = {0, 0, 0};
        return;
    }
    center = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    extents = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
}

void Mesh::recalculate_normals() {
    if (vertex_count <= 0) return;
    std::vector<float> n(size_t(vertex_count) * 3, 0.0f);
    for (const SubMesh& s : submeshes) {
        if (s.topology != 0) continue;
        for (size_t i = 0; i + 2 < s.indices.size(); i += 3) {
            uint32_t a = s.indices[i] + uint32_t(s.base_vertex), b = s.indices[i + 1] + uint32_t(s.base_vertex),
                     c = s.indices[i + 2] + uint32_t(s.base_vertex);
            Vector3 pa, pb, pc;
            if (!read_position(*this, a, pa) || !read_position(*this, b, pb) || !read_position(*this, c, pc)) continue;
            Vector3 u{pb.x - pa.x, pb.y - pa.y, pb.z - pa.z}, v{pc.x - pa.x, pc.y - pa.y, pc.z - pa.z};
            Vector3 f{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
            float len = std::sqrt(f.x * f.x + f.y * f.y + f.z * f.z);
            if (len <= 0) continue;
            for (uint32_t k : {a, b, c}) {
                n[k * 3] += f.x / len;
                n[k * 3 + 1] += f.y / len;
                n[k * 3 + 2] += f.z / len;
            }
        }
    }
    for (int i = 0; i < vertex_count; i++) {
        float* p = &n[size_t(i) * 3];
        float len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (len > 0) {
            p[0] /= len;
            p[1] /= len;
            p[2] /= len;
        }
    }
    set_channel(1, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(n.data()), vertex_count);
}

void Mesh::clear(bool keep_layout) {
    for (Channel& c : channels) {
        if (keep_layout) c.data.clear();
        else c = Channel();
    }
    vertex_count = 0;
    submeshes.clear();
    center = extents = {0, 0, 0};
    vertices_dirty = indices_dirty = true;
}

bool Mesh::upload() {
    gfx::Device* dev = device();
    if (!dev || vertex_count <= 0 || !channels[0].present) return false;
    if (vertices_dirty) {
        vertices_dirty = false;
        attribs.clear();
        uint32_t offset = 0;
        for (int ch = 0; ch < 14; ch++) {
            const Channel& c = channels[ch];
            if (!c.present) continue;
            gfx::VertexAttrib a;
            a.semantic = channel_semantic(ch, a.index);
            a.format = c.format;
            a.dim = uint8_t(c.dim);
            a.offset = uint16_t(offset);
            attribs.push_back(a);
            offset += uint32_t((element_size(c) + 3) & ~size_t(3));
        }
        stride = offset;
        std::vector<uint8_t> vtx(size_t(stride) * vertex_count, 0);
        size_t ai = 0;
        for (int ch = 0; ch < 14; ch++) {
            const Channel& c = channels[ch];
            if (!c.present) continue;
            size_t es = element_size(c);
            for (int v = 0; v < vertex_count; v++)
                std::memcpy(&vtx[size_t(v) * stride + attribs[ai].offset], &c.data[size_t(v) * es], es);
            ai++;
        }
        if (!vb || vb->size < vtx.size()) vb = dev->create_buffer(gfx::BufferKind::Vertex, vtx.size(), vtx.data());
        else dev->update_buffer(vb.get(), vtx.data(), vtx.size());
    }
    if (indices_dirty) {
        indices_dirty = false;
        index32 = vertex_count > 65536;
        std::vector<uint32_t> all;
        for (SubMesh& s : submeshes) {
            s.first_index = uint32_t(all.size());
            if (s.topology == 2) {  // quads: two triangles each
                for (size_t i = 0; i + 3 < s.indices.size(); i += 4) {
                    const uint32_t* q = &s.indices[i];
                    for (uint32_t k : {q[0], q[1], q[2], q[0], q[2], q[3]}) all.push_back(k);
                }
            } else {
                all.insert(all.end(), s.indices.begin(), s.indices.end());
            }
            s.index_count = uint32_t(all.size()) - s.first_index;
            for (uint32_t i : s.indices)
                if (int64_t(i) + s.base_vertex > 65535) index32 = true;
        }
        if (!all.empty()) {
            std::vector<uint8_t> bytes;
            if (index32) {
                bytes.resize(all.size() * 4);
                std::memcpy(bytes.data(), all.data(), bytes.size());
            } else {
                bytes.resize(all.size() * 2);
                for (size_t i = 0; i < all.size(); i++) {
                    uint16_t v = uint16_t(all[i]);
                    std::memcpy(&bytes[i * 2], &v, 2);
                }
            }
            if (!ib || ib->size < bytes.size()) ib = dev->create_buffer(gfx::BufferKind::Index, bytes.size(), bytes.data());
            else dev->update_buffer(ib.get(), bytes.data(), bytes.size());
        }
    }
    return vb != nullptr;
}

HeapBytes Mesh::native_bytes() const {
    HeapBytes h;
    h.add(sizeof(Mesh));
    h.add(string_heap_bytes(name));
    for (const Channel& c : channels) h.add(c.data.capacity());
    h.add(submeshes.capacity() * sizeof(SubMesh));
    for (const SubMesh& s : submeshes) h.add(s.indices.capacity() * sizeof(uint32_t));
    h.add(attribs.capacity() * sizeof(gfx::VertexAttrib));
    return h;
}

namespace {

// Meshes in the data: name only for now (T2D builds its meshes at run time).
Object* load_mesh(serialize::ObjectHandle h) {
    auto* m = new Mesh();
    m->name = assets::db().object_name(h);
    m->source = h;
    m->managed_class = render_classes().mesh;
    RWARN("mesh", "mesh asset '%s' loaded without geometry (serialized meshes are not decoded yet)", m->name.c_str());
    return m;
}

const bool g_registered = (assets::register_factory(ClassID::Mesh, load_mesh), true);

}  // namespace

}  // namespace radical::render

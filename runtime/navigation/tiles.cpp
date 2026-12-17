// Unity 2020 VAND v16 -> native Detour v7. The geometry and neighbours are already baked.
// Only Detour's link pool and runtime references are new.
#include "navigation/surface.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "DetourAlloc.h"
#include "DetourCommon.h"
#include "serialize/io.h"

namespace radical::navigation {
namespace {

using serialize::ByteReader;

bool read_point(ByteReader& in, float* v) {
    for (int i = 0; i < 3; ++i) {
        v[i] = in.f32();
        if (!std::isfinite(v[i]) || std::abs(v[i]) > kMaxCoordinate) return false;
    }
    return in.ok();
}

bool read_header(ByteReader& in, dtMeshHeader& h) {
    if (in.i32() != DT_NAVMESH_MAGIC || in.i32() != 16) return false;
    h.magic = DT_NAVMESH_MAGIC;
    h.version = DT_NAVMESH_VERSION;
    h.x = in.i32();
    h.y = in.i32();
    // Detour visits adjacent grid cells with signed +/- 1.
    if (std::abs(int64_t(h.x)) >= INT32_MAX || std::abs(int64_t(h.y)) >= INT32_MAX || in.i32() != 0) return false;
    h.offMeshBase = h.polyCount = in.i32();
    h.vertCount = in.i32();
    h.detailMeshCount = in.i32();
    h.detailVertCount = in.i32();
    h.detailTriCount = in.i32();
    h.bvNodeCount = in.i32();
    if (h.polyCount < 1 || h.polyCount >= DT_EXT_LINK || h.vertCount < 3 || h.vertCount > UINT16_MAX ||
        h.detailMeshCount != h.polyCount || h.detailVertCount < 0 || h.detailVertCount > 255 * h.polyCount ||
        h.detailTriCount < h.polyCount || h.detailTriCount > 255 * h.polyCount ||
        h.bvNodeCount < 0 || h.bvNodeCount > 2 * h.polyCount) return false;
    if (!read_point(in, h.bmin) || !read_point(in, h.bmax)) return false;
    h.bvQuantFactor = in.f32();
    if (!std::isfinite(h.bvQuantFactor) || (h.bvNodeCount && h.bvQuantFactor <= 0)) return false;
    for (int i = 0; i < 3; ++i) {
        if (h.bmin[i] > h.bmax[i]) return false;
        // queryPolygons quantizes the upper bound with +1 before casting to uint16.
        if (h.bvNodeCount && (h.bmax[i] - h.bmin[i]) * h.bvQuantFactor >= UINT16_MAX) return false;
    }
    const size_t bytes = 12 * h.vertCount + 32 * h.polyCount + 12 * h.detailMeshCount +
                         12 * h.detailVertCount + 8 * h.detailTriCount + 16 * h.bvNodeCount;
    return in.ok() && in.remaining() == bytes;
}

bool read_poly(ByteReader& in, dtMeshHeader& h, dtPoly& p, int index) {
    for (auto& v : p.verts) v = in.u16();
    for (auto& n : p.neis) n = in.u16();
    const uint32_t flags = in.u32();
    p.vertCount = in.u8();
    const unsigned area = in.u8();
    if (in.u16() || area >= 32 || flags != (1u << area) || p.vertCount < 3 ||
        p.vertCount > DT_VERTS_PER_POLYGON) return false;
    p.firstLink = DT_NULL_LINK;
    p.flags = 1;  // passFilter uses the full Unity area bit, not Detour's 16-bit include mask.
    p.setArea(area);
    p.setType(DT_POLYTYPE_GROUND);
    h.maxLinkCount += p.vertCount;
    for (int i = 0; i < p.vertCount; ++i) {
        if (p.verts[i] >= h.vertCount) return false;
        for (int j = 0; j < i; ++j)
            if (p.verts[i] == p.verts[j]) return false;
        const unsigned n = p.neis[i];
        if (n & DT_EXT_LINK) {
            if ((n & ~6u) != DT_EXT_LINK) return false;  // cardinal portals only
            h.maxLinkCount += 2;
        } else if (n > unsigned(h.polyCount) || n == unsigned(index + 1)) return false;
    }
    return true;
}

// Match addTile's layout on this build, not the layout of a serialized Unity tile.
template <class T> int bytes(int count) { return dtAlign4(int(sizeof(T)) * count); }

bool add_tile(dtNavMesh& mesh, const Bake& bake, const std::vector<uint8_t>& blob, dtMeshHeader h) {
    h.walkableHeight = bake.height;
    h.walkableRadius = bake.radius;
    h.walkableClimb = bake.climb;
    ByteReader in(blob.data(), blob.size());
    in.seek(72 + 12 * h.vertCount);
    std::vector<dtPoly> polys(h.polyCount);
    for (int i = 0; i < h.polyCount; ++i)
        if (!read_poly(in, h, polys[i], i)) return false;

    const int size = bytes<dtMeshHeader>(1) + bytes<float>(3 * h.vertCount) + bytes<dtPoly>(h.polyCount) +
                     bytes<dtLink>(h.maxLinkCount) + bytes<dtPolyDetail>(h.detailMeshCount) +
                     bytes<float>(3 * h.detailVertCount) + bytes<uint8_t>(4 * h.detailTriCount) +
                     bytes<dtBVNode>(h.bvNodeCount);
    std::unique_ptr<unsigned char, decltype(&dtFree)> data(
        static_cast<unsigned char*>(dtAlloc(size, DT_ALLOC_PERM)), dtFree);
    if (!data) return false;
    std::memset(data.get(), 0, size);
    auto* out = data.get();
    *dtGetThenAdvanceBufferPointer<dtMeshHeader>(out, bytes<dtMeshHeader>(1)) = h;
    auto* verts = dtGetThenAdvanceBufferPointer<float>(out, bytes<float>(3 * h.vertCount));
    ByteReader positions(blob.data() + 72, 12 * h.vertCount);
    // Recast reconstructs vertices from bmin + grid * cell_size, which can overshoot bmax by ~1 ULP.
    const float bound_eps = std::max(1e-4f, bake.cell_size * 0.01f);
    for (int i = 0; i < h.vertCount; ++i) {
        if (!read_point(positions, verts + 3 * i)) return false;
        for (int j = 0; j < 3; ++j)
            if (verts[3 * i + j] < h.bmin[j] - bound_eps || verts[3 * i + j] > h.bmax[j] + bound_eps) return false;
    }
    for (const auto& p : polys) {
        for (int i = 0; i < p.vertCount; ++i) {
            if (!(p.neis[i] & DT_EXT_LINK)) continue;
            // Detour divides by the portal span along the tile border.
            const int axis = p.neis[i] & 2 ? 0 : 2;
            const int next = (i + 1) % p.vertCount;
            if (verts[3 * p.verts[i] + axis] == verts[3 * p.verts[next] + axis]) return false;
        }
    }
    std::memcpy(out, polys.data(), sizeof(dtPoly) * h.polyCount);
    out += bytes<dtPoly>(h.polyCount) + bytes<dtLink>(h.maxLinkCount);
    auto* details = dtGetThenAdvanceBufferPointer<dtPolyDetail>(out, bytes<dtPolyDetail>(h.polyCount));
    for (int i = 0; i < h.polyCount; ++i) {
        auto& d = details[i];
        d.vertBase = in.u32();
        d.triBase = in.u32();
        const unsigned nv = in.u16(), nt = in.u16();
        if (nv > UINT8_MAX || !nt || nt > UINT8_MAX ||
            uint64_t(d.vertBase) + nv > unsigned(h.detailVertCount) ||
            uint64_t(d.triBase) + nt > unsigned(h.detailTriCount)) return false;
        d.vertCount = uint8_t(nv);
        d.triCount = uint8_t(nt);
    }
    auto* extra = dtGetThenAdvanceBufferPointer<float>(out, bytes<float>(3 * h.detailVertCount));
    for (int i = 0; i < h.detailVertCount; ++i)
        if (!read_point(in, extra + 3 * i)) return false;
    auto* tris = dtGetThenAdvanceBufferPointer<uint8_t>(out, bytes<uint8_t>(4 * h.detailTriCount));
    for (int i = 0; i < h.detailTriCount * 4; ++i) {
        const unsigned value = in.u16();
        if (value > UINT8_MAX) return false;
        tris[i] = uint8_t(value);
    }
    for (int i = 0; i < h.polyCount; ++i) {
        const auto& d = details[i];
        const int n = polys[i].vertCount + d.vertCount;
        bool boundary = false;
        for (int j = 0; j < d.triCount; ++j) {
            const auto* t = tris + 4 * (d.triBase + j);
            if (t[0] >= n || t[1] >= n || t[2] >= n || (t[3] & ~0x15)) return false;
            boundary |= t[3] != 0;
        }
        // closestPointOnPoly needs at least one detail boundary edge outside the polygon.
        if (!boundary) return false;
    }
    auto* bv = dtGetThenAdvanceBufferPointer<dtBVNode>(out, bytes<dtBVNode>(h.bvNodeCount));
    for (int i = 0; i < h.bvNodeCount; ++i) {
        auto& node = bv[i];
        for (auto& v : node.bmin) v = in.u16();
        for (auto& v : node.bmax) v = in.u16();
        node.i = in.i32();
        if (node.i >= h.polyCount || node.i < i - h.bvNodeCount) return false;
        for (int j = 0; j < 3; ++j)
            if (node.bmin[j] > node.bmax[j]) return false;
    }
    if (!in.ok() || in.remaining() || dtStatusFailed(mesh.addTile(data.get(), size, DT_TILE_FREE_DATA, 0, nullptr)))
        return false;
    data.release();
    return true;
}

}  // namespace

std::unique_ptr<Surface> decode(const Bake& bake) {
    dtNavMeshParams params{};  // local origin zero, even when the outer tile bounds are clipped
    params.tileWidth = params.tileHeight = bake.tile_size * bake.cell_size;
    if (bake.tiles.empty() || bake.tiles.size() > (1u << 22) || bake.tile_size <= 0 ||
        !std::isfinite(params.tileWidth) || params.tileWidth <= 0 ||
        !std::isfinite(bake.height) || bake.height <= 0 || !std::isfinite(bake.radius) || bake.radius < 0 ||
        !std::isfinite(bake.climb) || bake.climb < 0) return {};
    params.maxTiles = int(bake.tiles.size());
    std::vector<dtMeshHeader> headers(params.maxTiles);
    int nodes = 0;
    for (size_t i = 0; i < bake.tiles.size(); ++i) {
        ByteReader in(bake.tiles[i].data(), bake.tiles[i].size());
        if (!read_header(in, headers[i])) return {};
        params.maxPolys = std::max(params.maxPolys, headers[i].polyCount);
        nodes = std::min(65535, nodes + headers[i].polyCount);
    }
    // The 32-bit reference needs at least ten salt bits.
    if (dtIlog2(dtNextPow2(params.maxTiles)) + dtIlog2(dtNextPow2(params.maxPolys)) > 22) return {};
    auto s = std::make_unique<Surface>();
    const auto& q = bake.rotation;
    const float length_sq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(std::abs(length_sq - 1) < 0.001f) || !std::isfinite(bake.position.x) ||
        !std::isfinite(bake.position.y) || !std::isfinite(bake.position.z)) return {};
    s->rotation = q;
    s->position = bake.position;
    s->agent_type = bake.agent_type;
    s->height = bake.height;
    s->radius = bake.radius;
    s->nodes = std::max(4, nodes);
    std::fill_n(s->costs, 32, 1.0f);
    if (dtStatusFailed(s->mesh.init(&params))) return {};
    for (size_t i = 0; i < bake.tiles.size(); ++i)
        if (!add_tile(s->mesh, bake, bake.tiles[i], headers[i])) return {};
    if (dtStatusFailed(s->query.init(&s->mesh, s->nodes))) return {};
    return s;
}

}  // namespace radical::navigation

// Subtract stationary boxes from the baked walkable surface. Detour still performs
// projection, corridor search (including area costs) and string pulling.
#include "navigation/surface.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "DetourAlloc.h"
#include "DetourCommon.h"
#include "core/log.h"

namespace radical::navigation {
namespace {

// Keep intersections in double precision until the new tiles are packed. The same
// seam can be split in opposite directions and at different points on either side.
struct Point { double x, y, z; };
using Polygon = std::vector<Point>;

Point point(const float* p) { return {p[0], p[1], p[2]}; }

struct Plane {
    double x, y, z, limit;
    double distance(Point p) const { return p.x*x + p.y*y + p.z*z - limit; }
};
using Cutter = std::array<Plane, 6>;

Cutter local_box(const Surface& s, const CarveBox& box) {
    const auto c = s.local(box.center);
    const auto q = s.rotation;
    const auto axis = rotate(Quaternion{-q.x, -q.y, -q.z, q.w} * box.rotation, {1, 0, 0});
    const double len = std::hypot(axis.x, axis.z);
    const double x = len > 0 ? axis.x / len : 1, z = len > 0 ? axis.z / len : 0;
    const double u = c.x*x + c.z*z, v = c.z*x - c.x*z;
    const double w = double(box.half_extents.x) + s.radius, d = double(box.half_extents.z) + s.radius;
    // A foot position is blocked if the agent's vertical interval overlaps the box.
    return {{{x, 0, z, u+w}, {-x, 0, -z, w-u}, {-z, 0, x, v+d}, {z, 0, -x, d-v},
             {0, 1, 0, double(c.y) + box.half_extents.y},
             {0, -1, 0, box.half_extents.y - double(c.y) + s.height}}};
}

bool overlaps(const Cutter& cutter, const dtMeshHeader& h) {
    for (const auto& plane : cutter) {
        const Point p{(plane.x < 0 ? h.bmax : h.bmin)[0], (plane.y < 0 ? h.bmax : h.bmin)[1],
                      (plane.z < 0 ? h.bmax : h.bmin)[2]};
        if (plane.distance(p) >= 0) return false;
    }
    return true;
}

double area(const Polygon& p) {
    double a = 0;
    for (size_t i = 2; i < p.size(); ++i)
        a += (p[i].x - p[0].x)*(p[i-1].z - p[0].z) - (p[i].z - p[0].z)*(p[i-1].x - p[0].x);
    return a;
}

// Each plane peels off a convex outside piece. Only discard the final intersection,
// and don't keep artificial seams if the box missed the polygon.
bool subtract(const Polygon& p, const Cutter& box, std::vector<Polygon>& result) {
    for (const auto& plane : box)
        if (std::none_of(p.begin(), p.end(), [&](Point a) { return plane.distance(a) < 0; })) return false;
    const auto before = result.size();
    Polygon rest = p;
    for (const auto& plane : box) {
        Polygon inside, outside;
        Point a = rest.back();
        double da = plane.distance(a);
        for (Point b : rest) {
            const double db = plane.distance(b);
            if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                const double t = da / (da - db);
                const Point cut{a.x + (b.x-a.x)*t, a.y + (b.y-a.y)*t, a.z + (b.z-a.z)*t};
                inside.push_back(cut);
                outside.push_back(cut);
            }
            if (db <= 0) inside.push_back(b);
            if (db >= 0) outside.push_back(b);
            a = b;
            da = db;
        }
        if (area(inside) <= 1e-12) {
            result.resize(before);
            return false;
        }
        if (area(outside) > 1e-12) result.push_back(std::move(outside));
        rest = std::move(inside);
    }
    return true;
}

struct Piece {
    Polygon vertices;
    int source;
    bool original;
};

struct Tile {
    const dtMeshTile* baked;
    std::vector<Piece> pieces;
    std::vector<size_t> first;  // piece range for each baked polygon
    dtTileRef base = 0;
    bool changed = false;
};

bool clip_poly(Tile& out, int index, const std::vector<Cutter>& boxes) {
    const auto& tile = *out.baked;
    const auto& poly = tile.polys[index];
    const auto& detail = tile.detailMeshes[index];
    Polygon hull;
    for (int j = 0; j < poly.vertCount; ++j) hull.push_back(point(tile.verts + 3 * poly.verts[j]));
    if (boxes.empty()) {
        out.pieces.push_back({std::move(hull), index, true});
        return false;
    }

    // Keep flat polygons whole. On slopes use the actual height field, including
    // extra detail vertices, so the top and bottom planes can split the walkable face.
    std::vector<Polygon> pieces;
    if (!detail.vertCount && std::all_of(hull.begin(), hull.end(), [&](Point p) { return p.y == hull[0].y; })) {
        pieces.push_back(hull);
    } else {
        for (int j = 0; j < detail.triCount; ++j) {
            const auto* t = tile.detailTris + 4 * (detail.triBase + j);
            Polygon tri;
            for (int k = 0; k < 3; ++k)
                tri.push_back(t[k] < poly.vertCount ? hull[t[k]] :
                    point(tile.detailVerts + 3 * (detail.vertBase + t[k] - poly.vertCount)));
            if (area(tri) < 0) std::swap(tri[1], tri[2]);
            if (area(tri) > 0) pieces.push_back(std::move(tri));
        }
    }

    bool changed = false;
    std::vector<Polygon> next;
    for (const auto& box : boxes) {
        next.clear();
        for (auto& p : pieces) {
            if (subtract(p, box, next)) changed = true;
            else next.push_back(std::move(p));
        }
        pieces.swap(next);
    }
    if (!changed) {
        out.pieces.push_back({std::move(hull), index, true});
        return false;
    }
    for (auto& p : pieces) {
        // Split large convex remnants into a fan within Detour's vertex limit.
        while (p.size() > DT_VERTS_PER_POLYGON) {
            out.pieces.push_back({Polygon(p.begin(), p.begin() + DT_VERTS_PER_POLYGON), index, false});
            p.erase(p.begin()+1, p.begin() + DT_VERTS_PER_POLYGON - 1);
        }
        out.pieces.push_back({std::move(p), index, false});
    }
    return true;
}

// Find the common interval of oppositely directed edges. A long edge can meet
// several short ones (T-junctions). Round spans inward to Detour's byte limits
// so a funnel corner can't project past a newly cut wall.
void connect(const Polygon& p, const Tile& target, int source, dtPolyRef self, std::vector<dtLink>& links,
             CarvedMesh& result) {
    for (size_t i = target.first[source]; i < target.first[source+1]; ++i) {
        const auto ref = target.base | dtPolyRef(i);
        if (ref == self) continue;
        const auto& other = target.pieces[i].vertices;
        for (size_t j = 0; j < p.size(); ++j) {
            const auto a = p[j], b = p[(j+1) % p.size()];
            const double x = b.x-a.x, z = b.z-a.z, len2 = x*x + z*z;
            if (len2 <= 1e-16) continue;
            auto aligned = [&](Point c) {
                const double cross = x*(c.z-a.z) - z*(c.x-a.x);
                return cross*cross <= 1e-16 * len2;
            };
            auto along = [&](Point c) { return ((c.x-a.x)*x + (c.z-a.z)*z) / len2; };
            for (size_t k = 0; k < other.size(); ++k) {
                const auto c = other[k], d = other[(k+1) % other.size()];
                if (!aligned(c) || !aligned(d)) continue;
                const double lo = std::max(0., along(d)), hi = std::min(1., along(c));
                if (hi - lo <= 1e-9) continue;
                const int first = int(std::ceil(lo*255 - 1e-7)), last = int(std::floor(hi*255 + 1e-7));
                if (first > last) continue;
                // Side zero enables sub-edge limits in getPortalPoints without
                // giving the same polygon multiple search states.
                links.push_back({ref, DT_NULL_LINK, uint8_t(j), 0, uint8_t(first), uint8_t(last)});
                // getPolyWallSegments uses these rounded limits as the ends
                // of solid walls. Keep the two matching unrounded vertices
                // from the opposite edge, even when several portals abut.
                auto remember = [&](int limit, Point vertex, bool start) {
                    if (limit == 0 || limit == 255) return;
                    float v[3], from[]{float(a.x), 0, float(a.z)}, to[]{float(b.x), 0, float(b.z)};
                    dtVlerp(v, from, to, limit / 255.f);
                    result.wall_ends[self].push_back({{v[0], v[2]}, {float(vertex.x), float(vertex.z)}, start});
                };
                remember(first, d, false);
                remember(last, c, true);
            }
        }
    }
}

std::vector<dtLink> portals(const dtNavMesh& mesh, const Tile& tile, const std::vector<Tile>& tiles,
                            std::vector<unsigned>& heads, CarvedMesh& result) {
    std::vector<dtLink> links;
    for (size_t i = 0; i < tile.pieces.size(); ++i) {
        const auto& piece = tile.pieces[i];
        const auto self = tile.base | dtPolyRef(i);
        const size_t begin = links.size();
        connect(piece.vertices, tile, piece.source, self, links, result);
        // Only reconnect baked neighbours. Coincident edges of disconnected
        // islands (or stacked floors) must never open up just because we cut.
        const auto& poly = tile.baked->polys[piece.source];
        for (unsigned j = poly.firstLink; j != DT_NULL_LINK; j = tile.baked->links[j].next) {
            auto link = tile.baked->links[j];
            const auto& target = tiles[mesh.decodePolyIdTile(link.ref)];
            const auto index = mesh.decodePolyIdPoly(link.ref);
            const auto first = target.first[index];
            if (first == target.first[index+1]) continue;
            if (piece.original && target.pieces[first].original) {
                link.ref = target.base | dtPolyRef(first);
                links.push_back(link);
            } else {
                connect(piece.vertices, target, index, self, links, result);
            }
        }
        unsigned head = DT_NULL_LINK;
        for (size_t j = links.size(); j > begin; --j) {
            links[j-1].next = head;
            head = unsigned(j-1);
        }
        heads.push_back(head);
    }
    return links;
}

// Match the native addTile layout used by tiles.cpp. Retain the bake's shared
// vertices and detail data for uncut faces and append fans for new convex faces.
bool add_tile(QueryMesh& result, const Tile& tile, const std::vector<dtLink>& links,
              const std::vector<unsigned>& heads) {
    const auto& old = *tile.baked;
    dtMeshHeader h = *old.header;
    h.polyCount = h.detailMeshCount = h.offMeshBase = int(tile.pieces.size());
    if (tile.changed) h.bvNodeCount = 0;
    h.maxLinkCount = std::max(1, int(links.size()));
    for (const auto& p : tile.pieces) {
        if (p.original) continue;
        h.vertCount += int(p.vertices.size());
        h.detailTriCount += int(p.vertices.size()) - 2;
    }
    if (h.vertCount > UINT16_MAX) return false;
    const int size = int(sizeof(h) + 12 * h.vertCount + sizeof(dtPoly) * h.polyCount +
                         sizeof(dtLink) * h.maxLinkCount + sizeof(dtPolyDetail) * h.detailMeshCount +
                         12 * h.detailVertCount + 4 * h.detailTriCount + sizeof(dtBVNode) * h.bvNodeCount);
    std::unique_ptr<unsigned char, decltype(&dtFree)> data(
        static_cast<unsigned char*>(dtAlloc(size, DT_ALLOC_PERM)), dtFree);
    if (!data) return false;
    std::memset(data.get(), 0, size);
    auto* out = data.get();
    *dtGetThenAdvanceBufferPointer<dtMeshHeader>(out, sizeof(h)) = h;
    auto* verts = dtGetThenAdvanceBufferPointer<float>(out, 12 * h.vertCount);
    auto* polys = dtGetThenAdvanceBufferPointer<dtPoly>(out, int(sizeof(dtPoly)) * h.polyCount);
    auto* pool = dtGetThenAdvanceBufferPointer<dtLink>(out, int(sizeof(dtLink)) * h.maxLinkCount);
    auto* details = dtGetThenAdvanceBufferPointer<dtPolyDetail>(out, int(sizeof(dtPolyDetail)) * h.detailMeshCount);
    auto* extra = dtGetThenAdvanceBufferPointer<float>(out, 12 * h.detailVertCount);
    auto* tris = out;
    int nv = old.header->vertCount, nt = old.header->detailTriCount;
    std::memcpy(verts, old.verts, 12 * nv);
    std::memcpy(extra, old.detailVerts, 12 * h.detailVertCount);
    std::memcpy(tris, old.detailTris, 4 * nt);
    if (h.bvNodeCount) std::memcpy(tris + 4 * nt, old.bvTree, sizeof(dtBVNode) * h.bvNodeCount);
    for (int i = 0; i < h.polyCount; ++i) {
        const auto& p = tile.pieces[i];
        auto& poly = polys[i];
        poly = old.polys[p.source];
        std::fill_n(poly.neis, DT_VERTS_PER_POLYGON, 0);
        if (p.original) {
            details[i] = old.detailMeshes[p.source];
            continue;
        }
        poly.vertCount = uint8_t(p.vertices.size());
        for (int j = 0; j < poly.vertCount; ++j) {
            const auto v = p.vertices[j];
            dtVset(verts + 3 * nv, float(v.x), float(v.y), float(v.z));
            poly.verts[j] = uint16_t(nv++);
        }
        details[i] = {0, unsigned(nt), 0, uint8_t(poly.vertCount-2)};
        for (int j = 2; j < poly.vertCount; ++j) {
            auto* t = tris + 4 * nt++;
            t[0] = 0;
            t[1] = uint8_t(j-1);
            t[2] = uint8_t(j);
            t[3] = 4 | (j == 2 ? 1 : 0) | (j == poly.vertCount-1 ? 16 : 0);
        }
    }
    if (dtStatusFailed(result.mesh.addTile(data.get(), size, DT_TILE_FREE_DATA, tile.base, nullptr))) return false;
    data.release();
    // addTile initializes the link pool. All tiles in this snapshot have empty
    // neis arrays, so subsequent addTile calls cannot alter our explicit links.
    std::copy(links.begin(), links.end(), pool);
    for (int i = 0; i < h.polyCount; ++i) polys[i].firstLink = heads[i];
    result.nodes = std::min(65535, result.nodes + h.polyCount);
    return true;
}

}  // namespace

void CarvedMesh::restore_wall_ends(dtPolyRef ref, float* segments, int count) const {
    const auto it = wall_ends.find(ref);
    if (it == wall_ends.end()) return;
    // Match only endpoints emitted by Detour after area filtering. A
    // filtered-out neighbour must still close its entire portal.
    for (int i = 0; i < count * 2; ++i) {
        float* p = segments + 3 * i;
        for (const auto& end : it->second) {
            if (end.start == (i % 2 == 0) && p[0] == end.packed.x && p[2] == end.packed.y) {
                p[0] = end.exact.x;
                p[2] = end.exact.y;
                break;
            }
        }
    }
}

// Test the actual funnel segments, not just their containing polygons. Use
// the full XZ footprint even on slopes, where corner heights do not describe
// the intervening detail triangles. An uncertain route uses the carved query.
bool path_clear(const Surface& surface, const std::vector<CarveBox>& boxes, const float* points, int count) {
    for (const auto& box : boxes) {
        const auto cutter = local_box(surface, box);
        for (int i = 1; i < count; ++i) {
            const Point a = point(points + 3*(i-1)), b = point(points + 3*i);
            double lo = 0, hi = 1;
            for (int j = 0; j < 4; ++j) {
                const double da = cutter[j].distance(a), db = cutter[j].distance(b);
                if (da > 0 && db > 0) {
                    hi = -1;
                    break;
                }
                if (da > 0) lo = std::max(lo, da / (da-db));
                if (db > 0) hi = std::min(hi, da / (da-db));
            }
            if (lo <= hi) return false;
        }
    }
    return true;
}

std::unique_ptr<CarvedMesh> carve(const Surface& surface, const std::vector<CarveBox>& boxes) {
    if (boxes.empty()) return {};
    std::vector<Cutter> cutters;
    for (const auto& b : boxes) cutters.push_back(local_box(surface, b));
    auto params = *surface.mesh.getParams();
    std::vector<Tile> tiles(params.maxTiles);
    std::vector<Cutter> nearby;
    bool changed = false;
    for (int i = 0; i < params.maxTiles; ++i) {
        auto& tile = tiles[i];
        tile.baked = surface.mesh.getTile(i);
        nearby.clear();
        for (const auto& cutter : cutters)
            if (overlaps(cutter, *tile.baked->header)) nearby.push_back(cutter);
        for (int j = 0; j < tile.baked->header->polyCount; ++j) {
            tile.first.push_back(tile.pieces.size());
            tile.changed |= clip_poly(tile, j, nearby);
        }
        changed |= tile.changed;
        tile.first.push_back(tile.pieces.size());
        params.maxPolys = std::max(params.maxPolys, int(tile.pieces.size()));
    }
    if (!changed) return {};

    // As in decode(), leave ten salt bits in a 32-bit Detour reference. A
    // failed rebuild must not expose the original walkable floor through boxes.
    auto result = std::make_unique<CarvedMesh>();
    if (dtIlog2(dtNextPow2(params.maxTiles)) + dtIlog2(dtNextPow2(params.maxPolys)) > 22 ||
        dtStatusFailed(result->mesh.init(&params))) {
        RWARN("navmesh", "cannot allocate carved mesh");
        return std::make_unique<CarvedMesh>();
    }
    for (int i = 0; i < params.maxTiles; ++i) tiles[i].base = result->mesh.encodePolyId(1, i, 0);
    result->sources.reserve(tiles.size());
    for (const auto& tile : tiles) {
        auto& refs = result->sources.emplace_back();
        if (tile.pieces.empty()) continue;
        const auto base = surface.mesh.getPolyRefBase(tile.baked);
        refs.reserve(tile.pieces.size());
        for (const auto& piece : tile.pieces) refs.push_back(base | dtPolyRef(piece.source));
        std::vector<unsigned> heads;
        const auto links = portals(surface.mesh, tile, tiles, heads, *result);
        if (!add_tile(*result, tile, links, heads)) {
            RWARN("navmesh", "cannot build carved tile");
            return std::make_unique<CarvedMesh>();
        }
    }
    // Only restore neighbour flags after every addTile. Doing this sooner
    // would let Detour connect tiles a second time. Wall queries use neis
    // to distinguish solid edges from portals, even with explicit links.
    for (const auto& tile : tiles) {
        if (tile.pieces.empty()) continue;
        const auto* active = result->mesh.getTileByRef(tile.base);
        for (int i = 0; i < active->header->polyCount; ++i) {
            auto& poly = active->polys[i];
            for (unsigned j = poly.firstLink; j != DT_NULL_LINK; j = active->links[j].next) {
                auto& link = active->links[j];
                // Use the link spans for split edges and T-junctions. An
                // original internal link covers the whole edge implicitly.
                poly.neis[link.edge] = DT_EXT_LINK;
                if (link.side == 0xff) link.bmax = 255;
            }
        }
    }
    if (result->nodes) {
        result->nodes = std::max(4, result->nodes);
        if (dtStatusFailed(result->query.init(&result->mesh, result->nodes))) {
            RWARN("navmesh", "cannot allocate carved query");
            return std::make_unique<CarvedMesh>();
        }
    }
    return result;
}

}  // namespace radical::navigation

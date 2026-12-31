#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <utility>

#include "navigation/surface.h"
#include "navigation/obstacle.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::navigation;

namespace {
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); std::exit(1); \
} } while (false)

using Blob = std::vector<uint8_t>;

// One clockwise quad, with a clipped left edge on tile zero. Portals use Detour side numbers.
Blob tile(int x, int z, unsigned portals, int area = 0, float height = 0, float rise = 0) {
    Blob b;
    auto u16 = [&](uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); };
    auto u32 = [&](uint32_t v) { u16(uint16_t(v)); u16(uint16_t(v >> 16)); };
    auto f32 = [&](float v) { uint32_t bits; std::memcpy(&bits, &v, 4); u32(bits); };
    const float left = x == 0 ? 1 : 2*x, right = 2*x + 2, bottom = 2*z, top = bottom + 2;
    auto point = [&](float a, float c) { f32(a); f32(a == left ? height : height + rise); f32(c); };
    for (int v : {0x444e4156, 16, x, z, 0, 1, 4, 1, 0, 2, 1}) u32(v);
    point(left, bottom); point(right, top); f32(10);
    point(left, bottom); point(left, top); point(right, top); point(right, bottom);
    for (int v : {0, 1, 2, 3, 0, 0}) u16(v);
    for (int side : {4, 2, 0, 6}) u16(portals & (1u << side) ? 0x8000 | side : 0);
    u16(0); u16(0);
    u32(1u << area); u16(4 | area << 8); u16(0);
    u32(0); u32(0); u16(0); u16(2);
    for (int v : {0, 1, 2, 5, 0, 2, 3, 20}) u16(v);
    for (int v : {0, 0, 0, 20, int(rise*10), 20}) u16(v);
    u32(0);
    return b;
}

Bake floor_bake() {
    Bake b;
    b.height = 2;
    b.radius = 0.3f;
    b.climb = 0.4f;
    b.cell_size = 0.25f;
    b.tile_size = 8;
    b.tiles = {tile(0, 0, 1), tile(1, 0, 16 | 4, 31), tile(1, 1, 64), tile(3, 1, 0)};
    return b;
}

void malformed() {
    auto b = floor_bake();
    CHECK(decode(b));
    // Bad magic/version, unknown layer, counts, non-finite vertices, indices, neighbours,
    // area encoding, detail bases/counts, truncated indices and invalid BV leaves/escapes.
    for (auto [offset, byte] : {std::pair<int, int>{0, 0}, {4, 7}, {16, 1}, {23, 255}, {28, 0},
                                {75, 127}, {120, 4}, {122, 0}, {132, 1}, {132, 2}, {136, 2}, {136, 7}, {144, 2}, {148, 7},
                                {152, 1}, {156, 1}, {161, 1}, {163, 1}, {164, 4}, {192, 1}, {195, 128}}) {
        auto bad = b;
        bad.tiles[0][offset] = uint8_t(byte);
        CHECK(!decode(bad));
    }
    auto bad = b;
    bad.tiles[0][170] = bad.tiles[0][178] = 0;
    CHECK(!decode(bad));  // no boundary for closestPointOnPoly
    bad = b;
    bad.tiles[0].pop_back();
    CHECK(!decode(bad));
    bad.tiles[0].resize(10);
    CHECK(!decode(bad));
    bad = b;
    bad.tiles.push_back(b.tiles.front());
    CHECK(!decode(bad));  // duplicate cell after several successful addTile calls
    b.cell_size = 0;
    CHECK(!decode(b));
}

constexpr Vector3 start{1.25f, 0, 0.25f}, end{2.25f, 0, 3.75f};

template <typename T> T binding(const char* name) {
    auto* fn = icalls::registered_for_test(name);
    CHECK(fn);
    return reinterpret_cast<T>(fn);
}

void handles() {
    auto create = binding<intptr_t(*)()>("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()");
    auto destroy = binding<void(*)(intptr_t)>("UnityEngine.AI.NavMeshPath::DestroyNavMeshPath(System.IntPtr)");
    auto clear = binding<void(*)(intptr_t)>("UnityEngine.AI.NavMeshPath::ClearCornersInternal_Injected(System.IntPtr)");
    auto status = binding<int(*)(intptr_t)>("UnityEngine.AI.NavMeshPath::get_status_Injected(System.IntPtr)");
    auto calculate = binding<bool(*)(const Vector3*, const Vector3*, int, intptr_t)>(
        "UnityEngine.AI.NavMesh::CalculatePathInternal_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Int32,System.IntPtr)");
    auto copy = binding<int(*)(intptr_t, managed::BlittableArrayWrapper*)>(
        "UnityEngine.AI.NavMeshPath::GetCornersNonAlloc_Injected(System.IntPtr,UnityEngine.Bindings.BlittableArrayWrapper&)");
    const auto id = create(), other = create();
    CHECK(id && other && id != other && status(id) == 2);
    CHECK(calculate(&start, &end, -1, id) && status(id) == 0 && status(other) == 2);
    Vector3 dst[2]{};
    managed::BlittableArrayWrapper buffer{dst, 1, 0};
    CHECK(copy(id, &buffer) == 1 && dst[0].x == start.x && dst[1].x == 0);
    clear(id);
    CHECK(status(id) == 2 && !copy(id, &buffer));
    CHECK(calculate(&start, &end, -1, id));
    destroy(id);
    CHECK(!calculate(&start, &end, -1, id) && status(id) == 2);
    destroy(other);
}

// Exercise the Unity 2020 managed-object ABI, including the m_Ptr lookup and Vector3[] return.
void managed_handles() {
    static std::vector<Vector3> array;
    il2cpp::il2cpp_domain_get = []() -> Il2CppDomain* { return nullptr; };
    il2cpp::il2cpp_domain_get_assemblies = [](const Il2CppDomain*, size_t* n) {
        static const Il2CppAssembly* assembly = nullptr;
        *n = 1;
        return &assembly;
    };
    il2cpp::il2cpp_assembly_get_image = [](const Il2CppAssembly*) -> const Il2CppImage* { return nullptr; };
    il2cpp::il2cpp_image_get_name = [](const Il2CppImage*) { return "UnityEngine"; };
    il2cpp::il2cpp_class_from_name = [](const Il2CppImage*, const char*, const char* name) {
        CHECK(!std::strcmp(name, "Vector3"));
        return reinterpret_cast<Il2CppClass*>(&array);
    };
    il2cpp::il2cpp_object_get_class = [](Il2CppObject* o) { return reinterpret_cast<Il2CppClass*>(o); };
    il2cpp::il2cpp_class_get_field_from_name = [](Il2CppClass* c, const char* name) {
        CHECK(!std::strcmp(name, "m_Ptr"));
        return reinterpret_cast<FieldInfo*>(c);
    };
    il2cpp::il2cpp_field_get_value = [](Il2CppObject* o, FieldInfo*, void* out) { std::memcpy(out, o, sizeof(intptr_t)); };
    il2cpp::il2cpp_array_new = [](Il2CppClass*, uintptr_t n) {
        array.resize(n);
        return reinterpret_cast<Il2CppArray*>(&array);
    };
    il2cpp::il2cpp_array_length = [](Il2CppArray*) { return uint32_t(array.size()); };
    il2cpp::il2cpp_array_data_ptr = [](Il2CppArray*) -> void* { return array.data(); };
    auto id = binding<intptr_t(*)()>("UnityEngine.AI.NavMeshPath::InitializeNavMeshPath()")();
    auto* obj = reinterpret_cast<Il2CppObject*>(&id);
    auto calculate = binding<bool(*)(const Vector3*, const Vector3*, int, Il2CppObject*)>(
        "UnityEngine.AI.NavMesh::CalculatePathInternal_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,System.Int32,UnityEngine.AI.NavMeshPath)");
    auto corners = binding<Il2CppArray*(*)(Il2CppObject*)>("UnityEngine.AI.NavMeshPath::CalculateCornersInternal()");
    auto copy = binding<int(*)(Il2CppObject*, Il2CppArray*)>("UnityEngine.AI.NavMeshPath::GetCornersNonAlloc(UnityEngine.Vector3[])");
    CHECK(calculate(&start, &end, -1, obj));
    auto* result = corners(obj);
    CHECK(result && array.size() == 3 && array.back().z == end.z);
    array.assign(2, {});
    CHECK(copy(obj, result) == 2 && array[1].z == 2);
    auto saved = managed_path(obj);
    binding<void(*)(intptr_t)>("UnityEngine.AI.NavMeshPath::DestroyNavMeshPath(System.IntPtr)")(id);
    CHECK(!managed_path(obj) && saved && saved->corners.size() == 3);
}

void queries() {
    const auto before = revision();
    const int scene = player::add_empty_scene_for_test("Floor");
    activate(scene, decode(floor_bake()));
    CHECK(revision() == before + 1);
    Hit hit;
    CHECK(sample_position({1.25f, 1, 1}, 1, 1, hit));
    CHECK(hit.hit && hit.mask == 1 && hit.distance == 1 && hit.position.y == 0 && hit.normal.y == 0);
    CHECK(!sample_position({0.2f, 0, -0.8f}, 1, -1, hit));  // inside box but outside sphere
    CHECK(!hit.hit && !hit.mask && std::isinf(hit.position.x) && std::isinf(hit.distance));
    CHECK(!sample_position(start, -1, -1, hit));
    CHECK(!sample_position(start, 1, 0, hit));
    CHECK(!sample_position(start, 1, -1, hit, 19));
    CHECK(sample_position(start, 0, -1, hit));
    CHECK(sample_position({3, 0, 1}, 0.01f, INT32_MIN, hit) && hit.mask == INT32_MIN);
    CHECK(!sample_position({3, 0, 1}, 0.01f, 1, hit));
    CHECK(sample_position({100, 0, 0}, INFINITY, -1, hit));
    CHECK(!sample_position({NAN, 0, 0}, 1, -1, hit));
    CHECK(!sample_position({1e30f, 0, 0}, INFINITY, -1, hit));
    // The shared edge at x=2 is a portal unless the filter excludes the other tile.
    const Vector3 east{2, 0, 0}, origin{1.25f, 0, 1};
    CHECK(avoid_walls(origin, east, east, 4, -1, 0).x == 2);
    CHECK(avoid_walls(origin, east, east, 4, 1, 0).x < 1);
    CHECK(avoid_walls(origin, east, east, 0, 1, 0).x == 2);
    CHECK(avoid_walls(origin, east, east, 4, 1, 19).x == 2);
    Path invalid;
    CHECK(!calculate_path(start, {1.5f, 20, 1}, -1, invalid));

    const int upper = player::add_empty_scene_for_test("Upper");
    auto b = floor_bake();
    b.agent_type = 19;
    b.position = {0, 0.25f, 0};
    activate(upper, decode(b));
    CHECK(sample_position({1.25f, 0.2f, 1}, 1, -1, hit) && hit.position.y == 0.25f);
    CHECK(sample_position({1.25f, 0.2f, 1}, 1, -1, hit, 0) && hit.position.y == 0);
    CHECK(player::unload_scene_runtime(upper));
    CHECK(!sample_position(start, 1, -1, hit, 19));

    // A raised edge is closer in 3D, but a vertical projection exists on the lower floor.
    b.position = {0.5f, 0.25f, 0};
    activate(99, decode(b));
    CHECK(sample_position({1.4f, 0.3f, 1}, 1, -1, hit) && hit.position.y == 0);
    CHECK(sample_position({1.4f, 0.3f, 1}, 0.2f, -1, hit) && hit.position.y == 0.25f);
    deactivate(99);

    Path p;
    CHECK(calculate_path(start, end, -1, p) && p.status == Status::Complete);
    CHECK(p.corners.size() == 3 && p.corners[0].x == start.x && p.corners.back().z == end.z);
    CHECK(p.corners[1].x == 2 && p.corners[1].z == 2);
    CHECK(calculate_path(start, end, 1, p) && p.status == Status::Partial);
    CHECK(p.corners.back().x == 2);
    CHECK(calculate_path(start, {7, 0, 3}, -1, p) && p.status == Status::Partial);
    CHECK(!calculate_path(start, end, 0, p) && p.status == Status::Invalid && p.corners.empty());
    CHECK(!calculate_path(start, {30, 0, 0}, -1, p));
    CHECK(calculate_path(start, end, -1, p));
    handles();
    CHECK(player::unload_scene_runtime(scene));
    CHECK(!sample_position(start, 2, -1, hit) && revision() == before + 6);
    CHECK(p.status == Status::Complete && p.corners.size() == 3);
    activate(1, decode(floor_bake()));
    managed_handles();
    deactivate(1);
}

constexpr Quaternion identity{0, 0, 0, 1};

void triangulation() {
    CHECK(icalls::registered_for_test(
        "UnityEngine.AI.NavMesh::CalculateTriangulation_Injected(UnityEngine.AI.NavMeshTriangulation&)"));
    const auto empty = calculate_triangulation();
    CHECK(empty.vertices.empty() && empty.indices.empty() && empty.areas.empty());

    auto b = floor_bake();
    b.tiles = {tile(1, 0, 0, 31)};
    activate(1, decode(b));
    b.agent_type = 19;
    b.position = {10, 3, 12};
    b.rotation = {0, 1, 0, 0};
    b.tiles = {tile(1, 0, 0, 4, 0, 1)};
    activate(2, decode(b));
    const auto both = calculate_triangulation();
    CHECK(both.vertices.size() == 8);
    CHECK(both.indices == std::vector<int32_t>({0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7}));
    CHECK(both.areas == std::vector<int32_t>({31, 31, 4, 4}));
    CHECK(both.vertices[4].x == 8 && both.vertices[4].y == 3 && both.vertices[4].z == 12);
    CHECK(both.vertices[6].x == 6 && both.vertices[6].y == 4 && both.vertices[6].z == 10);
    deactivate(2);

    // Carve a square hole with a 0.5 half extent after expanding by the baked agent radius.
    set_carve_boxes({{{3, 0, 1}, {0.2f, 1, 0.2f}, identity}});
    const auto cut = calculate_triangulation();
    CHECK(cut.indices.size() == cut.areas.size() * 3);
    float area = 0;
    for (size_t i = 0; i < cut.areas.size(); ++i) {
        CHECK(cut.areas[i] == 31);
        const auto& a = cut.vertices.at(cut.indices[3*i]);
        const auto& b = cut.vertices.at(cut.indices[3*i+1]);
        const auto& c = cut.vertices.at(cut.indices[3*i+2]);
        area += ((b.z-a.z)*(c.x-a.x) - (b.x-a.x)*(c.z-a.z)) * 0.5f;
    }
    CHECK(std::abs(area - 3) < 1e-5f);
    set_carve_boxes({{{3, 0, 1}, {1, 1, 1}, identity}});
    CHECK(calculate_triangulation().vertices.empty());
    set_carve_boxes({});
    CHECK(calculate_triangulation().vertices.size() == 4);
    deactivate(1);
    CHECK(calculate_triangulation().vertices.empty());
    CHECK(both.vertices.size() == 8 && both.areas.back() == 4);
}

// Intersect each segment with the open footprint, allowing for float roundoff
// at a corner. Checking corners alone would miss a shortcut through the hole.
void avoids(const Path& p, CarveBox box, float radius) {
    auto local = [&](Vector3 v) {
        const auto q = box.rotation;
        return rotate({-q.x, -q.y, -q.z, q.w}, {v.x-box.center.x, v.y-box.center.y, v.z-box.center.z});
    };
    for (size_t i = 1; i < p.corners.size(); ++i) {
        auto a = local(p.corners[i-1]), b = local(p.corners[i]);
        float lo = 0, hi = 1;
        auto clip = [&](float x, float y, float size) {
            size += radius - 1e-5f;
            if (x == y) return std::abs(x) < size;
            float u = (-size-x)/(y-x), v = (size-x)/(y-x);
            lo = std::max(lo, std::min(u, v));
            hi = std::min(hi, std::max(u, v));
            return lo < hi;
        };
        CHECK(!(clip(a.x, b.x, box.half_extents.x) && clip(a.z, b.z, box.half_extents.z)));
    }
}

// Weighted interpolation on the left edge (6, 0) -> (6, 2) can round the
// projected X upward by one ULP. Interpolating the delta always returns 6.
void edge_projection() {
    auto b = floor_bake();
    b.tiles = {tile(3, 0, 0)};
    activate(1, decode(b));
    Hit hit;
    CHECK(sample_position({5.9f, 0, 0.01f}, 1, -1, hit));
    CHECK(hit.position.x == std::nextafter(6.f, 7.f));
    CHECK(hit.position.z == 0.01f);
    deactivate(1);
}

void wall_selection() {
    auto b = floor_bake();
    b.tiles.clear();
    // Six tiles in a corridor. The side edges initially fill the local
    // boundary, then the end wall displaces one of the trailing segments.
    for (int i = 1; i <= 6; ++i)
        b.tiles.push_back(tile(i, 0, (i > 1 ? 16 : 0) | (i < 6 ? 1 : 0)));
    activate(1, decode(b));
    const Vector3 east{5, 0, 0};
    CHECK(avoid_walls({10.2f, 0, 1}, east, east, 4, -1, 0).x == 5);
    CHECK(avoid_walls({10.6f, 0, 1}, east, east, 4, -1, 0).x < 4);

    // With a persistent agent the two trailing side edges stay in the set until
    // the next scan. A quarter of (speed + radius) is 1.375 units.
    Boundary cache;
    auto approach = [&](float x, float range = 5.5f) {
        return avoid_walls({x, 0, 1}, east, east, 4, -1, 0, &cache, range).x;
    };
    CHECK(approach(10.2f) == 5);
    // The nearest pair was appended in tile edge order. The next pair
    // displaced farther edges, so its second member wins the distance tie.
    CHECK(cache.count == 8);
    CHECK(cache.edges[0].origin.z == 0 && cache.edges[1].origin.z == 2);
    CHECK(cache.edges[2].origin.z == 2 && cache.edges[3].origin.z == 0);
    CHECK(approach(11.55f) == 5);
    CHECK(cache.center.x == 10.2f);
    CHECK(approach(11.6f) < 4);
    CHECK(cache.center.x == 11.6f);
    CHECK(approach(12.1f) < 4);
    CHECK(cache.center.x == 12.1f);  // new polygon before the distance threshold
    CHECK(approach(12.2f, 5.25f) < 4);
    CHECK(cache.center.x == 12.1f);  // changing speed alone keeps the cached segments
    approach(13.f, 3.5f);
    CHECK(cache.center.x == 13.f);  // current range, not the range at the last scan
    const auto before = cache.revision;
    activate(1, decode(b));
    CHECK(approach(12.3f, 5.25f) < 4);
    CHECK(cache.revision != before && cache.center.x == 12.3f);

    // A cut at the opposite end of the corridor invalidates the cache once.
    // The next approach must keep the same eight walls until the next scan.
    set_carve_boxes({{{3, 0, 1}, {0.25f, 1, 0.25f}, {0, 0, 0, 1}}});
    CHECK(cache.revision != revision());
    CHECK(approach(10.2f) == 5 && cache.revision == revision());
    CHECK(approach(11.55f) == 5 && cache.center.x == 10.2f);
    CHECK(approach(11.6f) < 4 && cache.center.x == 11.6f);
    set_carve_boxes({});
    deactivate(1);

    // A 5x5 grid reaches four outer walls in the first 13 polygons
    // (centre and two rings), then one wall per polygon at the next depth.
    // A 16-polygon neighbourhood thus sees seven of the twelve walls in range.
    b.tiles.clear();
    for (int z = 1; z <= 5; ++z)
        for (int x = 1; x <= 5; ++x)
            b.tiles.push_back(tile(x, z, (x > 1 ? 16 : 0) | (x < 5 ? 1 : 0) |
                                         (z > 1 ? 64 : 0) | (z < 5 ? 4 : 0)));
    activate(1, decode(b));
    Boundary grid;
    CHECK(local_boundary(grid, {7, 0, 7}, 5, -1, 0, &cache, 5.5f));
    CHECK(grid.count == 7);
    CHECK(grid.edges[3].distance_sq == 25 && grid.edges[4].distance_sq == 26);
    deactivate(1);
}

void carving() {
    auto b = floor_bake();
    const Vector3 left{2.1f, 0, 1}, right{3.9f, 0, 1}, center{3, 0, 1};
    const CarveBox box{center, {0.1f, 0.5f, 0.2f}, identity};
    activate(1, decode(b));
    Path path;
    Hit hit;
    CHECK(calculate_path(left, right, -1, path) && path.corners.size() == 2);
    const auto before = revision();
    set_carve_boxes({box});
    set_carve_boxes({box});
    CHECK(revision() == before + 1);
    // An unchanged cut can border a polygon that vanishes, then returns.
    // Its old portal references must not survive either rebuild.
    const Vector3 near_left{1, 0, 1};
    const CarveBox block_left{near_left, {0.7f, 1, 0.7f}, identity};
    set_carve_boxes({block_left, box});
    CHECK(!sample_position(near_left, 0.1f, -1, hit));
    CHECK(!sample_position(center, 0.1f, -1, hit));
    set_carve_boxes({block_left, box, {{30, 0, 1}, {1, 1, 1}, identity}});
    CHECK(!sample_position(near_left, 0.1f, -1, hit));
    set_carve_boxes({box});
    CHECK(sample_position(near_left, 0.1f, -1, hit));
    CHECK(calculate_path(near_left, right, -1, path) && path.status == Status::Complete);
    CHECK(!sample_position(center, 0.1f, -1, hit));
    // An active carve rebuilds all the tiles. Keep both the original portal
    // at x=2 and the new seams between the pieces below the cut traversable.
    const Vector3 east{2, 0, 0}, lane{1.5f, 0, 0.2f};
    CHECK(avoid_walls(lane, east, east, 4, -1, 0).x == 2);
    CHECK(avoid_walls(lane, east, east, 4, 1, 0).x < 1);
    CHECK(avoid_walls(left, east, east, 4, -1, 0).x < 1);
    // A two-metre edge meets the cut at z=0.5. Rounding the adjacent
    // portal inward to 63/255 used to extend the wall to z=0.494118.
    // A tangent half a millimetre clear must not hit that extension.
    for (int sign : {-1, 1}) {
        const Vector3 from{3 - 0.7f * sign, 0, 0.4995f}, heading{1.5f * sign, 0, 0};
        Boundary cache;
        const auto v = avoid_walls(from, heading, heading, 4, -1, 0, &cache, 1.8f);
        CHECK(v.x == heading.x && v.z == 0);
        bool found = false;
        for (int i = 0; i < cache.count; ++i) {
            const auto& e = cache.edges[i];
            if (std::abs(e.origin.x - (3 - 0.4f * sign)) > 1e-5f || e.delta.x != 0) continue;
            CHECK(std::abs(std::min(e.origin.z, e.origin.z + e.delta.z) - 0.5f) < 1e-6f);
            CHECK(std::abs(std::abs(e.delta.z) - 1) < 1e-6f);
            found = true;
        }
        CHECK(found);
    }
    // Three cut polygons meet the upper tile. Their two shared endpoints
    // leave no solid fragments, but masking the lower tile shuts the edge.
    Boundary open, closed;
    const Vector3 seam{2.6f, 0, 2.25f};
    CHECK(local_boundary(open, seam, 0.4f, -1, 0, nullptr, 0) && open.count == 0);
    CHECK(local_boundary(closed, seam, 0.4f, 1, 0, nullptr, 0) && closed.count == 1);
    CHECK(std::abs(closed.edges[0].delta.x) == 2);
    CHECK(!sample_position(center, 0.39f, -1, hit));
    CHECK(sample_position(center, 0.41f, -1, hit) && std::abs(hit.distance-0.4f) < 1e-5f);
    CHECK(hit.mask == INT32_MIN && !sample_position(center, 0.41f, 1, hit));
    CHECK(calculate_path(left, right, INT32_MIN, path) && path.status == Status::Complete);
    CHECK(path.corners.size() >= 4);
    avoids(path, box, b.radius);
    CHECK(calculate_path(left, center, -1, path) && path.status == Status::Complete);
    CHECK(std::abs(std::abs(path.corners.back().x-3)-0.4f) < 1e-5f);  // snapped endpoint
    set_carve_boxes({{center, {0.1f, 1, 1}, identity}});
    CHECK(calculate_path(left, right, INT32_MIN, path) && path.status == Status::Partial);
    CHECK(std::abs(path.corners.back().x-2.6f) < 1e-5f);

    // Splitting a large polygon changes Detour's portal midpoints. The straight
    // line below this rotated box stays clear, even across the tile boundary.
    const CarveBox offset{{3.1f, 0, 1}, box.half_extents, {0, std::sin(0.3f), 0, std::cos(0.3f)}};
    set_carve_boxes({offset});
    CHECK(calculate_path({1.1f, 0, 0.2f}, {3.9f, 0, 0.2f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() == 2);
    avoids(path, offset, b.radius);

    // A rotated box crosses the tile portal, leaving a passage on each side.
    const CarveBox portal{{2, 0, 1}, {0.08f, 0.5f, 0.25f}, {0, 0.38268343f, 0, 0.92387953f}};
    const Vector3 west{1.1f, 0, 1};
    set_carve_boxes({portal});
    CHECK(!sample_position({2, 0, 1}, 0.37f, -1, hit));
    CHECK(calculate_path(west, right, -1, path) && path.status == Status::Complete);
    avoids(path, portal, b.radius);
    CHECK(calculate_path(right, west, -1, path) && path.status == Status::Complete);
    avoids(path, portal, b.radius);

    // Rotate the longer side across the seam and through both cardinal axes.
    // The shape always leaves room above and below, including at grazing angles.
    for (int step = 0; step <= 36; ++step) {
        const float angle = step * 0.0436332313f;
        auto rotated = portal;
        rotated.rotation = {0, std::sin(angle), 0, std::cos(angle)};
        set_carve_boxes({rotated});
        CHECK(calculate_path(west, right, -1, path) && path.status == Status::Complete);
        avoids(path, rotated, b.radius);
    }

    // Two overlapping cuts close the passage. Replacing them must start from
    // the original bake, even when a tile has disappeared altogether.
    CarveBox wall{{2, 0, 0.5f}, {0.1f, 1, 0.3f}, identity}, other = wall;
    other.center.z = 1.5f;
    set_carve_boxes({wall, other});
    CHECK(calculate_path(west, right, -1, path) && path.status == Status::Partial);
    CHECK(std::abs(path.corners.back().x-1.6f) < 1e-5f);
    set_carve_boxes({{center, {0.7f, 1, 0.7f}, identity}});
    CHECK(!calculate_path(west, center, -1, path) && path.status == Status::Invalid && path.corners.empty());
    CHECK(!calculate_path(center, west, -1, path));
    CHECK(sample_position(center, INFINITY, -1, hit) && hit.distance == 1);
    CHECK(calculate_path(west, end, -1, path) && path.status == Status::Partial);
    set_carve_boxes({{center, {10, 1, 10}, identity}});
    CHECK(!sample_position(center, INFINITY, -1, hit));
    CHECK(!calculate_path(west, end, -1, path));
    const auto carved = revision();
    set_carve_boxes({});
    CHECK(revision() == carved + 1);
    CHECK(calculate_path(west, right, -1, path) && path.status == Status::Complete && path.corners.size() == 2);
    CHECK(sample_position(center, 0, -1, hit));
    deactivate(1);
}

void split_portal() {
    auto b = floor_bake();
    b.tiles.resize(2);
    activate(1, decode(b));
    // The cut leaves a strip below the box that reaches the tile boundary.
    // Pull the path around the box, not all the way to the end of that strip.
    const CarveBox box{{3.2f, 0, 1.5f}, {0.2f, 1, 0.1f}, {0, 0.70710678f, 0, 0.70710678f}};
    set_carve_boxes({box});
    const Vector3 east{3.9f, 0, 1.7f}, west{1.1f, 0, 1.7f};
    for (bool reverse : {false, true}) {
        Path path;
        CHECK(calculate_path(reverse ? west : east, reverse ? east : west, -1, path));
        CHECK(path.status == Status::Complete);
        avoids(path, box, b.radius);
        CHECK(path.corners.size() == 4);
        const auto& left = path.corners[reverse ? 1 : 2];
        const auto& right = path.corners[reverse ? 2 : 1];
        CHECK(std::abs(left.x - 2.8f) < 0.01f && std::abs(left.z - 1) < 0.01f);
        CHECK(std::abs(right.x - 3.6f) < 0.01f && std::abs(right.z - 1) < 0.01f);
    }
    set_carve_boxes({});
    deactivate(1);
}

void obstacle_lifecycle() {
    activate(1, decode(floor_bake()));
    const Vector3 start{3, 0, 1};
    Hit hit;
    {
        Transform transform;
        Obstacle obstacle;
        GameObject go;
        go.add_component(&transform);
        go.add_component(&obstacle);
        transform.local_scale = {-2, 1, 1};
        transform.set_position({3.5f, 0.5f, 1});
        obstacle.settings.center = {0.25f, 0, 0};
        obstacle.settings.extents = {0.1f, 0.5f, 0.3f};
        obstacle.settings.shape = 1;
        update_obstacles(0);
        CHECK(sample_position(start, 0, -1, hit));
        obstacle.settings.carve = true;
        update_obstacles(0);
        CHECK(!sample_position(start, 0.45f, -1, hit));
        const auto before = revision();
        transform.set_position({3.55f, 0.5f, 1});
        update_obstacles(0.25f);
        CHECK(revision() == before);
        transform.set_position({3.5f, 0.5f, 3});
        update_obstacles(0.25f);
        CHECK(sample_position(start, 0, -1, hit));
        const Vector3 end{3, 0, 3};
        update_obstacles(0.25f);
        CHECK(sample_position(end, 0, -1, hit));
        update_obstacles(0.25f);
        CHECK(!sample_position(end, 0.3f, -1, hit));
        obstacle.enabled = false;
        update_obstacles(0);
        CHECK(sample_position(end, 0, -1, hit));
        obstacle.enabled = true;
        obstacle.settings.only_stationary = false;
        update_obstacles(0);
        transform.set_position({3.5f, 0.5f, 1});
        update_obstacles(0);
        CHECK(!sample_position(start, 0.3f, -1, hit));
        CHECK(sample_position(end, 0, -1, hit));
    }
    update_obstacles(0);
    CHECK(sample_position(start, 0, -1, hit));
    deactivate(1);
}

void obstacle_unload() {
    const int floor = player::add_empty_scene_for_test("Ground");
    activate(floor, decode(floor_bake()));
    const int props = player::add_empty_scene_for_test("Props");
    auto* go = new GameObject();
    go->scene_handle = props;
    auto* transform = new Transform();
    auto* obstacle = new Obstacle();
    go->add_component(transform);
    go->add_component(obstacle);
    const Vector3 center{3, 0, 1};
    transform->set_position(center);
    obstacle->settings.shape = 1;
    obstacle->settings.carve = true;
    update_obstacles(0);
    Hit hit;
    CHECK(!sample_position(center, 0.1f, -1, hit));
    CHECK(player::unload_scene_runtime(props));
    CHECK(sample_position(center, 0.1f, -1, hit));
    CHECK(player::unload_scene_runtime(floor));
}

void carving_layers() {
    auto b = floor_bake();
    b.position = {10, 0, 5};
    b.rotation = {0, 1, 0, 0};
    const Vector3 center{7, 0, 4};
    CarveBox box{{7, 2.2f, 4}, {0.5f, 0.3f, 0.1f}, identity};
    set_carve_boxes({box});
    activate(1, decode(b));
    b.agent_type = 19;
    b.position.y = 3;
    activate(2, decode(b));
    Hit hit;
    CHECK(!sample_position(center, 0.39f, -1, hit, 0));
    CHECK(sample_position({7, 3, 4}, 0, -1, hit, 19));
    CHECK(!sample_position({7.6f, 0, 4}, 0.1f, -1, hit, 0));
    CHECK(sample_position({7, 0, 4.6f}, 0, -1, hit, 0));
    // The rotated lower surface has a new wall at world z=4.4. The upper one is clear.
    const Vector3 south{0, 0, -0.5f};
    CHECK(avoid_walls({7, 0, 4.7f}, south, south, 4, -1, 0).z > -0.45f);
    CHECK(avoid_walls({7, 3, 4.7f}, south, south, 4, -1, 19).z == -0.5f);
    box.center.y = 2.5f;  // entirely between the lower agent's head and upper floor
    set_carve_boxes({box});
    CHECK(sample_position(center, 0, -1, hit, 0));
    CHECK(avoid_walls({7, 0, 4.7f}, south, south, 4, -1, 0).z == -0.5f);
    CHECK(sample_position({7, 3, 4}, 0, -1, hit, 19));
    deactivate(1);
    deactivate(2);

    // On a slope y=x-2, this box blocks only the part below y=0.75.
    b = floor_bake();
    b.tiles = {tile(1, 0, 0, 0, 0, 2)};
    activate(1, decode(b));
    set_carve_boxes({{{3, 0.5f, 1}, {2, 0.25f, 2}, identity}});
    CHECK(!sample_position({2.5f, 0.5f, 1}, 0.3f, -1, hit));
    CHECK(sample_position({2.5f, 0.5f, 1}, 0.4f, -1, hit));
    CHECK(hit.position.x == 2.75f && hit.position.y == 0.75f);
    CHECK(sample_position({3.5f, 1.5f, 1}, 0.01f, -1, hit));
    Path path;
    CHECK(calculate_path({2.8f, 0.8f, 1.9f}, {3.8f, 1.8f, 0.1f}, -1, path));
    CHECK(path.status == Status::Complete);
    deactivate(1);
    set_carve_boxes({});
}

void tile_bound_epsilon() {
    auto b = floor_bake();
    b.tiles.resize(1);
    // Tile 0 has bmax.x = 2.0 at byte offset 56, vertex 2 (right, top) at offset 72 + 24 = 96.
    // Recast float32 quantization can overshoot h.bmax by ~1e-6; decode() must accept that
    // while still rejecting genuinely out-of-bounds vertices.
    auto slight = b;
    float vx = 2.0f + 1e-6f;
    std::memcpy(slight.tiles[0].data() + 96, &vx, 4);
    CHECK(decode(slight));

    auto far_out = b;
    vx = 2.1f;
    std::memcpy(far_out.tiles[0].data() + 96, &vx, 4);
    CHECK(!decode(far_out));
}

void capsule_carving() {
    auto b = floor_bake();
    b.tiles = {tile(1, 0, 0)};  // [2, 4] x [0, 2], area = 4.0, agent radius = 0.3, height = 2.0
    activate(1, decode(b));
    const Vector3 center{3.0f, 0, 1.0f};
    const float r_obs = 0.25f;
    const float R = r_obs + b.radius;  // 0.55
    const float oct_area = 8.0f * R * R * std::tan(3.14159265358979323846f / 8.0f);

    // Direct CarveBox with shape == 0 (Capsule): circumscribed regular 8-gon.
    CarveBox cap{center, {r_obs, 0.5f, r_obs}, identity, 0};
    set_carve_boxes({cap});
    const auto tri = calculate_triangulation();
    float area = 0;
    for (size_t i = 0; i < tri.indices.size(); i += 3) {
        const Vector3 v0 = tri.vertices[tri.indices[i]];
        const Vector3 v1 = tri.vertices[tri.indices[i + 1]];
        const Vector3 v2 = tri.vertices[tri.indices[i + 2]];
        area += 0.5f * std::abs((v1.x - v0.x) * (v2.z - v0.z) - (v1.z - v0.z) * (v2.x - v0.x));
    }
    CHECK(std::abs(area - (4.0f - oct_area)) < 1e-3f);

    Hit hit;
    CHECK(!sample_position(center, R - 0.01f, -1, hit));
    CHECK(sample_position(center, R + 0.01f, -1, hit));
    CHECK(std::abs(hit.distance - R) < 1e-3f);

    // Path routes around the capsule footprint without entering the inscribed radius.
    Path path;
    CHECK(calculate_path({2.1f, 0, 1.0f}, {3.9f, 0, 1.0f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() >= 4);
    for (size_t i = 1; i < path.corners.size(); ++i) {
        const Vector3 a = path.corners[i - 1], c = path.corners[i];
        const float dx = c.x - a.x, dz = c.z - a.z;
        const float t = std::clamp(((center.x - a.x) * dx + (center.z - a.z) * dz) / (dx * dx + dz * dz), 0.f, 1.f);
        const float dist = std::hypot(a.x + dx * t - center.x, a.z + dz * t - center.z);
        CHECK(dist >= R - 1e-3f);
    }

    // Via Obstacle component: non-uniform scale uses max(|sx|, |sz|), and vertical bounds check agentHeight.
    set_carve_boxes({});
    {
        Transform transform;
        Obstacle obstacle;
        GameObject go;
        go.add_component(&transform);
        go.add_component(&obstacle);
        transform.local_scale = {1.5f, 1.0f, 0.8f};
        transform.set_position({3.0f, 2.5f, 1.0f});  // bottom at 2.5 - 0.7 = 1.8 <= height 2.0
        obstacle.settings.shape = 0;
        obstacle.settings.extents = {0.2f, 0.7f, 0.2f};  // scaled radius = 0.3, total R = 0.6
        obstacle.settings.carve = true;
        update_obstacles(0);
        const float scaled_R = 0.2f * 1.5f + b.radius;
        CHECK(!sample_position(center, scaled_R - 0.01f, -1, hit));
        CHECK(sample_position(center, scaled_R + 0.01f, -1, hit));
        CHECK(std::abs(hit.distance - scaled_R) < 1e-3f);
        // Check Z direction also uses max(|sx|, |sz|) = 1.5, not 0.8.
        CHECK(!sample_position({3.0f, 0, 1.0f + 0.55f}, 0.01f, -1, hit));

        // Lift above agentHeight (bottom at 3.0 - 0.7 = 2.3 > 2.0): must NOT carve.
        transform.set_position({3.0f, 3.0f, 1.0f});
        obstacle.settings.only_stationary = false;
        update_obstacles(0);
        CHECK(sample_position(center, 0.01f, -1, hit));
    }
    update_obstacles(0);
    deactivate(1);
}

void conforming_carving() {
    auto b = floor_bake();
    b.tiles.resize(2);  // tile 0: [1, 2]x[0, 2], tile 1: [2, 4]x[0, 2]
    activate(1, decode(b));

    auto count_tjunctions = [](const Triangulation& tri) {
        auto on_seg = [](Vector3 p, Vector3 a, Vector3 c) {
            const float abx = c.x - a.x, abz = c.z - a.z;
            const float len2 = abx * abx + abz * abz;
            if (len2 < 1e-8f) return false;
            const float t = ((p.x - a.x) * abx + (p.z - a.z) * abz) / len2;
            if (t <= 0.005f || t >= 0.995f) return false;
            const float dx = a.x + t * abx - p.x, dz = a.z + t * abz - p.z;
            return dx * dx + dz * dz < 1e-6f;
        };
        int tj = 0;
        for (const Vector3 p : tri.vertices) {
            for (size_t i = 0; i < tri.indices.size(); i += 3) {
                const Vector3 v0 = tri.vertices[tri.indices[i]];
                const Vector3 v1 = tri.vertices[tri.indices[i + 1]];
                const Vector3 v2 = tri.vertices[tri.indices[i + 2]];
                if (on_seg(p, v0, v1) || on_seg(p, v1, v2) || on_seg(p, v2, v0)) {
                    ++tj;
                    break;
                }
            }
        }
        return tj;
    };

    // Case 1: box straddling the tile seam x = 2 leaves zero T-junctions and navigable passages on both sides.
    const CarveBox seam_box{{2.0f, 0, 1.0f}, {0.2f, 0.5f, 0.2f}, identity, 1};
    set_carve_boxes({seam_box});
    CHECK(count_tjunctions(calculate_triangulation()) == 0);
    Path path;
    CHECK(calculate_path({1.2f, 0, 1.0f}, {3.5f, 0, 1.0f}, -1, path) && path.status == Status::Complete);

    // Case 2: U-shaped carve into tile 1's north edge (2 reflex corners, requiring monotone split diagonal
    // in DCEL face extraction) produces zero T-junctions and exact area conservation.
    const CarveBox u_box{{3.0f, 0, 1.7f}, {0.2f, 0.5f, 0.2f}, {0, 0.005f, 0, 0.9999875f}, 1};
    set_carve_boxes({u_box});
    const auto tri = calculate_triangulation();
    CHECK(count_tjunctions(tri) == 0);
    CHECK(calculate_path({2.1f, 0, 1.8f}, {3.9f, 0, 1.8f}, -1, path) && path.status == Status::Complete);
    avoids(path, u_box, b.radius);

    set_carve_boxes({});
    deactivate(1);
}

void spatial_sample_position() {
    // 1. Multi-tile grid (6x6) with a missing center tile (2,2): exercises Phase 2 nearest-tile-first
    //    BV-tree pruning across many tiles, finite large radius, and infinite radius.
    Bake grid;
    grid.height = 2;
    grid.radius = 0.3f;
    grid.climb = 0.4f;
    grid.cell_size = 0.25f;
    grid.tile_size = 8;
    for (int tx = 0; tx < 6; ++tx) {
        for (int tz = 0; tz < 6; ++tz) {
            if (tx == 2 && tz == 2) continue;
            grid.tiles.push_back(tile(tx, tz, 0, 0, 0.f));
        }
    }
    activate(1, decode(grid));
    Hit hit{};
    // Center of hole (2,2) is x in [4,6], z in [4,6]. Point (4.3, 0, 5.0) is closest to tile (1,2) right edge x=4.0.
    CHECK(sample_position({4.3f, 0.f, 5.0f}, 100.f, -1, hit));
    CHECK(std::abs(hit.position.x - 4.0f) < 1e-3f && std::abs(hit.position.z - 5.0f) < 1e-3f &&
          std::abs(hit.distance - 0.3f) < 1e-3f);
    // Infinite radius must still find the exact same nearest edge without overflow.
    CHECK(sample_position({4.3f, 0.f, 5.0f}, INFINITY, -1, hit));
    CHECK(std::abs(hit.position.x - 4.0f) < 1e-3f && std::abs(hit.distance - 0.3f) < 1e-3f);
    // Point directly on a tile seam (x=4.0, z=1.0 between tiles (1,0) and (2,0)): Phase 1 vertical hit.
    CHECK(sample_position({4.0f, 1.5f, 1.0f}, 2.0f, -1, hit));
    CHECK(std::abs(hit.position.x - 4.0f) < 1e-3f && std::abs(hit.position.y) < 1e-3f &&
          std::abs(hit.distance - 1.5f) < 1e-3f);
    deactivate(1);

    // 2. Phase 1 vertical-projection priority when a non-vertical edge in the same column tile is
    //    closer in 3D than the vertical projection: tile (0,0) has left=1, right=2; place a second
    //    surface's tile (0,0) shifted in X so (1.05, 1.5, 1.0) is over the lower floor (y=0, d=1.5)
    //    while a nearby raised edge on tile (1,0) at y=1.5 is only d=0.95 away horizontally.
    Bake stacked;
    stacked.height = 2;
    stacked.radius = 0.3f;
    stacked.climb = 0.4f;
    stacked.cell_size = 0.25f;
    stacked.tile_size = 8;
    stacked.tiles = {tile(0, 0, 0, 0, 0.f), tile(1, 0, 0, 0, 1.5f)};
    activate(2, decode(stacked));
    // Point (1.9, 1.5, 1.0): directly over tile (0,0) at y=0 (dist=1.5), and only 0.1 away from tile (1,0) edge at x=2, y=1.5!
    // Vertical projection MUST beat the closer 3D edge when within max_distance, and lose when max_distance < 1.5.
    CHECK(sample_position({1.9f, 1.5f, 1.0f}, 2.0f, -1, hit));
    CHECK(std::abs(hit.position.y) < 1e-3f && std::abs(hit.position.x - 1.9f) < 1e-3f);
    CHECK(sample_position({1.9f, 1.5f, 1.0f}, 1.0f, -1, hit));
    CHECK(std::abs(hit.position.y - 1.5f) < 1e-3f && std::abs(hit.position.x - 2.0f) < 1e-3f);
    deactivate(2);
}

void raycast_queries() {
    auto raycast_icall = binding<bool (*)(const Vector3*, const Vector3*, Hit*, int)>(
        "UnityEngine.AI.NavMesh::Raycast_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.AI.NavMeshHit&,System.Int32)");
    auto raycast_filter_icall = binding<bool (*)(const Vector3*, const Vector3*, Hit*, int, int)>(
        "UnityEngine.AI.NavMesh::RaycastFilter_Injected(UnityEngine.Vector3&,UnityEngine.Vector3&,UnityEngine.AI.NavMeshHit&,System.Int32,System.Int32)");

    // Tile (0,0) is area 0 on x=[1,2], z=[0,2], portal right (side 0) to tile (1,0) area 31 on x=[2,4], z=[0,2].
    activate(1, decode(floor_bake()));
    Hit hit{};

    // Clear ray within tile (0,0).
    const Vector3 a{1.25f, 0.f, 1.0f}, b{1.75f, 0.f, 1.0f};
    CHECK(!raycast_icall(&a, &b, &hit, -1));
    CHECK(!hit.hit && hit.mask == 1 && std::abs(hit.position.x - 1.75f) < 1e-3f &&
          std::abs(hit.distance - 0.5f) < 1e-3f && hit.normal.x == 0.f && hit.normal.z == 0.f);

    // Clear ray crossing portal from area 0 into area 31.
    const Vector3 c{3.5f, 0.f, 1.0f};
    CHECK(!raycast_icall(&a, &c, &hit, -1));
    CHECK(!hit.hit && hit.mask == int(1u << 31) && std::abs(hit.position.x - 3.5f) < 1e-3f &&
          std::abs(hit.distance - 2.25f) < 1e-3f);

    // Blocked by area mask at portal x=2.0: reports filtered neighbor's area bit and inward normal (-1,0,0).
    CHECK(raycast_icall(&a, &c, &hit, 1 << 0));
    CHECK(hit.hit == 1 && hit.mask == int(1u << 31) && std::abs(hit.position.x - 2.0f) < 1e-3f &&
          std::abs(hit.distance - 0.75f) < 1e-3f && hit.normal.x < -0.99f);

    // Blocked by solid outer boundary wall at x=1.0: mask is 0, normal points inward (+1,0,0).
    const Vector3 west{0.0f, 0.f, 1.0f};
    CHECK(raycast_icall(&a, &west, &hit, -1));
    CHECK(hit.hit == 1 && hit.mask == 0 && std::abs(hit.position.x - 1.0f) < 1e-3f &&
          std::abs(hit.distance - 0.25f) < 1e-3f && hit.normal.x > 0.99f);

    // Same start and end point on NavMesh: clear, distance 0, mask 1.
    CHECK(!raycast_icall(&a, &a, &hit, -1));
    CHECK(!hit.hit && hit.mask == 1 && std::abs(hit.distance) < 1e-4f);

    // Off-mesh start or zero area mask: returns false with infinite distance/position.
    const Vector3 far_a{100.f, 0.f, 100.f}, far_b{105.f, 0.f, 100.f};
    CHECK(!raycast_icall(&far_a, &far_b, &hit, -1) && !hit.hit && hit.mask == 0 && std::isinf(hit.distance));
    CHECK(!raycast_icall(&a, &b, &hit, 0) && !hit.hit && hit.mask == 0 && std::isinf(hit.distance));

    // Agent-type filtered raycast matches default agent type 0 and rejects unmatched type 99.
    CHECK(!raycast_filter_icall(&a, &b, &hit, 0, -1) && hit.mask == 1);
    CHECK(!raycast_filter_icall(&a, &b, &hit, 99, -1) && std::isinf(hit.distance));

    deactivate(1);
}

void corridor_buffer_paths_and_raycasts() {
    // 300-tile strip along +X (x = 1..300, z = 0) with a bend at (300, 1) and a disconnected island at (302, 0).
    // Tile 280 uses area 3 (area-mask barrier), tile 300 uses area 2 (verifies raycast last_ref beyond 256 polys).
    Bake b = floor_bake();
    b.tiles.clear();
    for (int x = 1; x <= 300; ++x) {
        unsigned portals = (x > 1 ? 16u : 0u) | (x < 300 ? 1u : 0u) | (x == 300 ? 4u : 0u);
        int area = 0;
        if (x == 280) area = 3;
        else if (x == 300) area = 2;
        b.tiles.push_back(tile(x, 0, portals, area));
    }
    b.tiles.push_back(tile(300, 1, 64u, 0));   // connected north of tile 300
    b.tiles.push_back(tile(302, 0, 0u, 0));    // disconnected island east of tile 300
    activate(1, decode(b));

    const Vector3 origin{2.5f, 0.f, 1.0f};
    Path path;
    Hit hit{};

    // 1. Short corridor on a >256-node mesh (fits in stack corridor buffer).
    CHECK(calculate_path(origin, {20.5f, 0.f, 1.0f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() == 2);
    CHECK(std::abs(path.corners.front().x - 2.5f) < 1e-4f && std::abs(path.corners.back().x - 20.5f) < 1e-4f);

    // 2. Exact 256-polygon corridor boundary (tiles 1..256, still fits in stack buffer).
    CHECK(calculate_path(origin, {513.0f, 0.f, 1.0f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() == 2);
    CHECK(std::abs(path.corners.back().x - 513.0f) < 1e-4f);

    // 3. Long complete corridor exceeding 256 polygons (300 polys straight, 301 polys with bend).
    CHECK(calculate_path(origin, {601.0f, 0.f, 1.0f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() == 2);
    CHECK(std::abs(path.corners.back().x - 601.0f) < 1e-4f);

    CHECK(calculate_path({2.5f, 0.f, 0.5f}, {601.5f, 0.f, 3.5f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() == 3);
    CHECK(std::abs(path.corners[1].x - 600.0f) < 1e-4f && std::abs(path.corners[1].z - 2.0f) < 1e-4f);
    CHECK(std::abs(path.corners[2].x - 601.5f) < 1e-4f && std::abs(path.corners[2].z - 3.5f) < 1e-4f);

    // 4. Long partial corridors exceeding 256 polygons must reach the true closest polygon, not poly 256.
    CHECK(calculate_path(origin, {605.0f, 0.f, 1.0f}, -1, path));
    CHECK(path.status == Status::Partial && path.corners.size() == 2);
    CHECK(std::abs(path.corners.back().x - 602.0f) < 1e-4f);

    // Filtered barrier at tile 280 (x in [560, 562], area 3): partial path spans 279 polys (>256) to x=560.
    CHECK(calculate_path(origin, {601.0f, 0.f, 3.0f}, 1 << 0, path));
    CHECK(path.status == Status::Partial && path.corners.size() == 2);
    CHECK(std::abs(path.corners.back().x - 560.0f) < 1e-4f);

    // 5. Long carved corridor (>256 polygons with obstacle forcing repair_portals).
    const CarveBox obstacle{{541.0f, 0.f, 1.0f}, {0.1f, 0.5f, 0.2f}, identity};
    set_carve_boxes({obstacle});
    CHECK(calculate_path(origin, {601.0f, 0.f, 1.0f}, -1, path));
    CHECK(path.status == Status::Complete && path.corners.size() >= 4);
    avoids(path, obstacle, b.radius);
    set_carve_boxes({});

    // 6. Short raycast and exact-256-poly raycast (stack buffer).
    CHECK(!raycast(origin, {20.5f, 0.f, 1.0f}, -1, hit));
    CHECK(!hit.hit && hit.mask == 1 && std::abs(hit.position.x - 20.5f) < 1e-3f);

    CHECK(!raycast(origin, {513.0f, 0.f, 1.0f}, -1, hit));
    CHECK(!hit.hit && hit.mask == 1 && std::abs(hit.position.x - 513.0f) < 1e-3f);

    // 7. Long clear raycast exceeding 256 polygons (300 polys): must inspect tile 300 (area 2), not tile 256 (area 0).
    CHECK(!raycast(origin, {601.0f, 0.f, 1.0f}, -1, hit));
    CHECK(!hit.hit && hit.mask == (1 << 2) && std::abs(hit.position.x - 601.0f) < 1e-3f &&
          std::abs(hit.distance - 598.5f) < 1e-3f);

    // 8. Long raycast blocked by area mask at tile 280 (x=560, area 3): must report tile 280's area bit.
    CHECK(raycast(origin, {601.0f, 0.f, 1.0f}, 1 << 0, hit));
    CHECK(hit.hit == 1 && hit.mask == (1 << 3) && std::abs(hit.position.x - 560.0f) < 1e-3f &&
          std::abs(hit.distance - 557.5f) < 1e-3f && hit.normal.x < -0.99f);

    // 9. Long raycast blocked by outer boundary wall past tile 300 (x=602): mask 0, inward normal.
    CHECK(raycast(origin, {610.0f, 0.f, 1.0f}, -1, hit));
    CHECK(hit.hit == 1 && hit.mask == 0 && std::abs(hit.position.x - 602.0f) < 1e-3f &&
          std::abs(hit.distance - 599.5f) < 1e-3f && hit.normal.x < -0.99f);

    deactivate(1);
}

void validate_tile_bv_tree(const dtMeshTile* t) {
    CHECK(t && t->header);
    const dtMeshHeader& h = *t->header;
    CHECK(h.polyCount > 0);
    CHECK(h.bvNodeCount == 2 * h.polyCount - 1);
    CHECK(t->bvTree != nullptr);
    std::vector<int> seen(h.polyCount, 0);
    std::function<void(int, int)> check_subtree = [&](int idx, int limit) {
        CHECK(idx >= 0 && idx < limit);
        const dtBVNode& n = t->bvTree[idx];
        for (int k = 0; k < 3; ++k) CHECK(n.bmin[k] <= n.bmax[k]);
        if (n.i >= 0) {
            CHECK(n.i < h.polyCount);
            seen[n.i]++;
            return;
        }
        const int end = idx - n.i;
        CHECK(end > idx + 1 && end <= limit);
        for (int c = idx + 1; c < end; ++c) {
            for (int k = 0; k < 3; ++k) {
                CHECK(t->bvTree[c].bmin[k] >= n.bmin[k]);
                CHECK(t->bvTree[c].bmax[k] <= n.bmax[k]);
            }
        }
        const int left = idx + 1;
        const int left_end = t->bvTree[left].i >= 0 ? left + 1 : left - t->bvTree[left].i;
        CHECK(left_end > left && left_end < end);
        check_subtree(left, left_end);
        check_subtree(left_end, end);
    };
    check_subtree(0, h.bvNodeCount);
    for (int count : seen) CHECK(count == 1);
}

void carved_bv_tree_and_incremental_updates() {
    // 5x5 connected grid of 2x2 tiles: x in [2, 12], z in [2, 12] (tile coords 1..5).
    Bake grid = floor_bake();
    grid.tiles.clear();
    for (int tz = 1; tz <= 5; ++tz) {
        for (int tx = 1; tx <= 5; ++tx) {
            const unsigned portals = (tx > 1 ? 16u : 0u) | (tx < 5 ? 1u : 0u) |
                                     (tz > 1 ? 64u : 0u) | (tz < 5 ? 4u : 0u);
            grid.tiles.push_back(tile(tx, tz, portals, 0, 0.f));
        }
    }
    auto tile_index = [](int tx, int tz) { return (tz - 1) * 5 + (tx - 1); };
    auto tile_at = [](const dtNavMesh& m, int i) { return m.getTile(i); };

    // 1. BV-tree structural validity on carved tiles (boxes, rotated boxes, capsules)
    //    and exact query parity vs linear scan (bvNodeCount == 0).
    std::shared_ptr<Surface> s = decode(grid);
    CHECK(bool(s));
    activate(1, s);
    const std::vector<CarveBox> initial_boxes = {
        {{5.0f, 0.f, 5.0f}, {0.2f, 0.5f, 0.2f}, identity, 1},
        {{9.0f, 0.f, 9.0f}, {0.2f, 0.5f, 0.15f}, {0, std::sin(0.35f), 0, std::cos(0.35f)}, 1},
        {{7.0f, 0.f, 5.0f}, {0.25f, 0.5f, 0.25f}, identity, 0},  // capsule straddling seam
    };
    set_carve_boxes(initial_boxes);
    CHECK(bool(s->carved));
    for (int i = 0; i < s->carved->mesh.getMaxTiles(); ++i) {
        const dtMeshTile* t = tile_at(s->carved->mesh, i);
        if (t && t->header) validate_tile_bv_tree(t);
    }

    // Record query results with BV trees enabled, then compare against a fresh surface
    // whose carved tiles have bvNodeCount zeroed out (forcing O(N) linear scan).
    // Use asymmetric probe positions inside holes so the nearest point on the boundary is unique
    // (at the exact center of a symmetric square/octagon hole, multiple sides tie at equal distance).
    const Vector3 probes[] = {
        {4.92f, 0.f, 5.03f}, {4.3f, 0.f, 5.0f}, {7.08f, 0.f, 5.02f}, {7.6f, 0.f, 5.0f},
        {9.07f, 0.f, 8.94f}, {8.2f, 0.f, 8.8f}, {3.0f, 0.f, 3.0f}, {11.5f, 0.f, 11.5f},
        {6.0f, 1.2f, 6.0f}, {9.4f, 0.5f, 9.1f},
    };
    // Also check exact symmetric hole centers match distance identically.
    const Vector3 center_probes[] = {{5.0f, 0.f, 5.0f}, {7.0f, 0.f, 5.0f}, {9.0f, 0.f, 9.0f}};
    std::vector<Hit> bv_samples, bv_centers, bv_rays;
    std::vector<Path> bv_paths;
    for (Vector3 p : probes) {
        Hit h;
        sample_position(p, 2.5f, -1, h);
        bv_samples.push_back(h);
    }
    for (Vector3 p : center_probes) {
        Hit h;
        sample_position(p, 2.5f, -1, h);
        bv_centers.push_back(h);
    }
    const std::pair<Vector3, Vector3> pairs[] = {
        {{2.5f, 0.f, 5.0f}, {11.5f, 0.f, 5.0f}},
        {{2.5f, 0.f, 2.5f}, {11.5f, 0.f, 11.5f}},
        {{4.2f, 0.f, 4.2f}, {10.5f, 0.f, 10.5f}},
        {{6.2f, 0.f, 3.0f}, {8.5f, 0.f, 10.5f}},
    };
    for (auto [a, b] : pairs) {
        Hit h;
        raycast(a, b, -1, h);
        bv_rays.push_back(h);
        Path p;
        calculate_path(a, b, -1, p);
        CHECK(p.status == Status::Complete);
        bv_paths.push_back(std::move(p));
    }

    // Compare against forced linear scan (bvNodeCount = 0 on every tile).
    std::shared_ptr<Surface> linear = decode(grid);
    deactivate(1);
    activate(1, linear);
    for (int i = 0; i < linear->carved->mesh.getMaxTiles(); ++i) {
        const dtMeshTile* t = tile_at(linear->carved->mesh, i);
        if (t && t->header) const_cast<dtMeshHeader*>(t->header)->bvNodeCount = 0;
    }
    for (size_t i = 0; i < std::size(probes); ++i) {
        Hit h;
        sample_position(probes[i], 2.5f, -1, h);
        CHECK(h.hit == bv_samples[i].hit && h.mask == bv_samples[i].mask);
        if (h.hit) {
            CHECK(std::abs(h.distance - bv_samples[i].distance) < 1e-4f);
            CHECK(std::abs(h.position.x - bv_samples[i].position.x) < 1e-4f);
            CHECK(std::abs(h.position.y - bv_samples[i].position.y) < 1e-4f);
            CHECK(std::abs(h.position.z - bv_samples[i].position.z) < 1e-4f);
        }
    }
    for (size_t i = 0; i < std::size(center_probes); ++i) {
        Hit h;
        sample_position(center_probes[i], 2.5f, -1, h);
        CHECK(h.hit == bv_centers[i].hit && h.mask == bv_centers[i].mask);
        if (h.hit) CHECK(std::abs(h.distance - bv_centers[i].distance) < 1e-4f);
    }
    for (size_t i = 0; i < std::size(pairs); ++i) {
        Hit h;
        raycast(pairs[i].first, pairs[i].second, -1, h);
        CHECK(h.hit == bv_rays[i].hit && h.mask == bv_rays[i].mask);
        if (h.hit) {
            CHECK(std::abs(h.distance - bv_rays[i].distance) < 1e-4f);
            CHECK(std::abs(h.position.x - bv_rays[i].position.x) < 1e-4f);
            CHECK(std::abs(h.position.z - bv_rays[i].position.z) < 1e-4f);
        }
        Path p;
        calculate_path(pairs[i].first, pairs[i].second, -1, p);
        CHECK(p.status == bv_paths[i].status && p.corners.size() == bv_paths[i].corners.size());
        for (size_t k = 0; k < p.corners.size(); ++k) {
            CHECK(std::abs(p.corners[k].x - bv_paths[i].corners[k].x) < 1e-4f);
            CHECK(std::abs(p.corners[k].z - bv_paths[i].corners[k].z) < 1e-4f);
        }
    }
    deactivate(1);

    // 2. Incremental in-place updates: CarvedMesh and untouched tile buffers are reused,
    //    vanishing/reappearing tiles and total wipeout/recovery work, and final state matches
    //    a fresh full carve identically.
    set_carve_boxes({});
    s = decode(grid);
    activate(1, s);
    const CarveBox obs_a{{5.0f, 0.f, 5.0f}, {0.2f, 0.5f, 0.2f}, identity, 1};      // tile (2,2)
    const CarveBox obs_b1{{9.0f, 0.f, 9.0f}, {0.2f, 0.5f, 0.2f}, identity, 1};     // tile (4,4)
    const CarveBox obs_b2{{9.0f, 0.f, 11.0f}, {0.2f, 0.5f, 0.2f}, identity, 1};    // tile (4,5)
    set_carve_boxes({obs_a, obs_b1});
    const CarvedMesh* carved_ptr = s->carved.get();
    CHECK(carved_ptr != nullptr);
    const unsigned char* untouched_corner_data = tile_at(s->carved->mesh, tile_index(1, 5))->data;
    const unsigned char* unchanged_carved_data = tile_at(s->carved->mesh, tile_index(2, 2))->data;
    const unsigned char* moved_from_data = tile_at(s->carved->mesh, tile_index(4, 4))->data;

    // Move obs_b from tile (4,4) to tile (4,5): incremental update in-place.
    set_carve_boxes({obs_a, obs_b2});
    CHECK(s->carved.get() == carved_ptr);
    CHECK(tile_at(s->carved->mesh, tile_index(1, 5))->data == untouched_corner_data);
    CHECK(tile_at(s->carved->mesh, tile_index(2, 2))->data == unchanged_carved_data);
    CHECK(tile_at(s->carved->mesh, tile_index(4, 4))->data != moved_from_data);
    validate_tile_bv_tree(tile_at(s->carved->mesh, tile_index(4, 4)));
    validate_tile_bv_tree(tile_at(s->carved->mesh, tile_index(4, 5)));

    // Completely wipe out tile (3,3), then restore it, then wipe out all tiles, then recover.
    const CarveBox wipe_center{{7.0f, 0.f, 7.0f}, {0.8f, 1.f, 0.8f}, identity, 1};
    set_carve_boxes({obs_a, obs_b2, wipe_center});
    CHECK(s->carved.get() == carved_ptr);
    CHECK(tile_at(s->carved->mesh, tile_index(3, 3))->header == nullptr);
    Hit hit;
    CHECK(!sample_position({7.0f, 0.f, 7.0f}, 0.5f, -1, hit));

    const CarveBox wipe_all{{7.0f, 0.f, 7.0f}, {20.f, 2.f, 20.f}, identity, 1};
    set_carve_boxes({wipe_all});
    CHECK(s->carved.get() == carved_ptr);
    CHECK(s->carved->nodes == 0);
    CHECK(!sample_position({3.0f, 0.f, 3.0f}, 10.f, -1, hit));

    // Recover from total wipeout into a multi-obstacle carved layout, including a row of
    // obstacles near a tile seam to stress link growth and 2-hop neighbor link preservation.
    std::vector<CarveBox> final_boxes = {obs_a, obs_b2};
    // Add 4 small obstacles along tile (3,3)'s east seam x=8 to split multiple portals to tile (4,3).
    for (int k = 0; k < 4; ++k) {
        final_boxes.push_back({{7.85f, 0.f, 6.25f + k * 0.45f}, {0.02f, 0.5f, 0.02f}, identity, 1});
    }
    // Also add an obstacle above tile (1,1) that doesn't cut any tile vertically (exercises cached path_clear cutters).
    final_boxes.push_back({{3.0f, 10.f, 3.0f}, {0.2f, 0.5f, 0.2f}, identity, 1});
    set_carve_boxes(final_boxes);
    CHECK(s->carved.get() == carved_ptr);
    CHECK(s->carved->nodes > 0);
    for (int i = 0; i < s->carved->mesh.getMaxTiles(); ++i) {
        const dtMeshTile* t = tile_at(s->carved->mesh, i);
        if (t && t->header) validate_tile_bv_tree(t);
    }

    // Collect results from the incrementally updated CarvedMesh.
    const auto inc_tri = calculate_triangulation();
    std::vector<Hit> inc_samples, inc_rays;
    std::vector<Path> inc_paths;
    for (Vector3 p : probes) {
        Hit h;
        sample_position(p, 2.5f, -1, h);
        inc_samples.push_back(h);
    }
    for (auto [a, b] : pairs) {
        Hit h;
        raycast(a, b, -1, h);
        inc_rays.push_back(h);
        Path p;
        calculate_path(a, b, -1, p);
        CHECK(p.status == Status::Complete);
        inc_paths.push_back(std::move(p));
    }

    // Compare against a fresh full carve from scratch on an identical Surface.
    deactivate(1);
    std::shared_ptr<Surface> fresh = decode(grid);
    activate(1, fresh);  // activates with current global obstacles = final_boxes via full build
    CHECK(fresh->carved->nodes == s->carved->nodes);
    const auto fresh_tri = calculate_triangulation();
    CHECK(inc_tri.vertices.size() == fresh_tri.vertices.size());
    CHECK(inc_tri.indices.size() == fresh_tri.indices.size());
    for (int i = 0; i < fresh->carved->mesh.getMaxTiles(); ++i) {
        const dtMeshTile* ti = tile_at(s->carved->mesh, i);
        const dtMeshTile* tf = tile_at(fresh->carved->mesh, i);
        CHECK((ti->header != nullptr) == (tf->header != nullptr));
        if (ti->header) {
            CHECK(ti->header->polyCount == tf->header->polyCount);
            CHECK(ti->header->bvNodeCount == tf->header->bvNodeCount);
        }
    }
    for (size_t i = 0; i < std::size(probes); ++i) {
        Hit h;
        sample_position(probes[i], 2.5f, -1, h);
        CHECK(h.hit == inc_samples[i].hit && h.mask == inc_samples[i].mask);
        if (h.hit) {
            CHECK(std::abs(h.distance - inc_samples[i].distance) < 1e-5f);
            CHECK(std::abs(h.position.x - inc_samples[i].position.x) < 1e-5f);
            CHECK(std::abs(h.position.z - inc_samples[i].position.z) < 1e-5f);
        }
    }
    for (size_t i = 0; i < std::size(pairs); ++i) {
        Hit h;
        raycast(pairs[i].first, pairs[i].second, -1, h);
        CHECK(h.hit == inc_rays[i].hit && h.mask == inc_rays[i].mask);
        if (h.hit) {
            CHECK(std::abs(h.distance - inc_rays[i].distance) < 1e-5f);
            CHECK(std::abs(h.position.x - inc_rays[i].position.x) < 1e-5f);
            CHECK(std::abs(h.position.z - inc_rays[i].position.z) < 1e-5f);
        }
        Path p;
        calculate_path(pairs[i].first, pairs[i].second, -1, p);
        CHECK(p.status == inc_paths[i].status && p.corners.size() == inc_paths[i].corners.size());
        for (size_t k = 0; k < p.corners.size(); ++k) {
            CHECK(std::abs(p.corners[k].x - inc_paths[i].corners[k].x) < 1e-5f);
            CHECK(std::abs(p.corners[k].z - inc_paths[i].corners[k].z) < 1e-5f);
        }
    }

    set_carve_boxes({});
    deactivate(1);

    // 3. Exercise non-dirty neighbor reallocation (exceeding link_slack = 16) and 2-hop link
    //    preservation: place 18 tiny notches inside tile (2,3) touching seam x=6 without cutting
    //    tile (3,3), so tile (3,3) (non-dirty neighbor) must be reallocated while its 2-hop
    //    neighbor tile (4,3) stays untouched. Verify 2-hop paths survive in both directions.
    {
        Bake fine = grid;
        fine.radius = 0.01f;
        std::shared_ptr<Surface> fs = decode(fine);
        activate(1, fs);
        const CarveBox anchor{{3.0f, 0.f, 3.0f}, {0.1f, 0.5f, 0.1f}, identity, 1};
        set_carve_boxes({anchor});
        const CarvedMesh* fptr = fs->carved.get();
        const dtMeshTile* nei_before = tile_at(fs->carved->mesh, tile_index(3, 3));
        const int max_links_before = nei_before->header->maxLinkCount;
        const unsigned char* twohop_data_before = tile_at(fs->carved->mesh, tile_index(4, 3))->data;
        std::vector<CarveBox> many = {anchor};
        for (int k = 0; k < 18; ++k) {
            // Each box spans x=[5.88, 6.00] (after +0.01 radius), cutting tile (2,3) into 19+ border
            // segments along x=6 without entering tile (3,3) (x > 6).
            many.push_back({{5.94f, 0.f, 6.08f + k * 0.105f}, {0.05f, 0.5f, 0.01f}, identity, 1});
        }
        set_carve_boxes(many);
        CHECK(fs->carved.get() == fptr);
        // Confirm tile (3,3) actually grew its maxLinkCount (reallocated) while 2-hop tile (4,3) stayed untouched.
        CHECK(tile_at(fs->carved->mesh, tile_index(3, 3))->header->maxLinkCount > max_links_before);
        CHECK(tile_at(fs->carved->mesh, tile_index(4, 3))->data == twohop_data_before);
        Path across;
        CHECK(calculate_path({4.2f, 0.f, 7.0f}, {11.5f, 0.f, 7.0f}, -1, across));
        CHECK(across.status == Status::Complete);
        CHECK(calculate_path({11.5f, 0.f, 7.0f}, {6.5f, 0.f, 7.0f}, -1, across));
        CHECK(across.status == Status::Complete);
        set_carve_boxes({});
        deactivate(1);
    }

    // 4. Regression for P1: flat baked tile with bvNodeCount == 0, bvQuantFactor == 0, and
    //    vertices slightly overshooting h.bmax within bound_eps must not be hidden by build_bv_tree().
    {
        Bake flat = floor_bake();
        Blob blob = tile(1, 0, 0);  // x in [2, 4], y in [0, 0], z in [0, 2]
        const uint32_t zero_u32 = 0;
        const float zero_f32 = 0.0f;
        std::memcpy(blob.data() + 40, &zero_u32, 4);  // bvNodeCount = 0
        std::memcpy(blob.data() + 68, &zero_f32, 4);  // bvQuantFactor = 0
        blob.resize(blob.size() - 16);                // strip trailing BV node
        // Raise all 4 vertices by +8e-5f above h.bmax.y (= 0) and overshoot v2.x above h.bmax.x (= 4),
        // both within decode()'s bound_eps = max(1e-4f, cell_size * 0.01f) = 2.5e-3f.
        // With fallback qfac = 65530 / 2 = 32765, unclamped (8e-5 * 32765 = 2.62) would produce
        // leaf.bmin[1] == 2 > query.bmax[1] == 1 and hide every carved polygon on the tile.
        const float y_over = 8e-5f;
        for (int v = 0; v < 4; ++v) std::memcpy(blob.data() + 72 + v * 12 + 4, &y_over, 4);
        const float x_over = 4.0f + 5e-4f;
        std::memcpy(blob.data() + 72 + 2 * 12 + 0, &x_over, 4);
        flat.tiles = {std::move(blob)};

        std::shared_ptr<Surface> fs = decode(flat);
        CHECK(bool(fs));
        activate(1, fs);
        const CarveBox hole{{3.0f, 0.f, 1.0f}, {0.2f, 0.5f, 0.2f}, identity, 1};
        set_carve_boxes({hole});
        CHECK(bool(fs->carved));
        validate_tile_bv_tree(tile_at(fs->carved->mesh, 0));

        const Vector3 flat_probes[] = {
            {2.2f, 0.f, 1.0f}, {3.95f, 0.f, 1.95f}, {2.95f, 0.f, 1.02f}, {3.8f, 0.f, 0.2f},
        };
        std::vector<Hit> flat_bv;
        for (Vector3 p : flat_probes) {
            Hit h;
            CHECK(sample_position(p, 1.0f, -1, h));
            flat_bv.push_back(h);
        }
        // Compare against forced linear scan (bvNodeCount = 0).
        const_cast<dtMeshHeader*>(tile_at(fs->carved->mesh, 0)->header)->bvNodeCount = 0;
        for (size_t i = 0; i < std::size(flat_probes); ++i) {
            Hit h;
            CHECK(sample_position(flat_probes[i], 1.0f, -1, h));
            CHECK(std::abs(h.distance - flat_bv[i].distance) < 1e-4f);
            CHECK(std::abs(h.position.x - flat_bv[i].position.x) < 1e-4f);
            CHECK(std::abs(h.position.z - flat_bv[i].position.z) < 1e-4f);
        }
        set_carve_boxes({});
        deactivate(1);
    }

    // 5. Incremental-to-full-rebuild fallback when carved polyCount exceeds existing maxPolys.
    {
        Bake dense = floor_bake();
        dense.radius = 0.005f;
        dense.tiles = {tile(1, 0, 0)};  // x in [2, 4], z in [0, 2]
        std::shared_ptr<Surface> ds = decode(dense);
        CHECK(bool(ds));
        activate(1, ds);
        const CarveBox single{{2.2f, 0.f, 0.2f}, {0.03f, 0.5f, 0.03f}, identity, 1};
        set_carve_boxes({single});
        CHECK(bool(ds->carved));
        const int max_polys_before = ds->carved->mesh.getParams()->maxPolys;
        CHECK(max_polys_before == 64);

        // 7x7 grid of small non-overlapping square holes splits the single quad into >64 convex pieces,
        // exceeding m_polyBits (maxPolys = 64) and forcing the incremental-to-full-rebuild fallback.
        std::vector<CarveBox> holes;
        for (int gz = 0; gz < 7; ++gz) {
            for (int gx = 0; gx < 7; ++gx) {
                holes.push_back({{2.22f + gx * 0.26f, 0.f, 0.22f + gz * 0.26f},
                                 {0.04f, 0.5f, 0.04f}, identity, 1});
            }
        }
        set_carve_boxes(holes);
        CHECK(bool(ds->carved));
        CHECK(tile_at(ds->carved->mesh, 0)->header->polyCount > max_polys_before);
        CHECK(ds->carved->mesh.getParams()->maxPolys > max_polys_before);
        validate_tile_bv_tree(tile_at(ds->carved->mesh, 0));

        Path p_fallback;
        CHECK(calculate_path({2.05f, 0.f, 0.05f}, {3.95f, 0.f, 1.95f}, -1, p_fallback));
        CHECK(p_fallback.status == Status::Complete);
        deactivate(1);

        // Verify parity with a fresh carve from scratch.
        std::shared_ptr<Surface> ds_fresh = decode(dense);
        activate(1, ds_fresh);
        CHECK(tile_at(ds_fresh->carved->mesh, 0)->header->polyCount ==
              tile_at(ds->carved->mesh, 0)->header->polyCount);
        Path p_fresh;
        CHECK(calculate_path({2.05f, 0.f, 0.05f}, {3.95f, 0.f, 1.95f}, -1, p_fresh));
        CHECK(p_fresh.status == p_fallback.status && p_fresh.corners.size() == p_fallback.corners.size());
        for (size_t k = 0; k < p_fresh.corners.size(); ++k) {
            CHECK(std::abs(p_fresh.corners[k].x - p_fallback.corners[k].x) < 1e-5f);
            CHECK(std::abs(p_fresh.corners[k].z - p_fallback.corners[k].z) < 1e-5f);
        }
        set_carve_boxes({});
        deactivate(1);
    }

    // 6. wall_ends (local_boundary / restore_wall_ends) parity on a dirty tile and its non-dirty
    //    neighbor after an incremental update, plus clean clearing when the cut moves away.
    {
        Bake strip = floor_bake();
        strip.tiles = {tile(0, 0, 1), tile(1, 0, 16 | 1), tile(2, 0, 16)};
        std::shared_ptr<Surface> ss = decode(strip);
        CHECK(bool(ss));
        activate(1, ss);

        // First carve tile 0 so CarvedMesh exists.
        const CarveBox tile0_box{{1.4f, 0.f, 1.0f}, {0.05f, 0.5f, 0.05f}, identity, 1};
        set_carve_boxes({tile0_box});
        const CarvedMesh* sptr = ss->carved.get();
        CHECK(sptr != nullptr);

        // Incrementally add a cut inside tile 1 ([2,4]x[0,2]) flush with seam x=4 from z=0.5 to z=1.5
        // (with radius=0.3: center x=3.6, half_x=0.1 -> x in [3.2, 4.0]; z in [0.5, 1.5]).
        // Tile 1 is dirty while tile 2 ([4,6]x[0,2]) stays an uncut non-dirty neighbor whose
        // shared portal at x=4 splits at z=0.5 and z=1.5 (where 8-bit packing rounds inward).
        const CarveBox seam_cut{{3.6f, 0.f, 1.0f}, {0.1f, 0.5f, 0.2f}, identity, 1};
        set_carve_boxes({tile0_box, seam_cut});
        CHECK(ss->carved.get() == sptr);
        CHECK(tile_at(ss->carved->mesh, 1)->header->polyCount > 1);
        CHECK(tile_at(ss->carved->mesh, 2)->header->polyCount == 1);

        // Grazing headings at z = 0.4995f from both dirty tile 1 (+X) and non-dirty neighbor tile 2 (-X)
        // must see the exact unrounded z = 0.5 wall end rather than the 63/255 (~0.494118) inward rounding.
        Boundary inc_b_dirty, inc_b_nei;
        const Vector3 p_dirty{3.0f, 0.f, 0.4995f}, h_dirty{1.2f, 0.f, 0.f};
        const Vector3 p_nei{4.3f, 0.f, 0.4995f}, h_nei{-1.2f, 0.f, 0.f};
        const auto v_dirty = avoid_walls(p_dirty, h_dirty, h_dirty, 4, -1, 0, &inc_b_dirty, 1.5f);
        const auto v_nei = avoid_walls(p_nei, h_nei, h_nei, 4, -1, 0, &inc_b_nei, 1.5f);
        CHECK(v_dirty.x == h_dirty.x && v_dirty.z == 0.f);
        CHECK(v_nei.x == h_nei.x && v_nei.z == 0.f);

        // Verify local_boundary edges match a fresh full carve bit-for-bit on both tiles.
        deactivate(1);
        std::shared_ptr<Surface> ss_fresh = decode(strip);
        activate(1, ss_fresh);
        Boundary fresh_b_dirty, fresh_b_nei;
        avoid_walls(p_dirty, h_dirty, h_dirty, 4, -1, 0, &fresh_b_dirty, 1.5f);
        avoid_walls(p_nei, h_nei, h_nei, 4, -1, 0, &fresh_b_nei, 1.5f);
        CHECK(inc_b_dirty.count == fresh_b_dirty.count && inc_b_dirty.count > 0);
        for (int i = 0; i < inc_b_dirty.count; ++i) {
            CHECK(inc_b_dirty.edges[i].origin.x == fresh_b_dirty.edges[i].origin.x);
            CHECK(inc_b_dirty.edges[i].origin.z == fresh_b_dirty.edges[i].origin.z);
            CHECK(inc_b_dirty.edges[i].delta.x == fresh_b_dirty.edges[i].delta.x);
            CHECK(inc_b_dirty.edges[i].delta.z == fresh_b_dirty.edges[i].delta.z);
        }
        CHECK(inc_b_nei.count == fresh_b_nei.count && inc_b_nei.count > 0);
        for (int i = 0; i < inc_b_nei.count; ++i) {
            CHECK(inc_b_nei.edges[i].origin.x == fresh_b_nei.edges[i].origin.x);
            CHECK(inc_b_nei.edges[i].origin.z == fresh_b_nei.edges[i].origin.z);
            CHECK(inc_b_nei.edges[i].delta.x == fresh_b_nei.edges[i].delta.x);
            CHECK(inc_b_nei.edges[i].delta.z == fresh_b_nei.edges[i].delta.z);
        }

        // Now incrementally remove seam_cut on ss and confirm wall_ends on tiles 1 & 2 clear cleanly.
        deactivate(1);
        set_carve_boxes({});
        activate(1, ss);
        set_carve_boxes({tile0_box, seam_cut});
        const CarvedMesh* sptr2 = ss->carved.get();
        set_carve_boxes({tile0_box});
        CHECK(ss->carved.get() == sptr2);
        CHECK(ss->carved->wall_ends[1].empty() && ss->carved->wall_ends[2].empty());
        Boundary open_seam;
        CHECK(local_boundary(open_seam, {4.0f, 0.f, 1.0f}, 0.5f, -1, 0, nullptr, 0) && open_seam.count == 0);
        set_carve_boxes({});
        deactivate(1);
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    malformed();
    tile_bound_epsilon();
    obstacle_unload();
    queries();
    spatial_sample_position();
    raycast_queries();
    corridor_buffer_paths_and_raycasts();
    triangulation();
    edge_projection();
    wall_selection();
    carving();
    capsule_carving();
    conforming_carving();
    split_portal();
    carving_layers();
    obstacle_lifecycle();
    carved_bv_tree_and_incremental_updates();
    return 0;
}

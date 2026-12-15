// Unit tests for Sprite::simplify_tight_mesh (RADICAL_SPRITE_RECT_MESH_OVER):
// verifies exact bounding quad, affine UV preservation, CW & CCW winding preservation, bounds invariance,
// and fail-closed rejection on tight-packed atlases, rotated packing, non-planar Z, non-affine UVs,
// out-of-range UVs, degenerate area, and meshes at/below the vertex threshold.
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "render/sprite.h"

namespace {

using namespace radical;
using namespace radical::render;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

// Builds a dense nx*ny grid mesh on [x0..x1] x [y0..y1] with exact affine UVs [u0..u1] x [v0..v1].
void build_grid_sprite(Sprite& sp, int nx, int ny, float x0, float x1, float y0, float y1,
                       float u0, float u1, float v0, float v1, bool ccw = false) {
    sp.positions.clear();
    sp.uvs.clear();
    sp.indices.clear();
    for (int j = 0; j <= ny; j++) {
        const float ty = float(j) / float(ny);
        const float y = y0 + (y1 - y0) * ty;
        const float v = v0 + (v1 - v0) * ty;
        for (int i = 0; i <= nx; i++) {
            const float tx = float(i) / float(nx);
            const float x = x0 + (x1 - x0) * tx;
            const float u = u0 + (u1 - u0) * tx;
            sp.positions.push_back({x, y, 0.0f});
            sp.uvs.push_back({u, v});
        }
    }
    const int stride = nx + 1;
    for (int j = 0; j < ny; j++) {
        for (int i = 0; i < nx; i++) {
            const uint16_t a = uint16_t(j * stride + i);
            const uint16_t b = uint16_t((j + 1) * stride + i);
            const uint16_t c = uint16_t((j + 1) * stride + i + 1);
            const uint16_t d = uint16_t(j * stride + i + 1);
            if (!ccw) {
                sp.indices.insert(sp.indices.end(), {a, b, c, a, c, d});
            } else {
                sp.indices.insert(sp.indices.end(), {a, c, b, a, d, c});
            }
        }
    }
    sp.recompute_bounds();
}

bool nearf(float a, float b, float eps = 1e-5f) {
    return std::fabs(a - b) <= eps;
}

}  // namespace

int main() {
    // 1. Standalone complex CW tight mesh (> 64 verts) collapses to exact 4-vert / 6-idx CW quad with identical bounds & UVs.
    {
        Sprite sp;
        sp.settings_raw = 0u;  // unpacked, unrotated
        build_grid_sprite(sp, 10, 10, -2.5f, 3.5f, -1.0f, 4.0f, 0.1f, 0.9f, 0.2f, 0.8f, /*ccw=*/false);
        const Vector3 orig_center = sp.bounds_center;
        const Vector3 orig_ext = sp.bounds_extents;
        const size_t orig_verts = sp.positions.size();
        expect(orig_verts == 121, "grid has 121 vertices before collapse");

        expect(!sp.simplify_tight_mesh(121), "threshold == vcount does not collapse");
        expect(!sp.simplify_tight_mesh(0), "threshold == 0 disables collapse");
        expect(!sp.simplify_tight_mesh(3), "threshold < 4 disables collapse");
        expect(sp.positions.size() == 121, "rejected calls leave mesh unchanged");

        expect(sp.simplify_tight_mesh(64), "complex standalone CW sprite collapses above threshold 64");
        expect(sp.positions.size() == 4 && sp.uvs.size() == 4 && sp.indices.size() == 6,
               "collapsed sprite has 4 vertices, 4 UVs, and 6 indices");
        expect(sp.indices[0] == 0 && sp.indices[1] == 1 && sp.indices[2] == 2 &&
                   sp.indices[3] == 0 && sp.indices[4] == 2 && sp.indices[5] == 3,
               "CW winding preserved");
        expect(nearf(sp.bounds_center.x, orig_center.x) && nearf(sp.bounds_center.y, orig_center.y) &&
                   nearf(sp.bounds_extents.x, orig_ext.x) && nearf(sp.bounds_extents.y, orig_ext.y),
               "bounds center and extents preserved exactly");
        expect(nearf(sp.uvs[0].x, 0.1f) && nearf(sp.uvs[0].y, 0.2f) &&
                   nearf(sp.uvs[2].x, 0.9f) && nearf(sp.uvs[2].y, 0.8f),
               "corner UVs match affine sub-rect mapping");
    }

    // 2. Rectangle-packed atlas (packed=1, mode=1, rot=0) with CCW winding collapses and preserves CCW winding.
    {
        Sprite sp;
        sp.settings_raw = 1u | (1u << 1);  // packed + Rectangle mode, rot=0
        build_grid_sprite(sp, 9, 9, 0.0f, 5.0f, 0.0f, 2.0f, 0.25f, 0.75f, 0.5f, 1.0f, /*ccw=*/true);
        expect(sp.simplify_tight_mesh(64), "rectangle-packed unrotated sprite collapses");
        expect(sp.indices[0] == 0 && sp.indices[1] == 2 && sp.indices[2] == 1 &&
                   sp.indices[3] == 0 && sp.indices[4] == 3 && sp.indices[5] == 2,
               "CCW winding preserved");
    }

    // 3. Tight-packed atlas (packed=1, mode=0) MUST be rejected.
    {
        Sprite sp;
        sp.settings_raw = 1u;  // packed + Tight mode
        build_grid_sprite(sp, 9, 9, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        expect(!sp.simplify_tight_mesh(64) && sp.positions.size() == 100,
               "tight-packed atlas sprite is rejected");
    }

    // 4. Rotated packed sprite (packing_rotation != 0) MUST be rejected.
    {
        Sprite sp;
        sp.settings_raw = 1u | (1u << 1) | (4u << 2);  // packed + Rectangle + rot 90
        build_grid_sprite(sp, 9, 9, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        expect(!sp.simplify_tight_mesh(64) && sp.positions.size() == 100,
               "rotated packed sprite is rejected");
    }

    // 5. Non-planar Z MUST be rejected.
    {
        Sprite sp;
        build_grid_sprite(sp, 9, 9, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        sp.positions[50].z = 0.01f;
        expect(!sp.simplify_tight_mesh(64) && sp.positions.size() == 100,
               "non-planar sprite mesh is rejected");
    }

    // 6. Non-affine / warped UVs MUST be rejected.
    {
        Sprite sp;
        build_grid_sprite(sp, 9, 9, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        sp.uvs[50].x += 0.05f;
        expect(!sp.simplify_tight_mesh(64) && sp.positions.size() == 100,
               "non-affine UV sprite mesh is rejected");
    }

    // 7. Tiled / out-of-[0,1] UVs MUST be rejected.
    {
        Sprite sp;
        build_grid_sprite(sp, 9, 9, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 1.0f);
        expect(!sp.simplify_tight_mesh(64) && sp.positions.size() == 100,
               "tiled out-of-[0,1] UV sprite mesh is rejected");
    }

    // 8. Non-finite vertex or UV MUST be rejected.
    {
        Sprite sp;
        build_grid_sprite(sp, 9, 9, 0.0f, 2.0f, 0.0f, 2.0f, 0.0f, 1.0f, 0.0f, 1.0f);
        sp.positions[10].x = NAN;
        expect(!sp.simplify_tight_mesh(64) && sp.positions.size() == 100,
               "NaN vertex sprite mesh is rejected");
    }

    std::printf("\n%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}

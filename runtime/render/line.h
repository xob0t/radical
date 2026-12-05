// UnityEngine.LineRenderer: a strip through its positions, each point as wide as the width curve says (times the
// width multiplier) and coloured by the colour gradient, both over the line's length. View alignment faces the
// camera; TransformZ lies in the transform's XY plane. Texture modes: Stretch (u 0..1 over the length), Tile (u in
// world units), DistributePerSegment (u 0..1 over the points), RepeatPerSegment (u = the point's index); Static as
// Stretch. Joints are mitred (the side the average of the two segments', scaled to keep their width; capped at 4x).
// Not drawn: corner and cap vertices (the ends are flat).
#pragma once

#include <cstdint>
#include <vector>

#include "core/math.h"
#include "particles/particles.h"
#include "render/sprite.h"

namespace radical::render {

class LineRenderer final : public Renderer {
public:
    LineRenderer() : Renderer(ClassID::LineRenderer, DeferRegister{}) { register_object(); }
    ~LineRenderer() override { begin_destroy(); }

    std::vector<Vector3> positions;
    float width_multiplier = 1;
    particles::Curve width_curve;  // over the line's length; empty: 1
    particles::Gradient color_gradient;
    int32_t corner_vertices = 0, cap_vertices = 0;
    int32_t alignment = 0;     // LineAlignment: 0 View, 1 TransformZ
    int32_t texture_mode = 0;  // LineTextureMode: 0 Stretch, 1 Tile, 2 DistributePerSegment, 3 RepeatPerSegment, 4 Static
    Vector2 texture_scale{1, 1};
    float shadow_bias = 0.5f;
    bool generate_lighting_data = false;
    bool use_world_space = true;
    bool loop = false;
    bool apply_active_color_space = true;

    float width_at(float t) const;        // the width curve (empty: 0) times the multiplier
    float max_half_width() const;          // half the widest the curve's keys make it
    bool looped() const;                   // loop, with at least three positions
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
};

// The centre of the line's positions in world space (for sorting), in one pass over them.
Vector3 line_world_center(const LineRenderer* r);

// The strip `r` draws for a camera at `cam_forward` (world space), in world space: two vertices per point (the side
// at -width/2 first, v 0, then +width/2, v 1), triangle-list indices. False when there's nothing to draw.
struct LineGeometry {
    std::vector<Vector3> positions;
    std::vector<Vector2> uv;
    std::vector<Color> colors;
    std::vector<uint16_t> indices;
};
bool build_line_geometry(const LineRenderer* r, const Vector3& cam_forward, LineGeometry& out);

}  // namespace radical::render

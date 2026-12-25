// UnityEngine.LineRenderer and TrailRenderer: strips through points, each point as wide as the width curve says
// (times the width multiplier) and coloured by the colour gradient. A line's curves run over its length (0 at the
// first position); a trail's from its head (0, at the transform) to its tail (1, the oldest point, `time` seconds
// old). View alignment faces the camera; TransformZ lies in the transform's XY plane. Texture modes: Stretch (u over
// the curves' 0..1), Tile (u in world units), DistributePerSegment (u 0..1 over the points), RepeatPerSegment (u = the
// point's index); Static as Stretch. Joints are mitred (the side the average of the two segments', scaled to keep
// their width; capped at 4x). Not drawn: corner and cap vertices (the ends are flat).
#pragma once

#include <cstdint>
#include <vector>

#include "core/math.h"
#include "particles/particles.h"
#include "render/sprite.h"

namespace radical::render {

// The settings LineRenderer and TrailRenderer share (Unity's LineParameters).
struct LineParameters {
    float width_multiplier = 1;
    particles::Curve width_curve;  // over the strip (see above); empty: 0 wide, as Unity's
    particles::Gradient color_gradient;
    int32_t corner_vertices = 0, cap_vertices = 0;
    int32_t alignment = 0;     // LineAlignment: 0 View, 1 TransformZ
    int32_t texture_mode = 0;  // LineTextureMode: 0 Stretch, 1 Tile, 2 DistributePerSegment, 3 RepeatPerSegment, 4 Static
    Vector2 texture_scale{1, 1};
    float shadow_bias = 0.5f;
    bool generate_lighting_data = false;

    float width_at(float t) const;  // the width curve times the multiplier
    float max_half_width() const;   // half the widest the curve's keys make it
};

// A strip's vertices: two per point (the side at -width/2 first, v 0, then +width/2, v texture_scale.y), clockwise
// triangles as the camera sees them (Unity's front faces).
struct LineGeometry {
    std::vector<Vector3> positions;
    std::vector<Vector2> uv;
    std::vector<Color> colors;
    std::vector<uint16_t> indices;
};

// The strip through world-space `pts`, each with its place `t` on the curves (0..1) and its distance along the strip
// `dist`, lying across `normal` (the camera's forward for View alignment). With `loop`, the last point repeats the
// first and the ends join. False (out empty) for fewer than two points or more than 16-bit indices hold.
bool build_strip(const std::vector<Vector3>& pts, const std::vector<float>& t, const std::vector<float>& dist, bool loop,
                 const LineParameters& p, const Vector3& normal, LineGeometry& out);

class LineRenderer final : public Renderer, public LineParameters {
public:
    LineRenderer() : Renderer(ClassID::LineRenderer, DeferRegister{}) { register_object(); }
    ~LineRenderer() override { begin_destroy(); }

    std::vector<Vector3> positions;
    bool use_world_space = true;
    bool loop = false;
    bool apply_active_color_space = true;

    bool looped() const;  // loop, with at least three positions
    void invalidate_bounds() noexcept { bounds_dirty_ = true; }
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
    void compute_world_bounds(Vector3& center, Vector3& extents) const override;

private:
    // Main-thread only: Unity's LineRenderer caches its width half-extent in Renderer.bounds/localBounds and only
    // refreshes it when positions or useWorldSpace change (verified across Frame 0 -> Frame 1 in Unity 6000.3.23f1
    // probe mesh-texture-line). Frustum culling (line_world_bounds) reads max_half_width() directly so wide animated
    // lines are never stale-culled.
    float bounds_half_width() const;
    mutable float cached_bounds_pad_ = -1.0f;
    mutable size_t cached_bounds_count_ = 0;
    mutable bool cached_bounds_world_ = true;
    mutable bool bounds_dirty_ = true;
};

// The centre of the line's positions in world space (for sorting), in one pass over them.
Vector3 line_world_center(const LineRenderer* r);

// World-space AABB for frustum culling, with width/miter padded in world units (never scaled by transform).
bool line_world_bounds(const LineRenderer* r, Vector3& center, Vector3& extents);

// The line's strip for a camera looking along `cam_forward` (world space). False when there's nothing to draw.
bool build_line_geometry(const LineRenderer* r, const Vector3& cam_forward, LineGeometry& out);

// TrailRenderer: while emitting, a point where the transform is whenever it has moved minVertexDistance from the last
// one; points older than `time` seconds (game time) go; the strip runs from the transform (the head, while emitting)
// through the points, newest first; Stretch UVs run over its length, the curves over the points' ages. Autodestruct
// destroys the GameObject once it has had points and hasn't moved for `time`.
class TrailRenderer final : public Renderer, public LineParameters {
public:
    TrailRenderer() : Renderer(ClassID::TrailRenderer, DeferRegister{}) { register_object(); }
    ~TrailRenderer() override { begin_destroy(); }

    struct Point {
        Vector3 position;
        float time = 0;  // game time it was made
    };
    std::vector<Point> points;  // oldest first (GetPosition(0))
    float time = 5;
    float min_vertex_distance = 0.1f;
    bool autodestruct = false;
    bool emitting = true;
    bool apply_active_color_space = true;
    int64_t updated_frame = -1;
    float last_moved_time = 0;       // game time of the first point or the last one made by a move (autodestruct)
    Vector3 last_point_position{0, 0, 0};
    bool had_points = false;

    // Adds and drops points for the frame (once per frame, whichever camera draws first). False when autodestruct
    // destroyed the GameObject.
    bool update();
    void compute_local_bounds(Vector3& center, Vector3& extents) const override;
};

// Updates every enabled trail on an active GameObject, once per frame (after LateUpdate, before cameras draw).
void update_trails();

// The trail's strip for a camera looking along `cam_forward`. False when there's nothing to draw.
bool build_trail_geometry(TrailRenderer* r, const Vector3& cam_forward, LineGeometry& out);

// World-space AABB for frustum culling, with width/miter padded in world units (never scaled by transform).
bool trail_world_bounds(const TrailRenderer* r, Vector3& center, Vector3& extents);

}  // namespace radical::render

namespace radical {
RADICAL_OBJECT_CAST_CLASS_ID(render::LineRenderer, ClassID::LineRenderer);
RADICAL_OBJECT_CAST_CLASS_ID(render::TrailRenderer, ClassID::TrailRenderer);
}  // namespace radical

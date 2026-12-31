// What the simulation (simulate.cpp) shares with drawing (render.cpp) and the bindings.
#pragma once

#include "particles/math.h"
#include "particles/particles.h"

namespace radical::particles {

// Salts of the draw-time / query-time randoms (particles/math.h rand01): fixed per particle.
// Shared by render.cpp (quads/meshes/BakeMesh) and simulate.cpp (GetCurrentSize*/GetCurrentColor).
enum DrawSalt : uint32_t {
    kSaltRow = 101,
    kSaltStartFrame,
    kSaltFrameCurve,
    kSaltFlipX,
    kSaltFlipY,
    kSaltColorLife,
    kSaltColorSpeed,
    kSaltSizeX,
    kSaltSizeY,
    kSaltSizeSpeedX,
    kSaltSizeSpeedY,
    kSaltSizeZ,
    kSaltSizeSpeedZ,
};

// Where a system's particles live (its simulation space) and how emitter-local and world vectors reach it.
struct Frame {
    Vector3 emitter_pos{0, 0, 0};
    Mat3 emitter_rot;
    Vector3 scale{1, 1, 1};        // what scales particle sizes and start velocities (scaling mode)
    Vector3 shape_scale{1, 1, 1};  // what scales the shape's positions
    // sim -> world: space_pos + space_rot * (space_scale * p)
    Vector3 space_pos{0, 0, 0};
    Mat3 space_rot;
    Mat3 space_rot_inv;            // space_rot.transposed(), precomputed by make_frame
    Vector3 space_scale{1, 1, 1};
    Vector3 inv_space_scale{1, 1, 1};  // safe_inv(space_scale), precomputed by make_frame
    Mat3 local_to_sim;  // an emitter-local vector (before scale) into sim space
    Mat3 world_to_sim;  // a world vector into sim space
    // The step being simulated: the emitter's world position at its start (new particles are placed between it and
    // emitter_pos by their birth time, in world and custom space) and its length.
    Vector3 prev_emitter_pos{0, 0, 0};
    float step_dt = 0;
    bool space_is_identity = false;
    bool space_rot_is_identity = false;
    bool space_scale_is_one = false;
    bool emitter_rot_is_identity = false;
    bool local_to_sim_is_identity = false;
    bool emitter_moved = false;
    bool is_local_space = false;

    Vector3 to_world(Vector3 p) const {
        if (space_is_identity) return p;
        if (space_rot_is_identity) return space_scale_is_one ? (space_pos + p) : (space_pos + mul(space_scale, p));
        return space_pos + space_rot * (space_scale_is_one ? p : mul(space_scale, p));
    }
    Vector3 vector_to_world(Vector3 v) const {
        if (space_is_identity) return v;
        if (space_rot_is_identity) return space_scale_is_one ? v : mul(space_scale, v);
        return space_rot * (space_scale_is_one ? v : mul(space_scale, v));
    }
};

// The texture sheet frame a particle shows (0 .. frames-1): frame over time (lifetime, speed or FPS) plus the start
// frame, both fractions of the sheet. t: normalized age; speed: world speed.
int32_t sheet_frame(const TextureSheetModule& ts, const Particle& p, float t, float speed, int32_t frames);

// TEST-ONLY: how many systems update() looks at (those on active GameObjects).
size_t active_system_count();
// Fast single-precision sin/cos used for Vita billboard quad rotation (tested directly on PC).
void fast_sincos(float a, float& s, float& c);

// True when every active color source on `c` stays within LDR [0, 1] and can use compact 24B UNorm8 vertices.
bool system_uses_unorm8_color(const SystemConfig& c);

// The frame of a system's Transform now; false without one.
bool make_frame(const ParticleSystem* ps, Frame& f);
// Lightweight render-only frame: populates only what append_quads / renderer_world_bounds read
// (skips space_rot_inv, inv_space_scale, local_to_sim, world_to_sim, shape_scale, and unused emitter transforms).
bool make_render_frame(const ParticleSystem* ps, int32_t render_alignment, Frame& f);
// Refreshes the Sprites-mode TextureSheetModule cache (aspect & pivot bounds) when sprites/textures change.
void ensure_sprite_sheet_cache(const TextureSheetModule& ts);
// Returns conservative local vertex max-abs extents for a Mesh-mode ParticleSystemRenderer, or false if unavailable.
bool renderer_mesh_max_abs(const ParticleSystemRenderer* r, Vector3& out_max_abs);
Vector3 world_to_sim_point(const Frame& f, Vector3 wp);
Vector3 safe_inv(Vector3 s);
// Releases cached mesh emission sampling tables for a retired/destroyed Mesh (called by particles::forget_mesh).
void forget_mesh_shape_cache(int32_t mesh_id);
// TEST-ONLY: override MeshShapeCache byte budget (0 restores platform default) and clear all cached slots.
void set_mesh_shape_cache_budget_for_test(size_t max_total_bytes);
void clear_mesh_shape_cache_for_test();

}  // namespace radical::particles

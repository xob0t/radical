// What the simulation (simulate.cpp) shares with drawing (render.cpp) and the bindings.
#pragma once

#include "particles/math.h"
#include "particles/particles.h"

namespace radical::particles {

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
    bool emitter_rot_is_identity = false;
    bool local_to_sim_is_identity = false;
    bool emitter_moved = false;

    Vector3 to_world(Vector3 p) const { return space_is_identity ? p : space_pos + space_rot * mul(space_scale, p); }
    Vector3 vector_to_world(Vector3 v) const { return space_is_identity ? v : space_rot * mul(space_scale, v); }
};

// The texture sheet frame a particle shows (0 .. frames-1): frame over time (lifetime, speed or FPS) plus the start
// frame, both fractions of the sheet. t: normalized age; speed: world speed.
int32_t sheet_frame(const TextureSheetModule& ts, const Particle& p, float t, float speed, int32_t frames);

// TEST-ONLY: how many systems update() looks at (those on active GameObjects).
size_t active_system_count();

// The frame of a system's Transform now; false without one.
bool make_frame(const ParticleSystem* ps, Frame& f);
Vector3 world_to_sim_point(const Frame& f, Vector3 wp);
Vector3 safe_inv(Vector3 s);

}  // namespace radical::particles

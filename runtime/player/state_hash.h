// Per-frame state checksum, for gating any game's behaviour changes without game-specific trace code
// (docs/run-harness.md, "State hash"). Off by default; when off, the player's calls are one load and a branch.
//
//   RADICAL_STATE_HASH=1         after each frame's LateUpdate (and its pending destroys), one
//                                `STATE f=<frame> h=<hash> n=<entries>` line in <run>/state.tsv
//   RADICAL_STATE_HASH=fixed     the same, plus a `FIXED f=<frame> s=<step> h=<hash> n=<entries>` line after every
//                                FixedUpdate step (after its physics and WaitForFixedUpdate coroutines)
//   RADICAL_STATE_HASH_DETAIL=<frame>[,<frame>...]
//                                on those frames, also one DETAIL line per entry: every value that went into the
//                                hash, with the GameObject's path, so tools/state_diff.py can name the first object
//                                and field two runs differ in
//
// The hash covers, sorted by kind and instance id (never by pointer or table slot): Time.frameCount, time and
// fixedTime and UnityEngine.Random's state; every active GameObject's world position, rotation and lossy scale; every
// simulated Rigidbody2D's position, angle, velocity and angular velocity; every enabled Animator's current state and
// normalized time per layer. Values go in as exact float bits. Reading them changes nothing in the game.
#pragma once

#include <string>

namespace radical::player::state_hash {

extern bool g_on;     // RADICAL_STATE_HASH set
extern bool g_fixed;  // RADICAL_STATE_HASH=fixed

// Reads the environment and opens <run_dir>/state.tsv when on. Call once, before the frame loop.
void init(const std::string& run_dir);
// Hashes the state now: after the frame's update (step < 0), or after FixedUpdate step `step` of the frame.
void record(int frame, int step);
inline void frame_end(int frame) {
    if (g_on) record(frame, -1);
}
inline void fixed_step(int frame, int step) {
    if (g_fixed) record(frame, step);
}
// Closes the file and logs what the hashing cost.
void shutdown();

}  // namespace radical::player::state_hash

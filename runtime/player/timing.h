// Frame time and pacing, by Unity's rules.
//
// Time: each frame's unscaled delta is the real time since the previous frame started. Frame 0, as Unity's first
// frame: time doesn't move, though deltaTime reads Unity's start-up delta (0.02 s), so one FixedUpdate runs, at 0;
// deterministic time instead advances it by one step like every frame (two FixedUpdates). Time.frameCount is the frame
// number + 1. deltaTime is the delta, capped at maximumDeltaTime, times timeScale; the fixed-step catch-up loop
// (player.cpp) then runs FixedUpdate until fixed time reaches game time.
//
// Pacing, as Unity's standalone player:
//   vSyncCount 1..4   the present waits for that many vertical blanks (the display paces);
//                     targetFrameRate is ignored
//   vSyncCount 0      targetFrameRate > 0: the frame loop sleeps to that rate;
//                     targetFrameRate -1 (or 0): uncapped
//
// Deterministic mode, RADICAL_FIXED_DT=1: every frame advances unscaled time by the project's Fixed Timestep (the
// TimeManager asset: games that scale fixedDeltaTime with a slow motion don't change the cadence), game time by that
// times timeScale (so FixedUpdate runs from game time as usual), realtimeSinceStartup follows the same virtual clock,
// nothing sleeps and presents don't wait for vblank. As Unity's captureFramerate, maximumDeltaTime caps neither deltaTime nor
// the FixedUpdate catch-up then. RADICAL_FIXED_DT=<n> with n > 1 advances 1/n s per frame
// instead. Frame N then shows the same picture on every run and every machine (the host also
// fixes the class libraries' random seeds then, see hosts/pc/main.cpp).
//
// RADICAL_FIXED_DT_AFTER_UPDATE=1 keeps the initial frame at time zero, matching
// scripts that enable captureFramerate during their first Update. The deterministic
// cadence then starts on frame 1. Frame numbering is unchanged.
// RADICAL_UNSCALED_TRACE can supply recorded frame deltas and timestamps for
// the unscaled clock independently of the deterministic simulation interval.
//
// RADICAL_VSYNC=<0..4> overrides vSyncCount for pacing, as a driver's vsync setting would.
//
// Legacy TimeManager assets store float seconds. Each scaled delta rounds to float and accumulates in double.
// With RationalTime assets, game time, fixed time and Time.fixedDeltaTime use Unity's ticks (1/141120000 s). A
// frame's delta and fixedDeltaTime are truncated to whole ticks (Time.fixedDeltaTime = 0.02f reads back as
// 0.0199999921), and a fixed step is due once fixedTime + fixedDeltaTime <= time, compared in ticks. Which frame a
// FixedUpdate lands on then matches Unity's to the frame (a 50 fps frame is 2822399 ticks, a 0.016 s step 2257920).
#pragma once

#include <cstdint>
#include <iosfwd>

namespace radical::player::timing {

constexpr int64_t kTicksPerSecond = 141120000;

void init();                 // at start, after the settings are in player::state
void begin_frame(int frame); // sets the frame's time in player::state
// Applies one frame's unscaled delta to player::state (sampling timeScale, capping scaled
// deltaTime at maximumDeltaTime, and resetting the per-frame fixed-step budget). Called by
// begin_frame and directly by unit tests that drive synthetic frame deltas.
// `ticks`, when given, is the delta in ticks (timing.h's top), for a delta a float can't hold exactly.
void advance_frame_time(int frame, float unscaled_dt, int64_t ticks = -1);
// Read one Update row after advancing the simulation. A bad row leaves both clocks untouched.
bool apply_unscaled_sample(std::istream& input, double previous_time);
// Fixed-step catch-up check following Unity's documented Time.fixedDeltaTime, Time.timeScale
// and Time.maximumDeltaTime rules: evaluates the next step against state.time using the current
// state.fixed_delta_time (rather than a timestamp pre-committed with the previous step's
// fixedDeltaTime), skips fixed steps on frames whose sampled timeScale is 0, and bounds
// per-frame fixed-step work consistently with state.maximum_delta_time across step changes.
// When due, publishes state.fixed_time, snapshots state.fixed_step_delta_time for the in-flight
// step, increments state.fixed_steps, and returns true; returns false when caught up.
bool step_fixed_time();
// Select the project's TimeManager clock before applying its fixed timestep.
void use_float_timestep(bool enabled);
// Time.fixedDeltaTime's setter preserves seconds on the float clock and truncates to ticks on the rational clock.
void set_fixed_delta_time(double seconds);
void end_frame();            // after the present: sleeps for targetFrameRate when it paces
// Real seconds since the current frame started: its own work so far, before any pacing sleep and without the time
// exclude_from_frame_work took out.
double frame_work_seconds();
// Takes time out of the current frame's work (frames.tsv work_ms): a wait in the frame that isn't the frame's work,
// as when a present only waits for the GPU (gfx::Device::take_present_wait_seconds).
void exclude_from_frame_work(double seconds);
// After the player was suspended: the next frame's delta counts from now, so the time spent
// suspended doesn't become catch-up time (realtimeSinceStartup still includes it, as in Unity).
void resume();
// Marks that a synchronous scene load ran during the current frame so the next real-time frame's
// unscaled delta is capped to one nominal frame (matching Unity's off-thread LoadSceneAsync and
// preventing unscaled scene-entry fade-outs/timers from completing in a single frame).
void note_scene_load();
bool deterministic();
double realtime_since_startup();
// The swap interval for the present: vSyncCount, or 0 when the loop paces itself (deterministic time, or a window
// that is never shown).
int present_interval();

}  // namespace radical::player::timing

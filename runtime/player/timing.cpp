// Frame time and pacing; see timing.h.
#include "player/timing.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/log.h"
#include "core/platform.h"
#include "gfx/device.h"
#include "player/player.h"
#include "player/screen.h"

namespace radical::player::timing {

namespace {

double g_start = 0;                // platform::now() at init
bool g_inited = false;
bool g_fixed = false;
int g_vsync_override = -1;        // RADICAL_VSYNC, like a driver's vsync override
double g_fixed_step = 0;          // deterministic mode: seconds per frame (RADICAL_FIXED_DT=<n>, or the project's
                                  // fixedDeltaTime from the first frame on)
double g_frame_start = 0;         // real time the current frame started
double g_next_deadline = 0;       // targetFrameRate pacing
float g_frame_time_scale = 1.0f;  // state.time_scale sampled at advance_frame_time
double g_frame_fixed_elapsed = 0; // fixed-time advance already executed in the current frame
bool g_scene_loaded = false;      // synchronous scene load ran on the previous frame

// Stats for the log: real frame times over a window.
int g_stat_frames = 0;
double g_stat_start = 0, g_stat_min = 1e9, g_stat_max = 0;
int g_stat_fixed_steps_base = 0;
double g_stat_game_base = 0;

double now() { return platform::now() - g_start; }

void sleep_until(double deadline) { platform::sleep_until(deadline + g_start); }

}  // namespace

void init() {
    if (g_inited) return;
    g_inited = true;
    g_start = platform::now();
    if (const char* e = std::getenv("RADICAL_FIXED_DT"); e && *e && std::strcmp(e, "0") != 0) {
        g_fixed = true;
        double v = std::atof(e);
        g_fixed_step = v > 1.0 ? 1.0 / v : 0.0;  // 0: the project's fixedDeltaTime, taken at the first frame
    }
    if (const char* e = std::getenv("RADICAL_VSYNC"); e && *e) {
        g_vsync_override = std::clamp(std::atoi(e), 0, 4);
        RLOG("time", "RADICAL_VSYNC=%d: overrides QualitySettings.vSyncCount for pacing", g_vsync_override);
    }
    if (g_fixed && g_fixed_step > 0)
        RLOG("time", "deterministic time (RADICAL_FIXED_DT): %s s per frame, no pacing", std::to_string(g_fixed_step).c_str());
}

bool deterministic() { return g_fixed; }

double realtime_since_startup() {
    if (!g_inited) init();
    // Deterministic: the virtual clock, so code that times itself by it (InControl) replays.
    if (g_fixed) return state.unscaled_time;
    return now();
}

namespace {
// The vSyncCount the frame rate follows (RADICAL_VSYNC overrides it).
int vsync_count() { return std::clamp(g_vsync_override >= 0 ? g_vsync_override : state.vsync_count, 0, 4); }
bool window_hidden() { return std::strcmp(gfx::window_mode(), "hidden") == 0; }
}  // namespace

int present_interval() {
    // Deterministic frames aren't paced, and a window that is never shown is paced by end_frame: its present can't
    // be left to wait for vblank, which for a hidden window can take half a second.
    if (g_fixed || window_hidden()) return 0;
    return vsync_count();
}

void begin_frame(int frame) {
    if (!g_inited) init();
    const bool had_scene_load = g_scene_loaded;
    g_scene_loaded = false;
    double t = now();
    float dt;
    if (frame == 0) {
        dt = 0;
        g_next_deadline = t;
    } else if (g_fixed) {
        // A deterministic frame lasts one fixed step of real time whatever timeScale is: unscaled time (and
        // realtimeSinceStartup, WaitForSecondsRealtime, unscaled Animators) advances by it, game time by it times
        // timeScale, and the fixed-step loop runs FixedUpdate from game time. A 0.02 hit-stop timed in unscaled time
        // lasts 0.02 s of frames.
        if (g_fixed_step <= 0) {
            // The project's Fixed Timestep (the TimeManager asset), not the live fixedDeltaTime: games scale that with
            // a slow motion (0.016 * timeScale), and the cadence must not follow it.
            double project = assets::is_open() ? assets::settings().fixed_delta_time : state.fixed_delta_time;
            g_fixed_step = project >= 0.0001 ? project : 0.02;
            RLOG("time", "deterministic time (RADICAL_FIXED_DT): the project's fixedDeltaTime, %s s per frame, no pacing",
                 std::to_string(g_fixed_step).c_str());
        }
        dt = float(g_fixed_step);
    } else {
        dt = float(t - g_frame_start);
        if (had_scene_load) {
            const float nominal = (assets::is_open() && assets::settings().fixed_delta_time >= 0.001)
                                      ? float(assets::settings().fixed_delta_time)
                                      : (state.fixed_delta_time > 0.0f ? state.fixed_delta_time : (1.0f / 60.0f));
            const float cap = std::clamp(nominal, 1.0f / 60.0f, 1.0f / 30.0f);
            if (dt > cap) dt = cap;
        }
    }
    const double real_dt = t - g_frame_start;
    g_frame_start = t;
    advance_frame_time(frame, dt);

    // A line every 300 frames: real frame rate and FixedUpdate rate.
    if (frame == 1) {
        g_stat_start = t;
        g_stat_frames = 0;
        g_stat_fixed_steps_base = state.fixed_steps;
        g_stat_game_base = state.time;
    } else if (frame > 1) {
        g_stat_frames++;
        g_stat_min = std::min(g_stat_min, real_dt);
        g_stat_max = std::max(g_stat_max, real_dt);
        if (g_stat_frames == 300) {
            double span = t - g_stat_start;
            double game = state.time - g_stat_game_base;
            int steps = state.fixed_steps - g_stat_fixed_steps_base;
            RLOG("time",
                 "frames %d-%d: %.1f fps real (frame %.2f-%.2f ms); FixedUpdate %.1f/s real, %.1f per game s; "
                 "vSyncCount %d, targetFrameRate %d, display %.2f Hz",
                 frame - 300, frame - 1, 300 / span, g_stat_min * 1000, g_stat_max * 1000, steps / span,
                 game > 0 ? steps / game : 0.0, state.vsync_count, state.target_frame_rate, screen::refresh_rate());
            g_stat_game_base = state.time;
            g_stat_start = t;
            g_stat_frames = 0;
            g_stat_min = 1e9;
            g_stat_max = 0;
            g_stat_fixed_steps_base = state.fixed_steps;
        }
    }
}

void advance_frame_time(int frame, float dt) {
    state.frame_count = frame;
    state.unscaled_delta_time = dt;
    g_frame_time_scale = state.time_scale;
    g_frame_fixed_elapsed = 0.0;
    // maximumDeltaTime caps the scaled delta (Time.deltaTime), and with it how far game time and
    // so the FixedUpdate catch-up can run in one frame. unscaledDeltaTime stays the real delta.
    state.delta_time = std::min(dt * state.time_scale, state.maximum_delta_time);
    state.unscaled_time += dt;
    state.time += state.delta_time;
}

double frame_work_seconds() { return now() - g_frame_start; }

bool step_fixed_time() {
    if (!(state.fixed_delta_time > 0)) return false;
    // Paused frames skip FixedUpdate entirely, even if fixedDeltaTime was lowered with a
    // leftover partial-step remainder from an earlier frame.
    if (!(g_frame_time_scale > 0.0f)) return false;
    // Bound fixed-step work per frame consistently with maximumDeltaTime across step changes.
    // On a constant fixedDeltaTime = f schedule, the prior leftover r < f - 1e-9 and this frame's
    // delta <= M, so before the final due step n, (n - 1) * f = g_frame_fixed_elapsed < M; allowing
    // a step while g_frame_fixed_elapsed <= M + 1e-9 preserves constant-step schedules identically
    // (including fixedDeltaTime > maximumDeltaTime, since step 1 starts at 0) while capping a
    // shrunk-step catch-up burst to maximumDeltaTime + one step per frame.
    const double max_dt = double(state.maximum_delta_time);
    if (g_frame_fixed_elapsed > max_dt + 1e-9) return false;
    // The first fixed step runs at time 0 (when time moves); every subsequent step evaluates
    // state.fixed_time + current state.fixed_delta_time so changing Time.fixedDeltaTime (e.g.
    // scaling it with Time.timeScale during a hit-stop) takes effect immediately rather than
    // waiting on a step time pre-committed with the old fixedDeltaTime.
    const float step_dt = state.fixed_delta_time;
    const double advance = state.fixed_steps == 0 ? 0.0 : double(step_dt);
    const double next = state.fixed_steps == 0 ? 0.0 : state.fixed_time + advance;
    const bool due = next < state.time - 1e-9 ||
                     (next <= state.time + 1e-9 && state.time_scale > 0);
    if (!due) return false;
    // Publish Time.fixedTime and snapshot this step's delta before FixedUpdate dispatch.
    state.fixed_time = next;
    state.fixed_step_delta_time = step_dt;
    state.fixed_steps++;
    g_frame_fixed_elapsed += advance;
    return true;
}

void end_frame() {
    if (g_fixed) return;
    double t = now();
    int vsync = vsync_count();
    double period;
    if (vsync > 0) {
        period = vsync / std::max(1.0, screen::refresh_rate());
        if (!window_hidden()) {
            // A shown window's present waited for vblank. When it didn't (an occluded or
            // minimised window returns at once), hold the display's rate here.
            if (t - g_frame_start < period * 0.5) sleep_until(g_frame_start + period);
            g_next_deadline = now();
            return;
        }
        // A window that is never shown presents without waiting (present_interval): pace as the display would.
    } else if (state.target_frame_rate > 0) {
        period = 1.0 / state.target_frame_rate;
    } else {
        g_next_deadline = t;
        return;
    }
    g_next_deadline += period;
    if (t >= g_next_deadline) {
        // Missed the deadline: count the next period from now, so the next frame isn't cut short
        // to catch up.
        g_next_deadline = t;
        return;
    }
    sleep_until(g_next_deadline);
}

void note_scene_load() { g_scene_loaded = true; }

void resume() {
    if (!g_inited) init();
    g_scene_loaded = false;
    double t = now();
    g_frame_start = t;
    g_next_deadline = t;
    // The stats window restarts too, so the suspension doesn't read as one long frame.
    g_stat_start = t;
    g_stat_frames = 0;
    g_stat_min = 1e9;
    g_stat_max = 0;
    g_stat_fixed_steps_base = state.fixed_steps;
    g_stat_game_base = state.time;
}

}  // namespace radical::player::timing

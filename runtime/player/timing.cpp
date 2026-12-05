// Frame time and pacing; see timing.h.
#include "player/timing.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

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
double g_fixed_step = 0;          // deterministic mode: seconds per frame, 0 = fixedDeltaTime
double g_frame_start = 0;         // real time the current frame started
double g_next_deadline = 0;       // targetFrameRate pacing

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
        g_fixed_step = v > 1.0 ? 1.0 / v : 0.0;
    }
    if (const char* e = std::getenv("RADICAL_VSYNC"); e && *e) {
        g_vsync_override = std::clamp(std::atoi(e), 0, 4);
        RLOG("time", "RADICAL_VSYNC=%d: overrides QualitySettings.vSyncCount for pacing", g_vsync_override);
    }
    if (g_fixed)
        RLOG("time", "deterministic time (RADICAL_FIXED_DT): %s per frame, no pacing",
             g_fixed_step > 0 ? (std::to_string(g_fixed_step) + " s").c_str() : "fixedDeltaTime");
}

bool deterministic() { return g_fixed; }

double realtime_since_startup() {
    if (!g_inited) init();
    // Deterministic: the virtual clock, so code that times itself by it (InControl) replays.
    if (g_fixed) return state.unscaled_time;
    return now();
}

int present_interval() {
    if (g_fixed) return 0;
    return std::clamp(g_vsync_override >= 0 ? g_vsync_override : state.vsync_count, 0, 4);
}

void begin_frame(int frame) {
    if (!g_inited) init();
    double t = now();
    float dt;
    if (frame == 0) {
        dt = 0;
        g_next_deadline = t;
    } else if (g_fixed && g_fixed_step > 0) {
        dt = float(g_fixed_step);
    } else if (g_fixed) {
        // One FixedUpdate per frame: game time advances by fixedDeltaTime, so the frame's real (unscaled)
        // length is fixedDeltaTime / timeScale. Games that slow time down scale fixedDeltaTime with it
        // (0.016 * timeScale); taking fixedDeltaTime itself as the unscaled step slowed their unscaled
        // timers by the same factor, and a 0.02 hit-stop timed in unscaled time lasted 50 times too long.
        // At timeScale 0 the frame keeps the last real length.
        static float last_unscaled = 0.0f;
        dt = state.time_scale > 0.0f ? state.fixed_delta_time / state.time_scale
                                     : (last_unscaled > 0.0f ? last_unscaled : state.fixed_delta_time);
        last_unscaled = dt;
    } else {
        dt = float(t - g_frame_start);
    }
    const double real_dt = t - g_frame_start;
    g_frame_start = t;
    state.frame_count = frame;
    state.unscaled_delta_time = dt;
    // maximumDeltaTime caps the scaled delta (Time.deltaTime), and with it how far game time and
    // so the FixedUpdate catch-up can run in one frame. unscaledDeltaTime stays the real delta.
    state.delta_time = std::min(dt * state.time_scale, state.maximum_delta_time);
    state.unscaled_time += dt;
    state.time += state.delta_time;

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

double frame_work_seconds() { return now() - g_frame_start; }

void end_frame() {
    if (g_fixed) return;
    double t = now();
    int vsync = present_interval();
    double period;
    if (vsync > 0) {
        period = vsync / std::max(1.0, screen::refresh_rate());
        if (std::strcmp(gfx::window_mode(), "hidden") != 0) {
            // A shown window's present waited for vblank. When it didn't (an occluded or
            // minimised window returns at once), hold the display's rate here.
            if (t - g_frame_start < period * 0.5) sleep_until(g_frame_start + period);
            g_next_deadline = now();
            return;
        }
        // A window that is never shown doesn't wait in its present: pace as the display would.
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

void resume() {
    if (!g_inited) init();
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

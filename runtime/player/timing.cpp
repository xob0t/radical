// Frame time and pacing; see timing.h.
#include "player/timing.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/log.h"
#include "gfx/device.h"
#include "player/player.h"
#include "player/screen.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace radical::player::timing {

namespace {

LARGE_INTEGER g_freq, g_start;
bool g_inited = false;
bool g_fixed = false;
int g_vsync_override = -1;        // RADICAL_VSYNC, like a driver's vsync override
double g_fixed_step = 0;          // deterministic mode: seconds per frame, 0 = fixedDeltaTime
double g_frame_start = 0;         // real time the current frame started
double g_next_deadline = 0;       // targetFrameRate pacing
HANDLE g_timer = nullptr;

// Stats for the log: real frame times over a window.
int g_stat_frames = 0;
double g_stat_start = 0, g_stat_min = 1e9, g_stat_max = 0;
int g_stat_fixed_steps_base = 0;
double g_stat_game_base = 0;

double now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart - g_start.QuadPart) / double(g_freq.QuadPart);
}

void sleep_until(double deadline) {
    for (;;) {
        double left = deadline - now();
        if (left <= 0) return;
        if (left > 0.0015) {
            // Waitable timer to ~0.5 ms before, then spin: Sleep alone overshoots by a tick.
            double coarse = left - 0.001;
            if (g_timer) {
                LARGE_INTEGER due;
                due.QuadPart = -LONGLONG(coarse * 1e7);  // relative, 100 ns units
                if (SetWaitableTimer(g_timer, &due, 0, nullptr, nullptr, FALSE)) {
                    WaitForSingleObject(g_timer, INFINITE);
                    continue;
                }
            }
            Sleep(DWORD(coarse * 1000));
        } else {
            YieldProcessor();
        }
    }
}

}  // namespace

void init() {
    if (g_inited) return;
    g_inited = true;
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_start);
    if (const char* e = std::getenv("RADICAL_FIXED_DT"); e && *e && std::strcmp(e, "0") != 0) {
        g_fixed = true;
        double v = std::atof(e);
        g_fixed_step = v > 1.0 ? 1.0 / v : 0.0;
    }
    if (const char* e = std::getenv("RADICAL_VSYNC"); e && *e) {
        g_vsync_override = std::clamp(std::atoi(e), 0, 4);
        RLOG("time", "RADICAL_VSYNC=%d: overrides QualitySettings.vSyncCount for pacing", g_vsync_override);
    }
    g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_timer) {
        g_timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
        timeBeginPeriod(1);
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
    } else if (g_fixed) {
        dt = float(g_fixed_step > 0 ? g_fixed_step : state.fixed_delta_time);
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

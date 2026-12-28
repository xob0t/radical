// Frame time and pacing; see timing.h.
#include "player/timing.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/env_switch.h"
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
std::ifstream g_unscaled_trace;
int g_vsync_override = -1;        // RADICAL_VSYNC, like a driver's vsync override
double g_fixed_step = 0;          // deterministic mode: seconds per frame (RADICAL_FIXED_DT=<n>, or the project's
                                  // fixedDeltaTime from the first frame on)
double g_frame_start = 0;         // real time the current frame started
double g_frame_excluded = 0;      // of the current frame's time, what exclude_from_frame_work took out
double g_next_deadline = 0;       // targetFrameRate pacing
float g_frame_time_scale = 1.0f;  // state.time_scale sampled at advance_frame_time
bool g_float_timestep = false;
bool g_fixed_dt_project = false;  // deterministic mode on the project's Fixed Timestep (RADICAL_FIXED_DT=1)
int64_t g_frame_fixed_elapsed = 0;  // fixed-time advance (ticks) already executed in the current frame
float g_fixed_delta_seen = -1;    // state.fixed_delta_time when g_fixed_delta_ticks was taken
int64_t g_fixed_delta_ticks = 0;  // Time.fixedDeltaTime in ticks
bool g_scene_loaded = false;      // synchronous scene load ran on the previous frame
bool g_capture_frame = false;     // this frame comes from the deterministic clock: maximumDeltaTime caps nothing
bool g_first_frame_delta = false; // the first real-time frame: deltaTime reads kStartupDeltaTime
constexpr float kStartupDeltaTime = 0.02f;

// Stats for the log: real frame times over a window.
int g_stat_frames = 0;
double g_stat_start = 0, g_stat_min = 1e9, g_stat_max = 0;
int g_stat_fixed_steps_base = 0;
double g_stat_game_base = 0;

double now() { return platform::now() - g_start; }

// Seconds to ticks as Unity converts them: truncated, in double precision (0.02f is 2822399 ticks, 0.016f 2257920).
// A value that already is a whole number of ticks (a RationalTime from the TimeManager asset, read as a double) keeps
// it rather than losing one to the double's rounding.
int64_t to_ticks(double seconds) {
    if (!(seconds > 0)) return 0;
    const double x = seconds * double(kTicksPerSecond);
    const double whole = std::nearbyint(x);
    return std::fabs(x - whole) < 1e-6 ? int64_t(whole) : int64_t(x);
}
double from_ticks(int64_t ticks) { return double(ticks) / double(kTicksPerSecond); }
// state.time and state.fixed_time always hold a whole number of ticks (or a value a test wrote): read them back.
int64_t ticks_of(double seconds) { return std::llround(seconds * double(kTicksPerSecond)); }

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
        if (const char* file = std::getenv("RADICAL_UNSCALED_TRACE")) {
            g_unscaled_trace.open(file);
            if (!g_unscaled_trace) {
                RERROR("time", "cannot open RADICAL_UNSCALED_TRACE");
                std::_Exit(2);
            }
        }
    }
    if (const char* e = std::getenv("RADICAL_VSYNC"); e && *e) {
        g_vsync_override = std::clamp(std::atoi(e), 0, 4);
        RLOG("time", "RADICAL_VSYNC=%d: overrides QualitySettings.vSyncCount for pacing", g_vsync_override);
    }
    if (g_fixed && g_fixed_step > 0)
        RLOG("time", "deterministic time (RADICAL_FIXED_DT): %s s per frame, no pacing", std::to_string(g_fixed_step).c_str());
}

bool deterministic() {
    if (!g_inited) init();  // RADICAL_FIXED_DT, even for a caller ahead of the player's init (the audio engine)
    return g_fixed;
}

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

bool apply_unscaled_sample(std::istream& input, double previous_time) {
    // Reject absurdly large finite trace deltas (e.g. 1e12 s) so corrupted captures
    // cannot drive deterministic audio/frame loops into unbounded work.
    constexpr double kMaxUnscaledTraceDt = 60.0;
    std::string line;
    if (!std::getline(input, line)) return false;
    std::istringstream row(line);
    row.imbue(std::locale::classic());
    int update;
    float delta;
    double time;
    auto separator = [&] { return row.peek() == ' ' || row.peek() == '\t'; };
    if (!(row >> update) || update != state.frame_count || !separator() ||
        !(row >> delta) || !separator() || !(row >> time) || !(row >> std::ws).eof() ||
        !std::isfinite(delta) || delta < 0.0f || double(delta) > kMaxUnscaledTraceDt ||
        !std::isfinite(time) || time < previous_time)
        return false;
    state.unscaled_delta_time = delta;
    state.unscaled_time = time;
    return true;
}

void begin_frame(int frame) {
    if (!g_inited) init();
    const bool had_scene_load = g_scene_loaded;
    g_scene_loaded = false;
    double t = now();
    float dt;
    int64_t ticks = -1;  // the frame's delta in ticks, when it isn't dt's
    if (frame == 0) g_next_deadline = t;
    // A recorder that sets captureFramerate inside its first Update sees a regular
    // startup frame before the first capture interval elapses.
    if (frame == 0 && (!g_fixed || env_switch("RADICAL_FIXED_DT_AFTER_UPDATE", false))) {
        // Unity's first real-time frame: deltaTime reads its start-up delta (0.02 s), but time doesn't move, so one
        // FixedUpdate runs, at 0 (tests/conformance: Unity's player without captureFramerate).
        dt = 0;
        g_first_frame_delta = true;
    } else if (g_fixed) {
        // A deterministic frame, the first one too, lasts one fixed step of real time whatever timeScale is (Unity's
        // captureFramerate: its first Update already sees time at one step, after FixedUpdates at 0 and one step,
        // tests/conformance time-50): unscaled time (and
        // realtimeSinceStartup, WaitForSecondsRealtime, unscaled Animators) advances by it, game time by it times
        // timeScale, and the fixed-step loop runs FixedUpdate from game time. A 0.02 hit-stop timed in unscaled time
        // lasts 0.02 s of frames.
        if (g_fixed_step <= 0) {
            // The project's Fixed Timestep (the TimeManager asset), not the live fixedDeltaTime: games scale that with
            // a slow motion (0.016 * timeScale), and the cadence must not follow it.
            double project = assets::is_open() ? assets::settings().fixed_delta_time : state.fixed_delta_time;
            g_fixed_step = project >= 0.0001 ? project : 0.02;
            g_fixed_dt_project = true;
            RLOG("time", "deterministic time (RADICAL_FIXED_DT): the project's fixedDeltaTime, %s s per frame, no pacing",
                 std::to_string(g_fixed_step).c_str());
        }
        dt = float(g_fixed_step);
        // RADICAL_FIXED_DT=<n>: Unity's captureFramerate, a float 1/n truncated to ticks (50 fps: 2822399). The
        // project's step: its own ticks (a 2822399-tick Fixed Timestep is a 2822399-tick frame, one step a frame).
        ticks = g_fixed_dt_project ? to_ticks(g_fixed_step) : to_ticks(double(dt));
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
    g_frame_excluded = 0;
    const double previous_unscaled = state.unscaled_time;
    advance_frame_time(frame, dt, ticks);
    // captureFramerate controls simulation, but a recorded Update may see a
    // different wall interval. Never feed that interval to the fixed-step loop.
    if (g_unscaled_trace.is_open() && !apply_unscaled_sample(g_unscaled_trace, previous_unscaled)) {
        RERROR("time", "missing or invalid RADICAL_UNSCALED_TRACE row for Update %d", state.frame_count);
        std::_Exit(2);
    }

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

void use_float_timestep(bool enabled) {
    g_float_timestep = enabled;
    g_fixed_delta_seen = -1;
}

void set_fixed_delta_time(double seconds) {
    g_fixed_delta_ticks = std::max<int64_t>(1, to_ticks(seconds));
    state.fixed_delta_time = g_float_timestep ? float(seconds) : float(from_ticks(g_fixed_delta_ticks));
    g_fixed_delta_seen = state.fixed_delta_time;
}

int64_t fixed_delta_ticks() {
    // A direct write to state.fixed_delta_time (settings, tests) is taken as Time.fixedDeltaTime's setter would.
    if (state.fixed_delta_time != g_fixed_delta_seen) set_fixed_delta_time(state.fixed_delta_time);
    return g_fixed_delta_ticks;
}

void advance_frame_time(int frame, float dt, int64_t ticks) {
    // Time.frameCount counts the frames started: the first frame's Update reads 1, as Unity's.
    state.frame_count = frame + 1;
    state.unscaled_delta_time = dt;
    g_frame_time_scale = state.time_scale;
    g_frame_fixed_elapsed = 0;
    // RationalTime truncates both the unscaled frame and the result of applying timeScale. Delta is capped
    // at maximumDeltaTime, which also bounds how far the FixedUpdate catch-up runs in one frame. unscaledDeltaTime
    // stays the frame's delta. Deterministic time is Unity's captureFramerate, which maximumDeltaTime doesn't cap
    // (tests/conformance time-50: a 0.02 s frame stays 0.02 under a 1/60 maximumDeltaTime).
    g_capture_frame = g_fixed && ticks >= 0;
    state.unscaled_time += dt;
    if (g_float_timestep) {
        // Unity 2020 rounds each product once, then accumulates it in double.
        // Even a sub-tick difference can flip a strict elapsed-time comparison.
        state.delta_time = dt * state.time_scale;
        if (!g_capture_frame) state.delta_time = std::min(state.delta_time, state.maximum_delta_time);
        state.time += double(state.delta_time);
    } else {
        const int64_t unscaled = ticks >= 0 ? ticks : to_ticks(dt);
        int64_t scaled = int64_t(double(unscaled) * double(state.time_scale));
        if (!g_capture_frame) scaled = std::min(scaled, to_ticks(state.maximum_delta_time));
        state.delta_time = float(from_ticks(scaled));
        state.time = from_ticks(ticks_of(state.time) + scaled);
    }
    if (g_first_frame_delta) {
        // Unity's start-up delta: what deltaTime reads on the first real-time frame, though time hasn't moved.
        g_first_frame_delta = false;
        state.unscaled_delta_time = kStartupDeltaTime;
        state.delta_time = kStartupDeltaTime * state.time_scale;
    }
    if (frame == 0) {
        state.smooth_delta_time = state.delta_time;
    } else {
        constexpr float kSmoothWeight = 0.2f;
        state.smooth_delta_time += (state.delta_time - state.smooth_delta_time) * kSmoothWeight;
    }
}

double frame_work_seconds() { return now() - g_frame_start - g_frame_excluded; }

void exclude_from_frame_work(double seconds) {
    if (seconds > 0) g_frame_excluded += seconds;
}

bool step_fixed_time() {
    if (!(state.fixed_delta_time > 0)) return false;
    const int64_t step = fixed_delta_ticks();
    // Unity delivers the time-zero step even when Awake paused the clock.
    // Later paused frames skip FixedUpdate, including after a fixedDeltaTime reduction.
    const bool initial = state.fixed_steps == 0;
    if (!initial && !(g_frame_time_scale > 0.0f)) return false;
    // Bound fixed-step work per frame consistently with maximumDeltaTime across step changes.
    // On a constant fixedDeltaTime = f schedule, the prior leftover r < f - 1e-9 and this frame's
    // delta <= M, so before the final due step n, (n - 1) * f = g_frame_fixed_elapsed < M; allowing
    // a step while g_frame_fixed_elapsed <= M + 1e-9 preserves constant-step schedules identically
    // (including fixedDeltaTime > maximumDeltaTime, since step 1 starts at 0) while capping a
    // shrunk-step catch-up burst to maximumDeltaTime + one step per frame.
    // Deterministic time doesn't cap the frame's delta, so neither does it cap the catch-up.
    if (!g_capture_frame && g_frame_fixed_elapsed > to_ticks(state.maximum_delta_time)) return false;
    // The first fixed step runs at time 0. Every subsequent step evaluates
    // state.fixed_time + current state.fixed_delta_time so changing Time.fixedDeltaTime (e.g.
    // scaling it with Time.timeScale during a hit-stop) takes effect immediately rather than
    // waiting on a step time pre-committed with the old fixedDeltaTime.
    // In ticks, so a step lands on a frame exactly as in Unity (a 50 fps frame is 2822399 ticks, a 0.016 step
    // 2257920: five steps outlast four frames by 4 ticks, and the fifth waits for the next frame).
    const int64_t advance = initial ? 0 : step;
    if (g_float_timestep) {
        const double next = initial ? 0 : state.fixed_time + double(state.fixed_delta_time);
        if (next > state.time) return false;
        state.fixed_time = next;
    } else {
        const int64_t next = initial ? 0 : ticks_of(state.fixed_time) + advance;
        if (next > ticks_of(state.time)) return false;
        state.fixed_time = from_ticks(next);
    }
    // Publish this step's delta before FixedUpdate dispatch.
    state.fixed_step_delta_time = state.fixed_delta_time;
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
    g_frame_excluded = 0;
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

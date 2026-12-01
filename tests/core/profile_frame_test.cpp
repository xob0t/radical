// Unit test of the per-frame boundaries (core/profile.h): a frame's work, its timed scopes and its
// counters' shares all leave out what runs inside a profile::Excluded scope (the screenshots), and
// all start at frame_begin, so time outside the timed scopes can't come out negative. The clock is
// this file's: platform::now is defined here and moved by hand.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/profile.h"

namespace radical::platform {
namespace {
double g_now = 100.0;
}
double now() { return g_now; }
double process_age_ms() { return g_now * 1000.0; }
}  // namespace radical::platform

namespace {

int g_failed = 0, g_passed = 0;

void expect(bool ok, const std::string& what) {
    if (ok) {
        g_passed++;
    } else {
        g_failed++;
        std::printf("FAILED: %s\n", what.c_str());
    }
}

void advance_ms(double ms) { radical::platform::g_now += ms / 1000.0; }

bool near(double a, double b) { return std::fabs(a - b) < 1e-6; }

}  // namespace

int main() {
#ifdef _WIN32
    _putenv_s("RADICAL_PROFILE", "1");
#else
    setenv("RADICAL_PROFILE", "1", 1);
#endif
    namespace profile = radical::profile;
    profile::set_main_thread();
    profile::Counter* render = profile::counter("render");
    profile::Counter* draw = profile::counter("draw");
    profile::Counter* readback = profile::counter("readback");
    profile::Counter* between = profile::counter("between frames");

    // A scope between frames counts in neither.
    {
        profile::Scope timed(between);
        advance_ms(7);
    }

    // A frame of 50 ms: 10 of the game's in scopes, 40 of screenshots (30 untimed, 10 in a scope of their own).
    profile::frame_begin();
    const double start = radical::platform::now();
    {
        profile::Scope r(render);
        advance_ms(5);
        {
            profile::Scope d(draw);
            advance_ms(2);
        }
        {
            profile::Excluded shots;
            expect(profile::excluding(), "an Excluded scope is open");
            advance_ms(30);
            profile::Scope rb(readback);
            advance_ms(10);
        }
        expect(!profile::excluding(), "the Excluded scope is closed");
        advance_ms(3);
    }
    const double work_ms = ((radical::platform::now() - start) - profile::frame_excluded_seconds()) * 1000.0;
    expect(near(profile::frame_excluded_seconds() * 1000.0, 40.0),
           "the frame's excluded time is the screenshots' (" + std::to_string(profile::frame_excluded_seconds() * 1000.0) +
               " ms)");
    expect(near(work_ms, 10.0), "the frame's work leaves the screenshots out (" + std::to_string(work_ms) + " ms)");
    const double covered = profile::frame_end(1, work_ms);
    expect(near(covered, 10.0), "its timed scopes leave them out too (" + std::to_string(covered) + " ms)");
    expect(work_ms - covered > -1e-6, "time outside the timed scopes isn't negative");
    expect(near(double(render->frame_total_ns) * 1e-6, 10.0) && near(double(render->frame_self_ns) * 1e-6, 8.0),
           "a scope around the screenshots: total and self less them (" + std::to_string(render->frame_total_ns) + ", " +
               std::to_string(render->frame_self_ns) + " ns)");
    expect(near(double(draw->frame_self_ns) * 1e-6, 2.0), "a scope beside them keeps its time");
    expect(readback->frame_total_ns == 0, "a scope inside them counts nothing in the frame");
    expect(between->frame_total_ns == 0 || between->frame_serial != render->frame_serial,
           "a scope between frames isn't in the frame");

    // The next frame starts clean.
    profile::frame_begin();
    expect(profile::frame_excluded_seconds() == 0, "frame_begin starts the excluded time again");
    advance_ms(1);
    expect(near(profile::frame_end(2, 1.0), 0.0), "a frame with no scopes covers nothing");

    std::printf("profile_frame: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

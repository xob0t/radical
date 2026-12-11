// Who drives the mixer (audio.h's RADICAL_AUDIO_CLOCK defaults): every output kind and clock setting, in and out of a
// deterministic run, through audio::frame_driven_clock; then, end to end, a null mixer started in a RADICAL_FIXED_DT
// run follows the frames, and RADICAL_AUDIO_CLOCK=realtime still puts it on the wall clock.
//   radical_audio_clock_default_test               the table
//   radical_audio_clock_default_test fixed-null    RADICAL_FIXED_DT=50, RADICAL_AUDIO=null, no clock: frame-driven
//   radical_audio_clock_default_test fixed-realtime  the same with RADICAL_AUDIO_CLOCK=realtime: real-time
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio/audio.h"
#include "audio/mixer.h"
#include "player/timing.h"
#include "test_env.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) g_failures++;
}

void table() {
    struct Row {
        const char* kind;
        const char* clock;
        bool deterministic;
        bool frame_driven;
    };
    const Row rows[] = {
        // null: the wall clock in an interactive run, the frames in a deterministic one; an explicit clock wins.
        {"null", "", false, false},
        {"null", "", true, true},
        {"null", "realtime", true, false},
        {"null", "frames", false, true},
        {"null", "frames", true, true},
        {"null", "realtime", false, false},
        // wav: the frames unless told otherwise, deterministic or not.
        {"wav", "", false, true},
        {"wav", "", true, true},
        {"wav", "realtime", false, false},
        {"wav", "realtime", true, false},
        {"wav", "frames", true, true},
        // A device keeps its own clock whatever is asked.
        {"device", "", false, false},
        {"device", "", true, false},
        {"device", "frames", true, false},
        {"device-silent", "", true, false},
        {"device-silent", "frames", false, false},
    };
    for (const Row& r : rows) {
        const bool got = audio::frame_driven_clock(r.kind, r.clock, r.deterministic);
        char what[160];
        std::snprintf(what, sizeof what, "%s, RADICAL_AUDIO_CLOCK=%s, %s: %s", r.kind, *r.clock ? r.clock : "(unset)",
                      r.deterministic ? "deterministic" : "real time", r.frame_driven ? "frames" : "wall clock");
        expect(got == r.frame_driven, what);
    }
}

void started(const char* clock, bool want_frames) {
    test::set_env("RADICAL_FIXED_DT", "50");
    test::set_env("RADICAL_AUDIO", "null");
    test::set_env("RADICAL_AUDIO_CLOCK", clock);
    expect(player::timing::deterministic(), "RADICAL_FIXED_DT=50 is deterministic before the player's init");
    audio::Mixer* m = audio::mixer();
    expect(m != nullptr, "the null mixer starts");
    if (m)
        expect(m->config().frame_driven == want_frames,
               std::string("deterministic null, RADICAL_AUDIO_CLOCK=") + (*clock ? clock : "(unset)") + ": " +
                   (want_frames ? "frame-driven" : "real-time"));
    audio::shutdown();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "fixed-null") == 0)
        started("", true);
    else if (argc > 1 && std::strcmp(argv[1], "fixed-realtime") == 0)
        started("realtime", false);
    else
        table();
    std::printf("audio_clock_default_test: %s\n", g_failures ? "FAILED" : "all passed");
    std::fflush(stdout);
    std::_Exit(g_failures ? 1 : 0);
}

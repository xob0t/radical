// Host unit tests for PS Vita auto-suspend prevention policy (hosts/vita/power_tick_logic.h).
#include "power_tick_logic.h"
#include "test_assert.h"
#include "test_runner.h"

#include <cstdint>
#include <limits>

namespace {

using namespace radical::vita::power_tick;
using radical::test::expect_eq;

void test_env_parsing() {
    // Unset and empty: default enabled, valid, not explicit.
    for (const char* v : {static_cast<const char*>(nullptr), ""}) {
        const ParseResult r = parse_env(v);
        expect_eq(r.enabled, true, "unset/empty enabled");
        expect_eq(r.valid, true, "unset/empty valid");
        expect_eq(r.explicit_value, false, "unset/empty explicit_value");
    }

    // Explicit disable values (case-insensitive).
    for (const char* v : {"0", "false", "FALSE", "False", "off", "OFF", "Off"}) {
        const ParseResult r = parse_env(v);
        expect_eq(r.enabled, false, v);
        expect_eq(r.valid, true, v);
        expect_eq(r.explicit_value, true, v);
    }

    // Explicit enable values (case-insensitive).
    for (const char* v : {"1", "true", "TRUE", "True", "on", "ON", "On"}) {
        const ParseResult r = parse_env(v);
        expect_eq(r.enabled, true, v);
        expect_eq(r.valid, true, v);
        expect_eq(r.explicit_value, true, v);
    }

    // Invalid values warn (valid == false) and fall back to default enabled (true).
    for (const char* v : {"2", "-1", "yes", "no", "00", " 0", "0 ", "offf", "truee", "garbage"}) {
        const ParseResult r = parse_env(v);
        expect_eq(r.enabled, true, v);
        expect_eq(r.valid, false, v);
        expect_eq(r.explicit_value, true, v);
    }
}

void test_first_tick_and_disable() {
    expect_eq(kDefaultIntervalUs, uint64_t(10'000'000ULL), "default interval is 10 s");

    // First tick (last_tick_us == 0) fires immediately when enabled and active.
    expect_eq(should_tick(true, false, 0, 0), true, "first tick at now=0");
    expect_eq(should_tick(true, false, 500'000, 0), true, "first tick at 500 ms");
    expect_eq(should_tick(true, false, 12'345'678, 0), true, "first tick at 12.3 s");

    // Disabled never ticks, even on first tick, wrap, or long elapsed time.
    expect_eq(should_tick(false, false, 0, 0), false, "disabled first tick");
    expect_eq(should_tick(false, false, 50'000'000, 1'000'000), false, "disabled elapsed");
    expect_eq(should_tick(false, false, 1'000, 50'000'000), false, "disabled wrap");
    expect_eq(should_tick(false, true, 50'000'000, 0), false, "disabled and suspended");
}

void test_interval_gating() {
    const uint64_t t0 = 500'000;
    expect_eq(should_tick(true, false, t0, t0), false, "same timestamp");
    expect_eq(should_tick(true, false, t0 + 500'000, t0), false, "0.5 s elapsed");
    expect_eq(should_tick(true, false, t0 + 9'999'999, t0), false, "interval - 1 us");
    expect_eq(should_tick(true, false, t0 + 10'000'000, t0), true, "exact default interval");
    expect_eq(should_tick(true, false, t0 + 10'000'001, t0), true, "interval + 1 us");

    // Custom interval.
    expect_eq(should_tick(true, false, t0 + 4'999'999, t0, 5'000'000), false, "custom interval - 1 us");
    expect_eq(should_tick(true, false, t0 + 5'000'000, t0, 5'000'000), true, "custom interval exact");
    expect_eq(should_tick(true, false, t0, t0, 0), true, "zero interval always ticks when active");
}

void test_suspend_suppression_and_resume() {
    // Suspended suppresses first tick and elapsed ticks.
    expect_eq(should_tick(true, true, 500'000, 0), false, "suspended suppresses first tick");
    expect_eq(should_tick(true, true, 30'000'000, 1'000'000), false, "suspended suppresses elapsed tick");
    expect_eq(should_tick(true, true, 100, 30'000'000), false, "suspended suppresses wrap tick");

    // Simulate a full run -> suspend -> resume lifecycle.
    uint64_t last_tick = 0;
    bool suspended = false;

    // 0.5 s: initial tick fires.
    expect_eq(should_tick(true, suspended, 500'000, last_tick), true, "lifecycle: initial tick");
    last_tick = 500'000;

    // 5.5 s: interval not yet reached.
    expect_eq(should_tick(true, suspended, 5'500'000, last_tick), false, "lifecycle: before 10 s");

    // 10.5 s: second tick fires.
    expect_eq(should_tick(true, suspended, 10'500'000, last_tick), true, "lifecycle: 10 s tick");
    last_tick = 10'500'000;

    // 12 s: system suspends -> no ticks even after 60 s.
    suspended = true;
    expect_eq(should_tick(true, suspended, 72'000'000, last_tick), false, "lifecycle: suppressed while suspended");

    // 72.5 s: system resumes -> ticks immediately because elapsed >= 10 s.
    suspended = false;
    expect_eq(should_tick(true, suspended, 72'500'000, last_tick), true, "lifecycle: re-enabled on resume");
    last_tick = 72'500'000;

    // 73 s: normal cadence resumes after post-resume tick.
    expect_eq(should_tick(true, suspended, 73'000'000, last_tick), false, "lifecycle: gated after resume tick");
    expect_eq(should_tick(true, suspended, 82'500'000, last_tick), true, "lifecycle: next 10 s tick after resume");

    // Short suspend (< 10 s) followed by resume waits for the remainder of the interval.
    last_tick = 82'500'000;
    suspended = true;
    expect_eq(should_tick(true, suspended, 85'000'000, last_tick), false, "lifecycle: short suspend suppressed");
    suspended = false;
    expect_eq(should_tick(true, suspended, 86'000'000, last_tick), false, "lifecycle: short resume still within interval");
    expect_eq(should_tick(true, suspended, 92'500'000, last_tick), true, "lifecycle: fires at interval after short resume");
}

void test_clock_wrap_and_high_timestamps() {
    // Clock reset / monotonic wrap: now_us < last_tick_us triggers a tick safely.
    expect_eq(should_tick(true, false, 1'000, 100'000'000), true, "clock reset triggers tick");
    expect_eq(should_tick(true, false, 0, 100'000'000), true, "clock wrap to 0 triggers tick");

    // High uint64_t values near UINT64_MAX must not overflow last_tick_us + interval_us.
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    expect_eq(should_tick(true, false, kMax, kMax - 9'999'999), false, "near UINT64_MAX within interval");
    expect_eq(should_tick(true, false, kMax, kMax - 10'000'000), true, "near UINT64_MAX at exact interval");
    expect_eq(should_tick(true, false, 1'000'000, kMax - 2'000'000), true, "wrapped past UINT64_MAX");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_env_parsing();
    test_first_tick_and_disable();
    test_interval_gating();
    test_suspend_suppression_and_resume();
    test_clock_wrap_and_high_timestamps();
    return radical::test::summary("vita_power_tick");
}

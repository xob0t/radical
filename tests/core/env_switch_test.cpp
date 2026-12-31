// Tests of core/env_switch.h: how a boolean RADICAL_* switch reads its value (docs/engine-switches.md).
// Built on PC (radical_env_switch_test); run with `ctest --test-dir build` or directly. Exit 0 when every check passes.
#include "core/env_switch.h"
#include "test_assert.h"
#include "test_env.h"
#include "test_runner.h"

using radical::env_switch;
using radical::env_switch_value;
using radical::test::expect_eq;

RADICAL_TEST_MAIN() {
    // Unset or empty: the default.
    expect_eq(env_switch_value(nullptr, true), true, "unset, default on");
    expect_eq(env_switch_value(nullptr, false), false, "unset, default off");
    expect_eq(env_switch_value("", true), true, "empty, default on");
    expect_eq(env_switch_value("", false), false, "empty, default off");

    // Off, in any case, whatever the default.
    for (const char* v : {"0", "off", "OFF", "Off", "false", "FALSE", "False", "no", "NO", "No"}) {
        expect_eq(env_switch_value(v, true), false, v);
        expect_eq(env_switch_value(v, false), false, v);
    }

    // Anything else: on, whatever the default.
    for (const char* v : {"1", "2", "on", "true", "yes", "00", "01", "0.0", " 0", "0 ", "offf", "of", "fals", "n", "x"}) {
        expect_eq(env_switch_value(v, true), true, v);
        expect_eq(env_switch_value(v, false), true, v);
    }

    // From the environment.
    const char* name = "RADICAL_ENV_SWITCH_TEST";
    radical::test::set_env(name, nullptr);
    expect_eq(env_switch(name, true), true, "env unset, default on");
    expect_eq(env_switch(name, false), false, "env unset, default off");
    radical::test::set_env(name, "0");
    expect_eq(env_switch(name, true), false, "env 0");
    radical::test::set_env(name, "Off");
    expect_eq(env_switch(name, true), false, "env Off");
    radical::test::set_env(name, "1");
    expect_eq(env_switch(name, false), true, "env 1");
    radical::test::set_env(name, nullptr);

    return radical::test::summary("env_switch");
}

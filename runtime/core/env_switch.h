// Boolean RADICAL_* switches read from the environment (docs/engine-switches.md).
//
// One rule for every switch that uses it:
//   - unset, or set to an empty value: the switch's default;
//   - "0", "off", "false" or "no", in any case: off;
//   - anything else ("1", "on", "yes", ...): on.
//
// Callers decide when to read (once into a static, or at each call); this only parses.
#pragma once

#include <cstdlib>

namespace radical {

// `value` as a switch's value (null: unset).
inline bool env_switch_value(const char* value, bool default_on) {
    if (!value || !*value) return default_on;
    auto is = [value](const char* word) {
        const char* v = value;
        for (; *word; ++v, ++word) {
            char c = *v;
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            if (c != *word) return false;
        }
        return *v == '\0';
    };
    return !(is("0") || is("off") || is("false") || is("no"));
}

// The environment variable `name` as a switch.
inline bool env_switch(const char* name, bool default_on) { return env_switch_value(std::getenv(name), default_on); }

}  // namespace radical

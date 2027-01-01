// Pure policy logic for PS Vita OS auto-suspend prevention (sceKernelPowerTick).
// Kept free of Vita SDK headers so it can be unit-tested on desktop hosts.
#pragma once

#include <cstdint>

namespace radical::vita::power_tick {

// Default period between sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND) calls.
// Vita's minimum OS auto-suspend timeout is 1 minute, so a 10 s cadence keeps ample margin
// while waking once every 20 iterations of watch_resume()'s 500 ms loop.
inline constexpr uint64_t kDefaultIntervalUs = 10'000'000ULL;

struct ParseResult {
    bool enabled = true;
    bool valid = true;
    bool explicit_value = false;
};

namespace detail {

constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr bool ascii_iequals(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (ascii_lower(*a) != ascii_lower(*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

}  // namespace detail

// Parses RADICAL_VITA_PREVENT_AUTO_SUSPEND:
// - nullptr / ""                -> enabled=true,  valid=true,  explicit_value=false (default)
// - "1" / "true" / "on"         -> enabled=true,  valid=true,  explicit_value=true  (case-insensitive)
// - "0" / "false" / "off"       -> enabled=false, valid=true,  explicit_value=true  (case-insensitive)
// - any other non-empty string  -> enabled=true,  valid=false, explicit_value=true  (caller warns & uses default)
constexpr ParseResult parse_env(const char* value) noexcept {
    if (!value || *value == '\0') return ParseResult{true, true, false};
    if (detail::ascii_iequals(value, "0") || detail::ascii_iequals(value, "false") ||
        detail::ascii_iequals(value, "off")) {
        return ParseResult{false, true, true};
    }
    if (detail::ascii_iequals(value, "1") || detail::ascii_iequals(value, "true") ||
        detail::ascii_iequals(value, "on")) {
        return ParseResult{true, true, true};
    }
    return ParseResult{true, false, true};
}

// Returns true when watch_resume() should issue sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DISABLE_AUTO_SUSPEND).
// - Disabled or suspended: never tick.
// - First tick (last_tick_us == 0) or monotonic clock wrap/reset (now_us < last_tick_us): tick immediately.
// - Otherwise: tick once (now_us - last_tick_us) >= interval_us (overflow-safe subtraction).
constexpr bool should_tick(bool enabled,
                           bool suspended,
                           uint64_t now_us,
                           uint64_t last_tick_us,
                           uint64_t interval_us = kDefaultIntervalUs) noexcept {
    if (!enabled || suspended) return false;
    if (last_tick_us == 0 || now_us < last_tick_us) return true;
    return (now_us - last_tick_us) >= interval_us;
}

}  // namespace radical::vita::power_tick

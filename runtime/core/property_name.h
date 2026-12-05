// UnityEngine.PropertyName ids.
//
// A serialized PropertyName is a string, and in a player build that string is the decimal id itself (an
// ExposedReference's exposedName and a PlayableDirector's exposed-reference table both read "-1188503878"):
// serialized_property_name_id reads it as that id. A name a script gives new PropertyName("...") at run time is a
// name, never decoded: property_name_hash hashes it, so "1" and "01" stay two names. (A run-time name meets a
// serialized id only if Unity's own name hash happened to produce it; player data keeps no names to hash.)
#pragma once

#include <cstdint>
#include <string_view>

namespace radical {

// A name: a stable 32-bit hash (FNV-1a), never 0 for a non-empty name; the empty name is 0.
inline int32_t property_name_hash(std::string_view s) {
    if (s.empty()) return 0;
    uint32_t h = 2166136261u;
    for (char c : s) h = (h ^ uint8_t(c)) * 16777619u;
    return int32_t(h == 0 ? 1u : h);
}

// A serialized PropertyName: its decimal id when it is one (an optional '-' and digits, within int32), else its name.
inline int32_t serialized_property_name_id(std::string_view s) {
    if (s.empty()) return 0;
    size_t i = s[0] == '-' ? 1 : 0;
    bool numeric = i < s.size() && s.size() - i <= 10;
    int64_t v = 0;
    for (size_t j = i; numeric && j < s.size(); j++) {
        if (s[j] < '0' || s[j] > '9') numeric = false;
        else v = v * 10 + (s[j] - '0');
    }
    if (numeric) {
        if (i) v = -v;
        if (v >= INT32_MIN && v <= INT32_MAX) return int32_t(v);
    }
    return property_name_hash(s);
}

}  // namespace radical

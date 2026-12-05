// UnityEngine.PropertyName ids. Unity serializes a PropertyName as a string; in a player build that string is the
// decimal id itself (an ExposedReference's exposedName and a PlayableDirector's exposed-reference table both read
// "-1188503878"), so a numeric string is its own id. Any other string (one a script passes to new
// PropertyName("...")) gets a stable 32-bit hash; the same function serves both, so names match ids.
#pragma once

#include <cstdint>
#include <string_view>

namespace radical {

inline int32_t property_name_id(std::string_view s) {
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
    uint32_t h = 2166136261u;  // FNV-1a
    for (char c : s) h = (h ^ uint8_t(c)) * 16777619u;
    return int32_t(h == 0 ? 1u : h);
}

}  // namespace radical

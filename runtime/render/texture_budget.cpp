#include "render/texture_budget.h"

#include <algorithm>

namespace radical::render::texture_budget {

uint64_t max_mib(int size_t_bits) {
    const uint64_t size_max = size_t_bits >= 64 ? UINT64_MAX : (uint64_t(1) << size_t_bits) - 1;
    // Below size_max, which means "no budget": (size_max >> 20) MiB is at most size_max - 1 MiB + 1.
    return std::min<uint64_t>(uint64_t(1) << 20, size_max >> 20);
}

bool parse_mib(const std::string& text, uint64_t max, uint64_t& mib, std::string& why) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
        why = "'" + text + "' is not a whole number of MiB";
        return false;
    }
    uint64_t v = 0;
    for (char c : text) {
        v = v * 10 + uint64_t(c - '0');
        if (v > max) {
            why = "'" + text + "' MiB is more than the " + std::to_string(max) + " MiB a size can be here";
            return false;
        }
    }
    mib = v;
    return true;
}

Automatic automatic(uint64_t free_bytes, uint64_t reserve_mib, bool reserve_given) {
    Automatic a;
    const uint64_t reserve = reserve_mib << 20;  // reserve_mib <= max_mib(): no overflow in 64 bits
    a.bytes = free_bytes > reserve ? free_bytes - reserve : 0;
    if (reserve_given) {
        a.zero = a.bytes == 0;
    } else if (a.bytes < kFloor) {
        a.bytes = kFloor;
        a.floored = true;
    }
    return a;
}

}  // namespace radical::render::texture_budget

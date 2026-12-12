// The texture pack's budget settings as hosts take them (docs/texture-pack.md, "Running with one";
// docs/vita-game.md, "The texture pack"): sizes in whole MiB, range-checked before they become
// bytes, and the Vita host's automatic budget. Pure arithmetic, no engine state, so the unit test
// (tests/core/texture_budget_test.cpp) checks it on PC for a 32-bit size_t too.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace radical::render::texture_budget {

// The most MiB a size may name when size_t has `size_t_bits` bits: what fits in size_t below its
// largest value (render::texture_pack::kNoBudget), and no more than 1 TiB. 4095 on 32 bits.
uint64_t max_mib(int size_t_bits = int(sizeof(size_t) * 8));

// A whole number of MiB: decimal digits only, at most max. False, with the reason, otherwise
// (empty, a sign, a fraction, a suffix, or too big). The value is checked before it becomes bytes,
// so "4096" on 32 bits is refused rather than wrapping to 0.
bool parse_mib(const std::string& text, uint64_t max, uint64_t& mib, std::string& why);

// The automatic budget: the device memory textures can still get (free_bytes), less the reserve
// for what the game makes later (its render targets and other textures).
//   - With the default reserve (reserve_given false), the budget is at least kFloor, so a pack
//     still draws from pages on a device that is tighter than expected. The floor only takes what
//     the reserve would have kept back; the reclaim hook gives pages back when the game needs them.
//   - A reserve the user asked for is kept whole: the budget is what is left, down to 0. A budget
//     of 0 is a cache of no capacity: a page is loaded for the draws that need it and goes as soon
//     as nothing pending needs it, and when there is no device memory for it its draws use the
//     one-frame fallback.
constexpr uint64_t kFloor = uint64_t(4) << 20;
constexpr uint64_t kDefaultReserveMiB = 16;
struct Automatic {
    uint64_t bytes = 0;   // the budget
    bool floored = false; // raised to kFloor (default reserve only)
    bool zero = false;    // a reserve the user asked for left nothing: a cache of no capacity
};
Automatic automatic(uint64_t free_bytes, uint64_t reserve_mib, bool reserve_given);

// With the automatic budget, pages that find no CDRAM may go to main memory (LPDDR) instead, up to kDefaultSlowMiB
// (texture_slow): as Unity's Vita player keeps the texture pages that don't fit in video memory in main memory, rather
// than a page that is tried in CDRAM and decoded from its source at every frame. Main memory is also the CPU heaps'
// (the GC heap and GXM's LPDDR blocks grow into the kernel's free user memory), so a page goes there only while
// kSlowKeepUserFree of it stays free after it (slow_allows).
constexpr uint64_t kDefaultSlowMiB = 64;
constexpr uint64_t kSlowKeepUserFree = uint64_t(48) << 20;
inline bool slow_allows(uint64_t kernel_user_free, uint64_t bytes, uint64_t keep = kSlowKeepUserFree) {
    return kernel_user_free >= keep && kernel_user_free - keep >= bytes;
}

}  // namespace radical::render::texture_budget

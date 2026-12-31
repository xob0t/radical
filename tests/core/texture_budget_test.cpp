// Unit tests of the texture budget settings (render/texture_budget.h): MiB sizes range-checked
// before they become bytes, for a 32-bit size_t as on the Vita (review finding: "texture_budget
// 4096" became 0, which meant no budget, and "texture_reserve 4096" became 0), and the automatic
// budget, whose 4 MiB floor applies only to the default reserve.
#include <cstdint>
#include <cstdio>
#include <string>

#include "render/texture_budget.h"
#include "test_runner.h"

using namespace radical::render::texture_budget;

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

constexpr uint64_t MiB = uint64_t(1) << 20;

}  // namespace

RADICAL_TEST_MAIN() {
    // The largest size on each target.
    expect(max_mib(32) == 4095, "32 bits: at most 4095 MiB (4096 MiB is 2^32 bytes, 0 in a 32-bit size_t)");
    expect(max_mib(64) == (uint64_t(1) << 20), "64 bits: at most 1 TiB");
    expect((max_mib(32) << 20) < 0xFFFFFFFFull, "32 bits: the largest size is below SIZE_MAX (no budget)");

    const uint64_t max32 = max_mib(32);
    uint64_t v = 99;
    std::string why;
    expect(parse_mib("16", max32, v, why) && v == 16, "16 parses");
    expect(parse_mib("0", max32, v, why) && v == 0, "0 parses (a cache of no capacity, not no budget)");
    expect(parse_mib("4095", max32, v, why) && v == 4095, "4095 parses on 32 bits");
    v = 99;
    expect(!parse_mib("4096", max32, v, why) && v == 99 && why.find("4095") != std::string::npos,
           "4096 is refused on 32 bits, and the reason names the limit: " + why);
    expect(!parse_mib("99999999999999999999999", max32, v, why), "a number past 64 bits is refused, not wrapped");
    expect(!parse_mib("8192", max32, v, why), "8192 is refused on 32 bits");
    expect(parse_mib("8192", max_mib(64), v, why) && v == 8192, "8192 parses on 64 bits");
    for (const char* bad : {"", "-1", "+4", "1.5", "4M", " 4", "4 ", "0x10", "auto"})
        expect(!parse_mib(bad, max32, v, why), std::string("'") + bad + "' is refused");

    // The automatic budget.
    Automatic a = automatic(100 * MiB, 16, false);
    expect(a.bytes == 84 * MiB && !a.floored && !a.zero, "default reserve: 100 MiB free less 16");
    a = automatic(18 * MiB, 16, false);
    expect(a.bytes == kFloor && a.floored && !a.zero, "default reserve: 2 MiB left is raised to the 4 MiB floor");
    a = automatic(0, 16, false);
    expect(a.bytes == kFloor && a.floored, "default reserve: nothing free still gets the floor");
    a = automatic(100 * MiB, 32, true);
    expect(a.bytes == 68 * MiB && !a.floored && !a.zero, "a reserve the user asked for: 100 MiB free less 32");
    a = automatic(18 * MiB, 16, true);
    expect(a.bytes == 2 * MiB && !a.floored && !a.zero, "a reserve the user asked for is kept whole: 2 MiB, no floor");
    a = automatic(100 * MiB, 4095, true);
    expect(a.bytes == 0 && a.zero && !a.floored, "texture_reserve 4095: a cache of no capacity, not unlimited");
    a = automatic(100 * MiB, 0, true);
    expect(a.bytes == 100 * MiB && !a.zero, "texture_reserve 0: everything free");

    // Pages in main memory when CDRAM is full: only while kSlowKeepUserFree stays free after the page.
    expect(slow_allows(108 * MiB, 32 * MiB), "slow: 108 MiB free takes a 32 MiB page (76 left)");
    expect(slow_allows(80 * MiB, 32 * MiB), "slow: 80 MiB free takes a 32 MiB page (48 left, the keep)");
    expect(!slow_allows(79 * MiB, 32 * MiB), "slow: 79 MiB free refuses a 32 MiB page (47 left)");
    expect(!slow_allows(40 * MiB, 1), "slow: less than the keep free refuses anything");
    expect(!slow_allows(0, 0) && slow_allows(kSlowKeepUserFree, 0), "slow: the keep itself, no wrap below it");

    std::printf("texture budget: %d passed, %d failed\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

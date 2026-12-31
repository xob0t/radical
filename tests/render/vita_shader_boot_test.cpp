// The first-launch UI must render before game assets or compiled shaders are available.
#include "gfx/gxm/compiler_worker.h"
#include "render/image.h"
#include "shader_screen.h"
#include "test_assert.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>
#include "test_runner.h"

namespace {
using radical::gfx::gxm::CompilerScratch;
using radical::test::expect;
using radical::vita::ShaderScreen;

void test_worker_count() {
    using radical::gfx::gxm::shader_worker_count;
    expect(shader_worker_count(nullptr, 20) == 3, "default worker count");
    for (const char* invalid : {"", "0", "-1", "4", "11", "3x"})
        expect(shader_worker_count(invalid, 20) == 3, "invalid override uses default");
    for (const char* valid : {"1", "2", "3"})
        expect(shader_worker_count(valid, 20) == unsigned(valid[0] - '0'), "requested worker count");
    expect(shader_worker_count("3", 2) == 2 && shader_worker_count(nullptr, 1) == 1 &&
           shader_worker_count("1", 0) == 0, "no more workers than jobs");
}

void test_scratch() {
    // Both sides of each bin boundary, including allocations which bypass the cache.
    void* late = nullptr;
    {
        CompilerScratch cache;
        for (unsigned size = 16; size <= 131072; size *= 2) {
            for (unsigned n : {size - 1, size, size + 1}) {
                void* p = CompilerScratch::allocate(n);
                TEST_CHECK(p && uintptr_t(p) % alignof(std::max_align_t) == 0, "aligned allocation of %u", n);
                if (!p) return;
                std::memset(p, 1, n);
                CompilerScratch::release(p);
                if (n <= 131072) {
                    void* again = CompilerScratch::allocate(n);
                    TEST_CHECK(p == again, "reused block for %u", n);
                    CompilerScratch::release(again);
                }
            }
        }
        late = CompilerScratch::allocate(127);
        std::memset(late, 42, 127);
    }
    expect(static_cast<uint8_t*>(late)[126] == 42, "live allocation survives worker cache teardown");
    std::thread other([late] {
        CompilerScratch cache;
        CompilerScratch::release(late);
    });
    other.join();
    CompilerScratch::release(nullptr);
}

void test_screen() {
    std::ifstream file(RADICAL_BOOT_MASK, std::ios::binary);
    std::vector<uint8_t> blob(std::istreambuf_iterator<char>(file), {}), mask;
    int w = 0, h = 0;
    if (!radical::render::image::decode(blob.data(), blob.size(), mask, w, h) ||
        w != ShaderScreen::mask_width || h != ShaderScreen::mask_height) {
        expect(false, "valid boot artwork");
        return;
    }
    ShaderScreen screen(mask.data());
    constexpr uint32_t yellow = 0xff36daff;
    constexpr int width = ShaderScreen::width;
    // Sample a full cycle with the progress count held constant, as during a slow shader.
    constexpr int centers[] = {254, 345, 432, 496, 546, 634, 703, 254};
    for (int i = 0; i < 8; ++i) {
        const auto* pixels = screen.frame(1, 2, 1.12 + i * 0.30);
        int sum = 0, count = 0;
        for (int y = 159; y < 239; ++y)
            for (int x = 0; x < width; ++x)
                if (pixels[y * width + x] == yellow) {
                    sum += x;
                    ++count;
                }
        TEST_CHECK(count && std::abs(sum / count - centers[i]) < 8, "highlight at step %d", i);
    }
    int last = -1;
    for (unsigned i = 0; i <= 335; ++i) {
        const auto* row = screen.frame(i, 335, 0.5 * i) + 340 * width;
        const int filled = int(std::count(row, row + width, yellow));
        TEST_CHECK(filled >= last && (i || !filled), "progress at job %u", i);
        last = filled;
    }
    expect(last == 541, "full track on completion");
    ShaderScreen fresh(mask.data());
    expect(std::memcmp(fresh.frame(335, 335, 167.5), screen.frame(335, 335, 167.5),
                       width * ShaderScreen::height * sizeof(uint32_t)) == 0, "no traces of earlier digits or highlights");

    // Clamping / edge cases: total == 0, done > total, large counts without 32-bit overflow, and negative seconds.
    {
        ShaderScreen edge(mask.data());
        const auto* zero_row = edge.frame(0, 0, 1.0) + 340 * width;
        expect(std::count(zero_row, zero_row + width, yellow) == 0, "total==0, done==0 renders 0 filled pixels");
        const auto* over_zero_row = edge.frame(5, 0, 1.0) + 340 * width;
        expect(std::count(over_zero_row, over_zero_row + width, yellow) == 541,
               "total==0, done>0 clamps to full track");

        ShaderScreen clamped(mask.data()), exact(mask.data());
        const uint32_t* p_clamped = clamped.frame(500, 335, 10.0);
        const uint32_t* p_exact = exact.frame(335, 335, 10.0);
        expect(std::memcmp(p_clamped, p_exact, width * ShaderScreen::height * sizeof(uint32_t)) == 0,
               "done > total matches done == total pixel-for-pixel");

        const auto* big_row = edge.frame(20000000u, 40000000u, 10.0) + 340 * width;
        expect(std::count(big_row, big_row + width, yellow) == 270, "large done/total does not overflow 32-bit math");

        const auto* neg_row = edge.frame(1, 2, -3.5) + 340 * width;
        expect(std::count(neg_row, neg_row + width, yellow) == 270, "negative seconds clamped safely");
    }
}
}  // namespace

RADICAL_TEST_MAIN() {
    test_worker_count();
    test_scratch();
    test_screen();
    return radical::test::summary("vita shader boot");
}

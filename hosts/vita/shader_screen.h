// First-launch artwork is CPU-only so it never depends on another shader or the game's assets.
// The mask contains the dark Raster lockup (docs/brand), a Space Grotesk heading and IBM Plex Mono counters.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace radical::vita {

class ShaderScreen {
public:
    static constexpr int width = 960, height = 544, mask_width = 544, mask_height = 144;

    // One RGBA pixel per mask sample. Only the red channel of the grayscale atlas is needed.
    explicit ShaderScreen(const uint8_t* atlas) : atlas_(atlas), pixels_(width * height, ink) {
        stamp(0, 80, 250, 35, left - 1, 286, paper);
        stamp(180, 116, 78, 28, right - 78, 360, cloud);
    }

    const uint32_t* frame(unsigned done, unsigned total, double seconds) {
        total = std::max(total, 1u);
        done = std::min(done, total);
        seconds = std::max(0.0, seconds);
        // A single Signal highlight crosses the fixed wordmark, resting on the yellow R between passes.
        // The cuts are in unsheared coordinates. Each row leans one pixel per four, as in the SVG.
        constexpr int cuts[] = {0, 104, 193, 282, 314, 394, 482, 564};
        const double step = std::max(0.0, std::fmod(seconds, 3.2) - 1.1) / 0.30;
        const int active = int(step) % 7;
        const double fade = std::max(0.0, (step - int(step) - 0.5) * 2.0);
        for (int i = 0; i < 7; ++i) {
            const double amount = i == active ? 1 - fade : i == (active + 1) % 7 ? fade : 0;
            const uint32_t color = mix(paper, signal, unsigned(255 * amount + 0.5));
            for (int y = 0; y < 80; ++y) {
                const int x = std::max(0, cuts[i] - y / 4);
                const int end = std::min(mask_width, cuts[i + 1] - y / 4);
                stamp(x, y, end - x, 1, left + x, 159 + y, color);
            }
        }
        for (int y = 285; y < 320; ++y) std::fill_n(pixels_.data() + y * width + right - 64, 64, ink);
        for (int y = 360; y < 388; ++y) std::fill_n(pixels_.data() + y * width + left, mask_width - 78, ink);
        char value[32];
        const unsigned pct = unsigned((uint64_t(done) * 100) / total);
        std::snprintf(value, sizeof value, "%u%%", pct);
        number(value, right, 285, true);
        const int filled = int((uint64_t(mask_width - 3) * done) / total);
        for (int y = 0; y < 14; ++y) {
            auto* row = pixels_.data() + (333 + y) * width + left + 3 - y / 4;
            std::fill_n(row, filled, signal);
            std::fill_n(row + filled, mask_width - 3 - filled, track);
        }
        std::snprintf(value, sizeof value, "%u / %u", done, total);
        number(value, left, 360, false);
        const unsigned t = unsigned(seconds);
        std::snprintf(value, sizeof value, "%02u:%02u", t / 60, t % 60);
        number(value, right - 89, 360, false, true);
        return pixels_.data();
    }

private:
    static constexpr uint32_t ink = 0xff301610, paper = 0xffffffff, signal = 0xff36daff, cloud = 0xffe2c3b7;
    static constexpr uint32_t track = 0xff664034;
    static constexpr int left = (width - mask_width) / 2, right = left + mask_width;
    const uint8_t* atlas_;
    std::vector<uint32_t> pixels_;

    static uint32_t mix(uint32_t from, uint32_t to, unsigned a) {
        auto channel = [&](unsigned shift) {
            return ((((to >> shift) & 255) * a + ((from >> shift) & 255) * (255 - a)) / 255) << shift;
        };
        return 0xff000000 | channel(0) | channel(8) | channel(16);
    }

    void stamp(int sx, int sy, int w, int h, int x, int y, uint32_t color) {
        for (int row = 0; row < h; ++row) {
            const auto* src = atlas_ + 4 * ((sy + row) * mask_width + sx);
            auto* dst = pixels_.data() + (y + row) * width + x;
            for (int i = 0; i < w; ++i) {
                const unsigned a = src[4 * i];
                if (!a) continue;
                dst[i] = a == 255 ? color : mix(ink, color, a);
            }
        }
    }

    void number(const char* text, int x, int y, bool large, bool align_right = false) {
        const int w = large ? 16 : 12;
        if (large || align_right)
            for (const char* s = text; *s; ++s) x -= w;
        for (; *text; ++text, x += w) {
            if (*text == ' ') continue;
            const int ix = *text == ':' ? 11 : (*text == '%' || *text == '/') ? 10 : *text - '0';
            stamp((large ? 300 : 0) + ix * w, large ? 80 : 116, w, large ? 35 : 28,
                  x, y, large ? signal : cloud);
        }
    }
};

}  // namespace radical::vita

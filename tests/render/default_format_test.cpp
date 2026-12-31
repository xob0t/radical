// SystemInfo.GetGraphicsFormat(DefaultFormat) follows the project's colour space (PlayerSettings
// m_ActiveColorSpace: 0 Gamma, 1 Linear), as Unity's does: LDR is sRGB in linear and UNorm in gamma;
// HDR, depth, shadow and video don't depend on it.
#include <cstdio>

#include "render/formats.h"
#include "test_runner.h"

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

}  // namespace

RADICAL_TEST_MAIN() {
    using namespace radical::render::fmt;
    constexpr int32_t kGamma = 0, kLinear = 1;
    constexpr int32_t kLDR = 0, kHDR = 1, kDepthStencil = 2, kShadow = 3, kVideo = 4;

    expect(default_format_for_color_space(kLDR, kGamma) == R8G8B8A8_UNorm, "gamma: LDR is R8G8B8A8_UNorm");
    expect(default_format_for_color_space(kLDR, kLinear) == R8G8B8A8_SRGB, "linear: LDR is R8G8B8A8_SRGB");
    for (int32_t cs : {kGamma, kLinear}) {
        expect(default_format_for_color_space(kHDR, cs) == R16G16B16A16_SFloat, "HDR is R16G16B16A16_SFloat in both");
        expect(default_format_for_color_space(kDepthStencil, cs) == D32_SFloat_S8_UInt, "DepthStencil is D32_SFloat_S8_UInt");
        expect(default_format_for_color_space(kShadow, cs) == D32_SFloat, "Shadow is D32_SFloat in both");
        expect(default_format_for_color_space(kVideo, cs) == R8G8B8A8_UNorm, "Video is R8G8B8A8_UNorm in both");
        expect(default_format_for_color_space(kLDR, cs) == default_format(kLDR, cs == kLinear),
               "matches default_format with the colour space as a flag");
    }
    // Anything but Linear (1) is gamma, as the player treats an unread or unknown setting.
    expect(default_format_for_color_space(kLDR, -1) == R8G8B8A8_UNorm, "an unknown colour space (-1) is gamma");
    expect(default_format_for_color_space(kLDR, 2) == R8G8B8A8_UNorm, "an unknown colour space (2) is gamma");

    if (g_failures) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("default_format: all passed\n");
    return 0;
}

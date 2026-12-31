// A long run on the PC device keeps its driver memory bounded from frame to frame. DXVK (the Linux device) recycles a
// context's descriptor sets only when a frame ends, and only a swap chain's Present ends one; a device that just
// flushed kept every set until about 98000 of them. On Mesa lavapipe each set is a separate memory mapping, so a
// long run hit vm.max_map_count and crashed in vkAllocateDescriptorSets. generate_mips allocates descriptor sets
// in DXVK (one per mip pass), so this runs a few thousand frames of it and checks, on Linux, that the process's
// mapping count does not grow with the frame count. Skips when no device can be made (hidden window,
// tests/common/hidden_window.cpp).
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "gfx/device.h"
#include "test_runner.h"

using namespace radical;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

// Lines of /proc/self/maps: the process's memory mappings. -1 where there is no /proc (Windows).
long mappings() {
    std::ifstream f("/proc/self/maps");
    if (!f) return -1;
    long n = 0;
    std::string line;
    while (std::getline(f, line)) n++;
    return n;
}

}  // namespace

RADICAL_TEST_MAIN() {
    gfx::Device* dev = gfx::device();
    if (!dev) {
        std::printf("SKIP no device\n");
        return 0;
    }
    constexpr int kSide = 64, kMips = 7;
    std::vector<uint8_t> pixels(size_t(kSide) * kSide * 4, 200);
    gfx::TextureDesc desc;
    desc.width = kSide;
    desc.height = kSide;
    desc.mips = kMips;
    desc.format = gfx::Format::RGBA8;
    std::vector<std::unique_ptr<gfx::Texture>> textures;
    for (int i = 0; i < 4; i++) {
        textures.push_back(dev->create_texture(desc, pixels.data(), size_t(kSide) * 4));
        check(textures.back() != nullptr, "a mipped RGBA8 texture is made");
    }
    if (g_fail) return 1;

    auto frame = [&] {
        for (auto& t : textures) dev->generate_mips(t.get());
        dev->present(0);
    };
    // Warm up first, so caches and pools of a steady frame exist before the count is taken.
    constexpr int kWarmup = 200, kFrames = 3000;
    for (int i = 0; i < kWarmup; i++) frame();
    const long before = mappings();
    for (int i = 0; i < kFrames; i++) frame();
    const long after = mappings();

    // 3000 frames of 4 x 6 mip passes are 72000 descriptor sets; kept until the frame ends, they were as many
    // mappings on lavapipe. Recycled each frame, the count stays where the warm-up left it, give or take.
    if (before >= 0 && after >= 0) {
        std::printf("mappings: %ld after warm-up, %ld after %d more frames\n", before, after, kFrames);
        check(after - before < 2000, "the process's mappings do not grow with the frame count");
    } else {
        std::printf("SKIP mapping count (no /proc/self/maps)\n");
    }

    std::vector<uint8_t> px;
    check(dev->read_pixels(textures[0].get(), 0, 0, 1, 1, px) && px.size() >= 4 && px[0] == 200,
          "the device still reads back after the run");
    textures.clear();
    return g_fail ? 1 : 0;
}

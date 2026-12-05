// GrabPass's device side: copying the back buffer as drawn so far into a texture between draws (Device::
// copy_backbuffer), and copy_texture from a render target, on the PC's device (hidden window, tests/common/
// hidden_window.cpp). Skips when no device can be made.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "gfx/device.h"

using namespace radical;

static int g_fail = 0;

static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static bool near(uint8_t a, int b) { return std::abs(int(a) - b) <= 1; }

static bool pixel_is(gfx::Device* dev, gfx::Texture* t, int x, int y, int r, int g, int b) {
    std::vector<uint8_t> px;
    if (!dev->read_pixels(t, x, y, 1, 1, px) || px.size() < 4) return false;
    return near(px[0], r) && near(px[1], g) && near(px[2], b);
}

int main() {
    gfx::Device* dev = gfx::device();
    if (!dev) {
        std::printf("SKIP no device\n");
        return 0;
    }
    check(dev->grabs(), "the PC device grabs mid-frame");

    int w = 0, h = 0;
    dev->backbuffer_size(w, h);
    dev->set_render_target(nullptr, nullptr);
    gfx::Viewport all{0, 0, w, h};
    dev->set_viewport(all);
    const float blue[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    dev->clear(true, blue, false, 0, false, 0);

    gfx::TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = gfx::Format::RGBA8;
    d.render_target = true;
    auto grab = dev->create_texture(d);
    check(grab != nullptr, "a back-buffer-sized RGBA8 texture");
    check(dev->copy_backbuffer(grab.get()), "copy_backbuffer copies into it");
    check(pixel_is(dev, grab.get(), w / 2, h / 2, 64, 128, 191), "the grab holds what the back buffer held");

    // Later draws don't reach a grab already taken.
    const float red[4] = {1, 0, 0, 1};
    dev->clear(true, red, false, 0, false, 0);
    check(pixel_is(dev, grab.get(), 1, 1, 64, 128, 191), "drawing after the grab leaves it as it was");
    check(dev->copy_backbuffer(grab.get()) && pixel_is(dev, grab.get(), 1, 1, 255, 0, 0), "a second grab sees the new contents");

    gfx::TextureDesc small = d;
    small.width = w / 2;
    auto wrong = dev->create_texture(small);
    check(wrong && !dev->copy_backbuffer(wrong.get()), "a texture of another size is refused");

    // A render target as the source (a camera drawing into a texture): copy_texture.
    gfx::TextureDesc rd = d;
    rd.width = 64;
    rd.height = 32;
    auto target = dev->create_texture(rd);
    auto copy = dev->create_texture(rd);
    dev->set_render_target(target.get(), nullptr);
    dev->set_viewport(gfx::Viewport{0, 0, 64, 32});
    const float green[4] = {0, 1, 0, 1};
    dev->clear(true, green, false, 0, false, 0);
    dev->copy_texture(target.get(), copy.get());
    check(pixel_is(dev, copy.get(), 10, 10, 0, 255, 0), "copy_texture grabs a render target");
    dev->set_render_target(nullptr, nullptr);

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}

// GrabPass's device side: copying the back buffer as drawn so far into a texture between draws (Device::
// copy_backbuffer), and copy_texture from a render target, on the PC's device (hidden window, tests/common/
// hidden_window.cpp). Skips when no device can be made.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "gfx/device.h"
#include "test_runner.h"

#ifdef _WIN32
#include <windows.h>
#include <d3dcompiler.h>
#endif

using namespace radical;

static int g_fail = 0;

static void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

static bool close_to(uint8_t a, int b) { return std::abs(int(a) - b) <= 1; }

static bool pixel_is(gfx::Device* dev, gfx::Texture* t, int x, int y, int r, int g, int b) {
    std::vector<uint8_t> px;
    if (!dev->read_pixels(t, x, y, 1, 1, px) || px.size() < 4) return false;
    return close_to(px[0], r) && close_to(px[1], g) && close_to(px[2], b);
}

RADICAL_TEST_MAIN() {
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

#ifdef _WIN32
    // A draw after a copy from the bound target still lands: GrabPass copies between an object's passes, with no target
    // change in between. Programs compiled here (d3dcompiler_47): a full-screen triangle in green.
    if (HMODULE dc = LoadLibraryA("d3dcompiler_47.dll")) {
        auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(dc, "D3DCompile")));
        const char* vs_src = "float4 main(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2);"
                             " return float4(p * 2 - 1, 0.5, 1); }";
        const char* ps_src = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";
        ID3DBlob *vsb = nullptr, *psb = nullptr;
        bool built = compile &&
                     SUCCEEDED(compile(vs_src, std::strlen(vs_src), nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vsb, nullptr)) &&
                     SUCCEEDED(compile(ps_src, std::strlen(ps_src), nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &psb, nullptr));
        auto vsp = built ? dev->create_program(gfx::Stage::Vertex, vsb->GetBufferPointer(), vsb->GetBufferSize()) : nullptr;
        auto psp = built ? dev->create_program(gfx::Stage::Fragment, psb->GetBufferPointer(), psb->GetBufferSize()) : nullptr;
        if (vsp && psp) {
            gfx::DrawCall c;
            c.vs = vsp.get();
            c.ps = psp.get();
            c.index_count = 3;
            c.state.ztest = 8;
            c.state.zwrite = false;
            c.state.cull = 0;
            const float red[4] = {1, 0, 0, 1};
            dev->set_render_target(target.get(), nullptr);
            dev->set_viewport(gfx::Viewport{0, 0, 64, 32});
            dev->clear(true, red, false, 0, false, 0);
            dev->draw(c);
            check(pixel_is(dev, target.get(), 10, 10, 0, 255, 0), "the test draw lands");
            dev->clear(true, red, false, 0, false, 0);
            dev->copy_texture(target.get(), copy.get());  // a grab of the bound target
            dev->draw(c);                                 // the object's next pass, same target
            check(pixel_is(dev, target.get(), 10, 10, 0, 255, 0), "a draw after copying from the bound target lands");
            check(pixel_is(dev, copy.get(), 10, 10, 255, 0, 0), "the copy holds the target before that draw");

            // As the renderer does it: the target with a depth buffer, and the copy bound as a texture for the draw.
            gfx::TextureDesc dd;
            dd.width = 64;
            dd.height = 32;
            dd.format = gfx::Format::D24S8;
            dd.render_target = true;
            auto depth = dev->create_texture(dd);
            dev->set_render_target(target.get(), depth.get());
            dev->set_viewport(gfx::Viewport{0, 0, 64, 32});
            dev->clear(true, red, true, 0.0f, true, 0);
            dev->copy_texture(target.get(), copy.get());
            dev->set_texture(gfx::Stage::Fragment, 0, copy.get());
            dev->set_texture(gfx::Stage::Fragment, 1, copy.get());
            dev->draw(c);
            check(pixel_is(dev, target.get(), 10, 10, 0, 255, 0), "with a depth buffer and the copy bound, the draw lands");
            dev->set_render_target(nullptr, nullptr);
        } else {
            std::printf("SKIP no shader compiler\n");
        }
        if (vsb) vsb->Release();
        if (psb) psb->Release();
    }
#endif

    std::printf("%s (%d failed)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}

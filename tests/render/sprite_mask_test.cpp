// The SpriteMask stencil rules (render/sprite.h): masks with the same sorting range in the same SortingGroup share
// one of the stencil's top four bits, a fifth range gets none, and a renderer with a mask interaction tests the bits
// of the ranges of its own group that hold its sorting key (back < key <= front). Also a pass's stencil faces: an
// unset face (Unity serializes it as Always / Keep) takes the common Comp/Pass, as uGUI's Mask relies on.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "scripting/icalls.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

int64_t key(int32_t layer, int32_t order) { return (int64_t(layer) << 32) + order; }

}  // namespace

int main() {
    std::vector<SpriteMaskRange> ranges;
    const uint8_t a = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120), 0);
    const uint8_t b = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120), 0);
    const uint8_t all = sprite_mask_range_bit(ranges, INT64_MIN, INT64_MAX, 0);
    expect(a == 0x80 && b == a && all == 0x40 && ranges.size() == 2, "the same range shares a bit; a new one takes the next");
    const uint8_t grouped = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120), 77);
    expect(grouped == 0x20, "the same range in another SortingGroup is another range");
    const uint8_t fourth = sprite_mask_range_bit(ranges, key(0, 0), key(0, 1), 0);
    const uint8_t fifth = sprite_mask_range_bit(ranges, key(0, 1), key(0, 2), 0);
    expect(fourth == 0x10 && fifth == 0 && ranges.size() == 4, "a fifth range gets no bit (its masks aren't drawn)");
    expect((a | all | grouped | fourth) == kSpriteMaskBits, "SpriteMask uses only the stencil's top four bits");

    std::vector<SpriteMaskRange> one;
    sprite_mask_range_bit(one, key(2, 99), key(2, 120), 0);
    gfx::StencilState st;
    expect(sprite_mask_stencil(0, key(2, 100), 0, one, &st) && !st.enabled, "no interaction: no test");
    expect(sprite_mask_stencil(1, key(2, 100), 0, one, &st) && st.enabled && st.read_mask == 0x80 &&
               st.front.comp == 6 && st.write_mask == 0,
           "inside, in range: draws where the bit is set (NotEqual 0), writes nothing");
    expect(sprite_mask_stencil(2, key(2, 120), 0, one, &st) && st.enabled && st.front.comp == 3,
           "outside, at the range's front (included): draws where the bit is clear (Equal 0)");
    expect(!sprite_mask_stencil(1, key(2, 99), 0, one, &st), "inside, at the range's back (excluded): never shows");
    expect(!sprite_mask_stencil(1, key(1, 0), 0, one, &st), "inside, on another layer: never shows");
    expect(sprite_mask_stencil(2, key(1, 0), 0, one, &st) && !st.enabled, "outside, out of every range: shows untested");
    expect(!sprite_mask_stencil(1, key(2, 100), 5, one, &st), "inside, in another SortingGroup than the mask: never shows");
    expect(sprite_mask_stencil(2, key(2, 100), 5, one, &st) && !st.enabled,
           "outside, in another SortingGroup than the mask: shows untested");
    std::vector<SpriteMaskRange> both;
    sprite_mask_range_bit(both, key(2, 99), key(2, 120), 0);
    sprite_mask_range_bit(both, INT64_MIN, INT64_MAX, 0);
    expect(sprite_mask_stencil(1, key(2, 100), 0, both, &st) && st.read_mask == 0xc0, "two ranges holding it: both bits");

    // A renderer beside a mask on its GameObject (instance id 40), sorted at the mask's back bound, is inside it.
    std::vector<SpriteMaskRange> own;
    const uint8_t own_bit = sprite_mask_range_bit(own, key(2, 99), key(2, 120), 0, 40);
    expect(sprite_mask_range_bit(own, key(2, 99), key(2, 120), 0, 41) == own_bit && own.size() == 1 &&
               own[0].owners.size() == 2,
           "masks of one range on two GameObjects: one bit, both owners");
    expect(sprite_mask_stencil(2, key(2, 99), 0, own, &st, 40) && st.enabled && st.read_mask == own_bit &&
               st.front.comp == 3,
           "outside, at the back of its own GameObject's mask: tested, hidden inside it");
    expect(sprite_mask_stencil(1, key(2, 99), 0, own, &st, 41) && st.enabled && st.front.comp == 6,
           "inside, at the back of its own GameObject's mask: shows inside it");
    expect(sprite_mask_stencil(2, key(2, 99), 0, own, &st, 42) && !st.enabled,
           "at the back bound on another GameObject: out of the range, untested");
    expect(sprite_mask_stencil(2, key(2, 98), 0, own, &st, 40) && !st.enabled,
           "behind its own GameObject's mask's range: untested");
    expect(sprite_mask_stencil(2, key(2, 99), 0, own, &st, 0) && !st.enabled, "no GameObject: back excluded");

    // uGUI's Mask (write mask 0xff on push and pop) keeps off SpriteMask's bits while they are reserved.
    gfx::PipelineState ui;
    ui.stencil.enabled = true;
    ui.stencil.ref = 1;
    ui.stencil.read_mask = 0xff;
    ui.stencil.write_mask = 0xff;
    apply_engine_stencil(ui, nullptr, kSpriteMaskBits);
    expect(ui.stencil.write_mask == 0x0f && ui.stencil.read_mask == 0x0f && ui.stencil.ref == 1,
           "reserved bits: a shader's stencil state keeps to the low four bits");
    gfx::PipelineState plain;
    apply_engine_stencil(plain, nullptr, kSpriteMaskBits);
    expect(!plain.stencil.enabled && plain.stencil.write_mask == 0xff, "reserved bits: a pass without stencil is unchanged");
    StencilOverride clear;
    clear.stencil.enabled = true;
    clear.stencil.write_mask = kSpriteMaskBits;
    clear.color_off = clear.depth_off = true;
    gfx::PipelineState cl;
    apply_engine_stencil(cl, &clear, kSpriteMaskBits);
    expect(cl.stencil.write_mask == kSpriteMaskBits && cl.blend.write_mask == 0 && cl.ztest == 8 && !cl.zwrite,
           "an override replaces the stencil state, and can turn color and depth off");

    {
        // UI/Default: "Comp [_StencilComp]" on the common state, the faces unset (Always, <noninit>).
        StateValue common_comp{0, 7}, unset_face{8, -1}, own_face{3, -1}, prop_face{0, 9};
        expect(&stencil_face_value(unset_face, common_comp, 8.0f) == &common_comp,
               "an unset face's compare (Always) takes the common Comp [_StencilComp]");
        expect(&stencil_face_value(own_face, common_comp, 8.0f) == &own_face, "a face's own compare (CompFront Equal) wins");
        expect(&stencil_face_value(prop_face, common_comp, 8.0f) == &prop_face, "a face's own property wins");
        StateValue common_pass{0, 5}, unset_pass{0, -1};
        expect(&stencil_face_value(unset_pass, common_pass, 0.0f) == &common_pass, "an unset face's pass (Keep) takes Pass");
        StateValue zero_comp{0, -1};
        expect(&stencil_face_value(zero_comp, common_comp, 8.0f) == &common_comp,
               "a face with comp 0 (Disabled/unset) takes the common Comp");
    }

    // SpriteShapeRenderer: GetBounds() writes must not be shadowed forever by an earlier SetLocalAABB call.
    {
        struct SpriteChannelInfo {
            void* buffer;
            int32_t count;
            int32_t offset;
            int32_t stride;
        };
        auto set_aabb = reinterpret_cast<void (*)(intptr_t, const Vector3*)>(
            icalls::registered_for_test("UnityEngine.U2D.SpriteShapeRenderer::SetLocalAABB_Injected(System.IntPtr,UnityEngine.Bounds&)"));
        auto get_data = reinterpret_cast<void (*)(intptr_t, int32_t, SpriteChannelInfo*)>(
            icalls::registered_for_test(
                "UnityEngine.U2D.SpriteShapeRenderer::GetDataInfo_Injected(System.IntPtr,UnityEngine.U2D.SpriteShapeDataType,UnityEngine.U2D.SpriteChannelInfo&)"));
        expect(set_aabb && get_data, "SpriteShapeRenderer bounds icalls registered");
        if (set_aabb && get_data) {
            auto* ss = new SpriteShapeRenderer();
            const Vector3 aabb1[2] = {{1, 2, 3}, {4, 5, 6}};
            set_aabb(reinterpret_cast<intptr_t>(ss), aabb1);
            Vector3 c{}, e{};
            ss->compute_local_bounds(c, e);
            expect(c.x == 1 && c.y == 2 && c.z == 3 && e.x == 4 && e.y == 5 && e.z == 6,
                   "SetLocalAABB sets SpriteShapeRenderer local bounds");
            SpriteChannelInfo info{};
            get_data(reinterpret_cast<intptr_t>(ss), 2, &info);
            expect(info.buffer != nullptr && info.count == 1 && info.stride == 24, "GetBounds() returns a Bounds buffer");
            if (info.buffer) {
                auto* b = static_cast<Vector3*>(info.buffer);
                b[0] = {7, 8, 9};
                b[1] = {10, 11, 12};
                ss->compute_local_bounds(c, e);
                expect(c.x == 7 && c.y == 8 && c.z == 9 && e.x == 10 && e.y == 11 && e.z == 12,
                       "GetBounds() writes update bounds even after an earlier SetLocalAABB");
            }
        }
    }

    if (g_failures) std::printf("%d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}

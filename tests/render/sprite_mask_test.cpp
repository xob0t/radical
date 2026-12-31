// The SpriteMask stencil rules (render/sprite.h): masks with the same sorting range in the same SortingGroup share
// a range entry. Up to 4 ranges use static bits in kSpriteMaskBits (0xf0); past 4 ranges, SpriteMaskBitCache
// dynamically assigns, clears, and redraws those 4 bits via LRU (unioning 5+ overlapping ranges on one renderer
// into a single bit) while keeping the low 4 bits free for uGUI's Mask. Also a pass's stencil faces: an unset face
// (Unity serializes it as Always / Keep) takes the common Comp/Pass, as uGUI's Mask relies on.
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "render/renderer.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "scripting/icalls.h"
#include "test_runner.h"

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

RADICAL_TEST_MAIN() {
    std::vector<SpriteMaskRange> ranges;
    const uint8_t a = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120), 0);
    const uint8_t b = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120), 0);
    const uint8_t all = sprite_mask_range_bit(ranges, INT64_MIN, INT64_MAX, 0);
    expect(a == 0x80 && b == a && all == 0x40 && ranges.size() == 2, "the same range shares a bit; a new one takes the next");
    const uint8_t grouped = sprite_mask_range_bit(ranges, key(2, 99), key(2, 120), 77);
    expect(grouped == 0x20, "the same range in another SortingGroup is another range");
    const uint8_t fourth = sprite_mask_range_bit(ranges, key(0, 0), key(0, 1), 0);
    const uint8_t fifth = sprite_mask_range_bit(ranges, key(0, 1), key(0, 2), 0);
    expect(fourth == 0x10 && fifth == 0 && ranges.size() == 4,
           "static-path helper: a fifth range gets no static bit (dynamic path handles >4)");
    expect((a | all | grouped | fourth) == kSpriteMaskBits, "SpriteMask uses only the stencil's top four bits");

    // Unlimited range registration (sprite_mask_range_add) & pure read-only query (sprite_mask_active_ranges).
    {
        std::vector<SpriteMaskRange> many;
        for (int i = 0; i < 8; ++i) {
            const uint32_t idx = sprite_mask_range_add(many, key(0, i * 10), key(0, i * 10 + 10), 0, 100 + i);
            expect(idx == uint32_t(i), "sprite_mask_range_add registers unlimited distinct ranges");
        }
        expect(many.size() == 8 && many[0].bit == 0x80 && many[3].bit == 0x10 && many[4].bit == 0 && many[7].bit == 0,
               "ranges 0..3 get static bits; ranges 4..7 are retained with bit == 0 for dynamic cache");
        const uint32_t dup = sprite_mask_range_add(many, key(0, 60), key(0, 70), 0, 206);
        const uint32_t dup_same_owner = sprite_mask_range_add(many, key(0, 60), key(0, 70), 0, 206);
        expect(dup == 6 && dup_same_owner == 6 && many.size() == 8 && many[6].owners.size() == 2,
               "duplicate range beyond 4th reuses index and deduplicates owners");

        // SortingGroup isolation on >4 ranges.
        const uint32_t grp_idx = sprite_mask_range_add(many, key(0, 60), key(0, 70), 99, 300);
        expect(grp_idx == 8 && many.size() == 9, "same range in another SortingGroup gets its own range index");

        std::vector<uint32_t> active;
        sprite_mask_active_ranges(key(0, 75), 0, many, active);
        expect(active.size() == 1 && active[0] == 7, "8th range (index 7) resolves cleanly");
        sprite_mask_active_ranges(key(0, 60), 0, many, active, 206);
        expect(active.size() == 2 && active[0] == 5 && active[1] == 6,
               "same-GO back-bound owner exception works on ranges past the 4th");
        sprite_mask_active_ranges(key(0, 65), 99, many, active);
        expect(active.size() == 1 && active[0] == 8, "SortingGroup isolation works on ranges past the 4th");

        // sprite_mask_stencil_for_bits strips any bits outside kSpriteMaskBits.
        gfx::StencilState sb;
        expect(sprite_mask_stencil_for_bits(1, 0x95, &sb) && sb.enabled && sb.read_mask == 0x90 && sb.write_mask == 0 &&
                   sb.front.comp == 6,
               "sprite_mask_stencil_for_bits tests only kSpriteMaskBits (NotEqual 0 for inside)");
        expect(!sprite_mask_stencil_for_bits(1, 0x0f, &sb),
               "sprite_mask_stencil_for_bits treats low uGUI bits as empty for inside");
        expect(sprite_mask_stencil_for_bits(2, 0x0f, &sb) && !sb.enabled,
               "sprite_mask_stencil_for_bits treats low uGUI bits as empty (untested) for outside");
    }

    // SpriteMaskBitCache: 4-slot LRU allocator, pinning for 2..4 overlapping ranges, 5+ union-set, uGUI bit preservation.
    {
        constexpr int kNumRegions = 8;
        constexpr uint8_t kUguiLowBits = 0x05;
        std::array<uint8_t, kNumRegions> stencil_buf{};
        stencil_buf.fill(kUguiLowBits);

        int clear_calls = 0;
        int draw_calls = 0;
        bool bad_bit = false;
        std::vector<uint32_t> last_cleared_ranges;

        auto clear_slot = [&](uint8_t bit, const std::vector<uint32_t>& old_ranges) -> bool {
            if ((bit & ~kSpriteMaskBits) != 0 || bit == 0 || (bit & (bit - 1)) != 0 || old_ranges.empty())
                bad_bit = true;
            for (uint8_t& px : stencil_buf) px = uint8_t(px & ~bit);
            last_cleared_ranges = old_ranges;
            clear_calls++;
            return true;
        };
        auto draw_range = [&](uint32_t r, uint8_t bit) {
            if ((bit & ~kSpriteMaskBits) != 0 || bit == 0 || (bit & (bit - 1)) != 0 || r >= kNumRegions)
                bad_bit = true;
            stencil_buf[r] = uint8_t(stencil_buf[r] | bit);
            draw_calls++;
        };
        auto check_regions = [&](uint8_t read_mask, uint8_t expected_region_mask) -> bool {
            if ((read_mask & ~kSpriteMaskBits) != 0) return false;
            for (int r = 0; r < kNumRegions; ++r) {
                if ((stencil_buf[r] & 0x0f) != kUguiLowBits) return false;
                const bool inside = (stencil_buf[r] & read_mask) != 0;
                const bool want = ((expected_region_mask >> r) & 1u) != 0;
                if (inside != want) return false;
            }
            return true;
        };

        SpriteMaskBitCache cache;
        // 1. Fill all 4 empty slots (ranges 0..3): zero clears, 4 draws.
        for (uint32_t r = 0; r < 4; ++r) {
            const uint8_t b = cache.materialize({r}, clear_slot, draw_range);
            expect(check_regions(b, uint8_t(1u << r)), "bit cache: initial 4 ranges populate empty slots accurately");
        }
        expect(clear_calls == 0 && draw_calls == 4 && !bad_bit, "bit cache: first 4 ranges require 0 clears, 4 draws");

        // 2. Touch range 0 (exact hit, bumps LRU so range 1 is now oldest).
        const uint8_t b0_hit = cache.materialize({0}, clear_slot, draw_range);
        expect(clear_calls == 0 && draw_calls == 4 && check_regions(b0_hit, 1u << 0),
               "bit cache: exact hit emits 0 clears and 0 draws");

        // 3. Range 4 evicts LRU range 1 (NOT range 0!).
        const uint8_t b4 = cache.materialize({4}, clear_slot, draw_range);
        expect(clear_calls == 1 && draw_calls == 5 && last_cleared_ranges == std::vector<uint32_t>{1} &&
                   check_regions(b4, 1u << 4),
               "bit cache: range 4 evicts LRU range 1, clears only its bit, and renders range 4 accurately");

        // 4. Advance through ranges 5, 6, 7: now slots hold {0} (oldest after touch), {4}, {5}, {6} -> {7} evicts {0}.
        //    Wait: touch {0} right before {5,6,7}? Let's put {0} as oldest, then request multi-range {0, 2, 3} so
        //    pinning protects {0} despite being LRU!
        cache.reset();
        stencil_buf.fill(kUguiLowBits);
        clear_calls = draw_calls = 0;
        cache.materialize({0}, clear_slot, draw_range);  // clock=1 (LRU)
        cache.materialize({5}, clear_slot, draw_range);  // clock=2
        cache.materialize({6}, clear_slot, draw_range);  // clock=3
        cache.materialize({7}, clear_slot, draw_range);  // clock=4
        clear_calls = draw_calls = 0;
        // Multi-range {0, 2, 3}: {0} is pinned (not evicted!), {5} and {6} are evicted for {2} and {3}.
        const uint8_t b023 = cache.materialize({0, 2, 3}, clear_slot, draw_range);
        expect(clear_calls == 2 && draw_calls == 2 && check_regions(b023, (1u << 0) | (1u << 2) | (1u << 3)),
               "bit cache: pinning protects LRU resident range {0} while populating {2, 3}");
        // Multi-range {0, 1, 2, 3}: {0, 2, 3} all stay pinned, only {7} evicted for {1}.
        clear_calls = draw_calls = 0;
        const uint8_t b0123 = cache.materialize({0, 1, 2, 3}, clear_slot, draw_range);
        expect(clear_calls == 1 && draw_calls == 1 && b0123 == kSpriteMaskBits &&
                   check_regions(b0123, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3)),
               "bit cache: 4 active ranges pin 3 residents and evict only 1 slot");

        // 5. 5+ simultaneously overlapping ranges ({0, 1, 2, 3, 4, 5}): union into 1 bit!
        clear_calls = draw_calls = 0;
        const std::vector<uint32_t> union6 = {0, 1, 2, 3, 4, 5};
        const uint8_t bu6 = cache.materialize(union6, clear_slot, draw_range);
        expect(clear_calls == 1 && draw_calls == 6 && (bu6 & (bu6 - 1)) == 0 && (bu6 & kSpriteMaskBits) != 0 &&
                   check_regions(bu6, 0x3fu),
               "bit cache: 6 overlapping ranges union into 1 stencil bit (regions 0..5 inside, 6..7 outside)");

        // 6. Re-querying the exact same 6-range union is a zero-cost cache hit!
        clear_calls = draw_calls = 0;
        const uint8_t bu6_hit = cache.materialize(union6, clear_slot, draw_range);
        expect(bu6_hit == bu6 && clear_calls == 0 && draw_calls == 0 && check_regions(bu6_hit, 0x3fu),
               "bit cache: repeated 6-range union hits cache with 0 clears and 0 draws");

        // 7. Querying a strict subset {0, 1} must NOT reuse the {0..5} union bit (must exclude regions 2..5!).
        const uint8_t b01 = cache.materialize({0, 1}, clear_slot, draw_range);
        expect(check_regions(b01, (1u << 0) | (1u << 1)),
               "bit cache: subset {0, 1} does not falsely reuse union {0..5} bit");
        expect(!bad_bit, "bit cache: never touches bits outside kSpriteMaskBits (uGUI low 4 bits preserved)");

        // 8. Slot poisoning on clear failure & fail-closed when all 4 slots are poisoned.
        cache.reset();
        stencil_buf.fill(kUguiLowBits);
        for (uint32_t r = 0; r < 4; ++r) cache.materialize({r}, clear_slot, draw_range);
        uint8_t fail_mask = 0x80;  // slot 0 fails to clear; slots 1..3 clear normally
        auto clear_maybe_fail = [&](uint8_t bit, const std::vector<uint32_t>& old_ranges) -> bool {
            if (bit & fail_mask) return false;
            return clear_slot(bit, old_ranges);
        };
        clear_calls = draw_calls = 0;
        const uint8_t b4_poison = cache.materialize({4}, clear_maybe_fail, draw_range);
        expect(cache.slots[0].poisoned && b4_poison == 0x40 && check_regions(b4_poison, 1u << 4),
               "bit cache: failed clear poisons LRU slot 0 (0x80) and allocates clean slot 1 (0x40)");
        // Subsequent ranges must never touch poisoned 0x80; 4 overlapping ranges fall back to a union in a clean slot.
        const uint8_t b5_p = cache.materialize({5}, clear_maybe_fail, draw_range);
        const uint8_t b6_p = cache.materialize({6}, clear_maybe_fail, draw_range);
        const uint8_t b_union4 = cache.materialize({0, 1, 2, 3}, clear_maybe_fail, draw_range);
        expect((b5_p & 0x80) == 0 && (b6_p & 0x80) == 0 && (b_union4 & 0x80) == 0 &&
                   check_regions(b_union4, 0x0fu),
               "bit cache: poisoned slot 0 is never reused; 4 overlapping ranges union into a clean slot");
        // Now make ALL slots fail to clear: requesting a non-resident range poisons the remaining clean slots and
        // fails closed returning 0 (never recycling a stale bit).
        fail_mask = kSpriteMaskBits;
        const uint8_t b_fail = cache.materialize({7}, clear_maybe_fail, draw_range);
        expect(b_fail == 0 && cache.slots[0].poisoned && cache.slots[1].poisoned && cache.slots[2].poisoned &&
                   cache.slots[3].poisoned,
               "bit cache: when all 4 slots fail to clear, materialize fails closed returning 0");
        clear_calls = draw_calls = 0;
        expect(cache.materialize({0}, clear_maybe_fail, draw_range) == 0 && clear_calls == 0 && draw_calls == 0,
               "bit cache: subsequent calls while all slots are poisoned fail closed with 0 work");
        cache.reset();
        expect(!cache.slots[0].poisoned && !cache.slots[1].poisoned && !cache.slots[2].poisoned &&
                   !cache.slots[3].poisoned,
               "bit cache: reset clears all poisoned flags");
    }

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

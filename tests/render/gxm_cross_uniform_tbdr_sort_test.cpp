// Unit tests for PS Vita GXM uniform packing & PowerVR TBDR opaque sorting optimizations:
// 1. gxm::UbPackCache: kCap >= 24 (32-entry ring), direct-pack into dst_cached parity,
//    MRU preservation on wrap, eviction with zero stale hits, and slot_count mismatch safety.
// 2. gxm::CrossUniformLayout & gxm::BoundUbState: coalesced direct F32/F16 cross-stage layout,
//    combined zero gaps, ub_direct_uncached_ok eligibility, direct copy bit-exactness (including
//    truncated constant buffers), and cross-stage (vs_serial, ps_serial, vs+ps slot keys) invalidation.
// 3. PowerVR TBDR opaque shader/material/mesh sorting: packed SortKey & unpacked FullSortItem
//    parity (including ID overflow fallback), grouping by (queue, shader_id, material_id, mesh_id, dist)
//    for queue <= 2400, preserving front-to-back for alpha-test 2450 and back-to-front for
//    transparent >= 3000, and end-to-end render_camera_scene_components draw-order verification.
#include "draw_bench.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "assets/settings.h"
#include "core/object.h"
#include "gfx/device.h"
#include "gfx/gxm/gxm_uniform_cache.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/matrix.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/renderer_internal.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "test_assert.h"
#include "test_runner.h"

namespace {

using namespace radical;
using namespace radical::gfx::gxm;
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;

struct FakeConstSlot {
    std::vector<uint8_t> buf;
    const uint8_t* data() const { return buf.data(); }
    size_t size() const { return buf.size(); }
};

void write_f32(std::vector<uint8_t>& buf, size_t off, float v) {
    if (buf.size() < off + 4) buf.resize(off + 4, 0);
    std::memcpy(buf.data() + off, &v, 4);
}

// =========================================================================
// 1. UbPackCache: capacity, direct-pack parity, wrap eviction, no stale hits
// =========================================================================
void test_ub_pack_cache() {
    static_assert(UbPackCache::kCap >= 24, "UbPackCache::kCap must hold at least 24 entries");
    expect_eq(int(UbPackCache::kCap), 32, "UbPackCache::kCap bumped to 32");

    constexpr size_t kUbBytes = 128;
    UbPackCache cache;
    cache.init(kUbBytes);

    int fill_calls = 0;
    auto expected_bytes = [&](uint64_t k0, uint64_t k1) {
        std::vector<uint8_t> out(kUbBytes, 0);
        for (size_t i = 0; i < kUbBytes; i += 8) {
            const uint64_t v = (k0 * 0x9e3779b97f4a7c15ull) ^ (k1 * 0xbf58476d1ce4e5b9ull) ^ uint64_t(i);
            std::memcpy(out.data() + i, &v, 8);
        }
        return out;
    };

    // Populate all 32 distinct material key pairs; none should evict any earlier one.
    for (uint32_t m = 0; m < UbPackCache::kCap; ++m) {
        const uint64_t keys[2] = {1000u + m, 2000u + m};
        expect(cache.find(keys, 2) == nullptr, "initial miss before insert");
        const uint8_t* ptr = cache.pack_into_slot(keys, 2, [&](uint8_t* dst_cached) {
            ++fill_calls;
            const auto ref = expected_bytes(keys[0], keys[1]);
            std::memcpy(dst_cached, ref.data(), kUbBytes);
        });
        expect(ptr != nullptr, "pack_into_slot returns cached buffer");
        const auto ref = expected_bytes(keys[0], keys[1]);
        expect(std::memcmp(ptr, ref.data(), kUbBytes) == 0, "direct-packed slot matches reference bytes");
    }
    expect_eq(fill_calls, int(UbPackCache::kCap), "exactly kCap fills for kCap distinct materials");

    // Interleaved re-reads across all 32 entries must hit 100% with bit-identical bytes.
    for (int pass = 0; pass < 3; ++pass) {
        for (uint32_t i = 0; i < UbPackCache::kCap; ++i) {
            const uint32_t m = (i * 7u + uint32_t(pass) * 5u) % UbPackCache::kCap;
            const uint64_t keys[2] = {1000u + m, 2000u + m};
            const uint8_t* hit = cache.find(keys, 2);
            expect(hit != nullptr, "all 32 interleaved materials stay hot in UbPackCache");
            if (hit) {
                const auto ref = expected_bytes(keys[0], keys[1]);
                expect(std::memcmp(hit, ref.data(), kUbBytes) == 0, "cached hit bytes remain exact");
            }
        }
    }
    expect_eq(fill_calls, int(UbPackCache::kCap), "zero re-packs on 32-material interleaved hits");

    for (bool miss : {false, true}) {
        radical::test::draw_bench(miss ? "uniform miss" : "uniform hit", 2000000, [&](int i) {
            const unsigned m = unsigned(i) % UbPackCache::kCap;
            const uint64_t keys[] = {1000u + m, miss ? 5000u + unsigned(i) : 2000u + m};
            const auto* hit = cache.find(keys, 2);
            return hit ? unsigned(*hit) : 1u;
        });
    }

    // Touch slot 0 so it becomes MRU (`last`), then insert a 33rd material:
    // MRU slot 0 must survive eviction, while slot 1 is evicted cleanly without returning stale data.
    const uint64_t k_mru[2] = {1000u, 2000u};
    expect(cache.find(k_mru, 2) != nullptr, "touch slot 0 to make it MRU");
    const uint64_t k_new[2] = {9000u, 9001u};
    const uint8_t* ptr_new = cache.pack_into_slot(k_new, 2, [&](uint8_t* dst_cached) {
        ++fill_calls;
        const auto ref = expected_bytes(k_new[0], k_new[1]);
        std::memcpy(dst_cached, ref.data(), kUbBytes);
    });
    expect(cache.find(k_mru, 2) != nullptr, "MRU entry protected from immediate eviction");
    const uint64_t k_evicted[2] = {1001u, 2001u};
    expect(cache.find(k_evicted, 2) == nullptr, "evicted slot returns miss (never stale data)");
    const auto ref_new = expected_bytes(k_new[0], k_new[1]);
    expect(std::memcmp(ptr_new, ref_new.data(), kUbBytes) == 0, "new entry bytes match reference");

    // Different slot_count with identical prefix key must not falsely match.
    const uint64_t k_short[1] = {9000u};
    expect(cache.find(k_short, 1) == nullptr, "slot_count mismatch does not return stale entry");

    // Different high and low words with identical bucket hashes.
    cache.clear();
    expect(!cache.find(k_new, 2), "clear drops both MRU and bucket membership");
    for (uint32_t i = 0; i < 96; ++i) {
        uint64_t k[8] = {1, 2, 3, 4, 5, 6, 7, (uint64_t(i) << 32) | (100u - i)};
        expect(!cache.find(k, 8), "colliding eighth key is a miss");
        cache.pack_into_slot(k, 8, [i](uint8_t* dst) { dst[0] = uint8_t(i); });
    }
    for (uint32_t i = 0; i < 96; ++i) {
        uint64_t k[8] = {1, 2, 3, 4, 5, 6, 7, (uint64_t(i) << 32) | (100u - i)};
        const auto* hit = cache.find(k, 8);
        expect(i < 64 ? !hit : hit && hit[0] == i, "collisions preserve all retained keys through ring wrap");
    }
    cache.init(16);
    expect(!cache.find(k_new, 2) && !cache.find(k_short, 9), "reinit and oversized key lists miss");
}

// =========================================================================
// 2. CrossUniformLayout coalescing, packing, zero-gaps, and BoundUbState
// =========================================================================
void test_cross_uniform_layout_and_cache() {
    // Vertex program has 112-byte UB:
    //   [0..64)   : VS own MVP matrix (slot 0, src 0, 64 bytes, F32)
    //   [64..80)  : cross uniform _Color     (PS slot 0, src 0, 16 bytes, F32)
    //   [80..96)  : cross uniform _Emission  (PS slot 0, src 16, 16 bytes, F32) -> coalesces with _Color!
    //   [96..112) : cross uniform _RimParams (PS slot 1, src 0, 16 bytes, F32)
    const std::vector<DirectUniform> vs_f32 = {{0, 0, 64, 0, 0}};
    const std::vector<DirectF16Uniform> vs_f16;

    CrossUniformLayout full_f32;
    full_f32.ps_serial = 42;
    full_f32.frag_slot_mask = (1u << 0) | (1u << 1);
    full_f32.direct_uniforms = {
        {80, 16, 16, 0, 0},
        {64, 0, 16, 0, 0},
        {96, 0, 16, 1, 0},
    };
    full_f32.finalize(112, vs_f32, vs_f16, /*any_fallback=*/false);

    expect_eq(full_f32.direct_uniforms.size(), size_t(2), "adjacent PS slot-0 cross F32 uniforms coalesced");
    expect_eq(int(full_f32.direct_uniforms[0].dst_off), 64, "coalesced cross F32 dst_off");
    expect_eq(int(full_f32.direct_uniforms[0].src_off), 0, "coalesced cross F32 src_off");
    expect_eq(int(full_f32.direct_uniforms[0].bytes), 32, "coalesced cross F32 bytes");
    expect_eq(int(full_f32.direct_uniforms[1].slot), 1, "second cross F32 slot");
    expect_eq(int(full_f32.frag_used_slot_count), 2, "two fragment CB slots tracked");
    expect_eq(int(full_f32.frag_used_slots[0]), 0, "frag slot 0");
    expect_eq(int(full_f32.frag_used_slots[1]), 1, "frag slot 1");
    expect(full_f32.ub_use_zero_gaps, "full F32 cross layout uses zero gaps");
    expect(full_f32.zero_gaps.empty(), "full coverage leaves zero uncovered gaps");
    expect(full_f32.ub_direct_uncached_ok, "full 16B-aligned F32 VS+cross layout enables ub_direct_uncached_ok");

    // Now test a mixed F32 + F16 + unmatched-gap cross layout (128-byte UB):
    //   [0..64)    : VS own F32 (slot 0, src 0, 64B)
    //   [64..80)   : cross F32  (PS slot 0, src 0, 16B)
    //   [80..96)   : UNMATCHED cross uniform -> must stay in zero_gaps and be zeroed!
    //   [96..112)  : cross F16  (PS slot 0, src 16, 4 floats -> 8B; src 32, 4 floats -> 8B -> coalesces to 8 floats!)
    //   [112..128) : tail padding -> zero_gaps!
    CrossUniformLayout mixed;
    mixed.ps_serial = 43;
    mixed.frag_slot_mask = (1u << 0);
    mixed.direct_uniforms = {{64, 0, 16, 0, 0}};
    mixed.direct_f16_uniforms = {
        {104, 32, 4, 0, 0},
        {96, 16, 4, 0, 0},
    };
    mixed.finalize(128, vs_f32, vs_f16, /*any_fallback=*/false);

    expect_eq(mixed.direct_f16_uniforms.size(), size_t(1), "adjacent PS F16 cross uniforms coalesced");
    expect_eq(int(mixed.direct_f16_uniforms[0].dst_off), 96, "coalesced F16 dst_off");
    expect_eq(int(mixed.direct_f16_uniforms[0].floats), 8, "coalesced F16 float count");
    expect(!mixed.ub_direct_uncached_ok, "F16/gaps disables direct uncached path");
    expect(mixed.ub_use_zero_gaps, "no fallback keeps zero-gaps path");
    expect_eq(mixed.zero_gaps.size(), size_t(2), "two uncovered gaps: unmatched cross uniform and tail");
    expect_eq(int(mixed.zero_gaps[0].off), 80, "gap 0 off");
    expect_eq(int(mixed.zero_gaps[0].bytes), 16, "gap 0 bytes");
    expect_eq(int(mixed.zero_gaps[1].off), 112, "gap 1 off");
    expect_eq(int(mixed.zero_gaps[1].bytes), 16, "gap 1 bytes");

    // Pack into a poisoned buffer and verify exact output bytes (including zeroed gaps and F16 values).
    FakeConstSlot vs_slots[16]{};
    FakeConstSlot ps_slots[16]{};
    for (int i = 0; i < 16; ++i) write_f32(vs_slots[0].buf, size_t(i) * 4, float(i + 1));
    for (int i = 0; i < 4; ++i) write_f32(ps_slots[0].buf, size_t(i) * 4, 10.0f + float(i));
    const float f16_vals[8] = {0.5f, -1.0f, 2.25f, 0.0f, -0.25f, 4.0f, 8.5f, 16.0f};
    for (int i = 0; i < 8; ++i) write_f32(ps_slots[0].buf, 16u + size_t(i) * 4, f16_vals[i]);

    std::array<uint8_t, 112> streamed{};
    expect(stream_direct_f32(streamed.data(), vs_f32, vs_slots), "stream complete vertex source");
    ps_slots[1].buf.resize(15, 0xAB);
    expect(!stream_direct_f32(streamed.data(), full_f32.direct_uniforms, ps_slots) &&
               std::memcmp(streamed.data() + 64, ps_slots[0].data(), 32) == 0 && streamed[96] == 0,
           "short second slot requests repack after writing only the complete prefix");
    ps_slots[1].buf.push_back(0xBA);
    expect(stream_direct_f32(streamed.data(), full_f32.direct_uniforms, ps_slots) &&
               std::memcmp(streamed.data(), vs_slots[0].data(), 64) == 0 &&
               std::memcmp(streamed.data() + 96, ps_slots[1].data(), 16) == 0,
           "restored slot streams both cross-stage ranges");

    std::vector<uint8_t> ub(128, 0xCC);
    expect(direct_uniforms_all_fit(vs_f32, vs_f16, vs_slots), "VS slots fit");
    expect(direct_uniforms_all_fit(mixed.direct_uniforms, mixed.direct_f16_uniforms, ps_slots), "PS slots fit");
    for (const ZeroGap& g : mixed.zero_gaps) std::memset(ub.data() + g.off, 0, g.bytes);
    copy_direct_f32_uniforms(ub.data(), vs_f32, vs_slots);
    copy_direct_f32_uniforms(ub.data(), mixed.direct_uniforms, ps_slots);
    copy_direct_f16_uniforms(ub.data(), mixed.direct_f16_uniforms, ps_slots);

    // Verify VS [0..64), PS F32 [64..80), zero gap [80..96), PS F16 [96..112), zero tail [112..128).
    expect(std::memcmp(ub.data(), vs_slots[0].data(), 64) == 0, "VS direct F32 copied verbatim");
    expect(std::memcmp(ub.data() + 64, ps_slots[0].data(), 16) == 0, "PS cross F32 copied verbatim");
    const std::array<uint8_t, 16> zeros{};
    expect(std::memcmp(ub.data() + 80, zeros.data(), 16) == 0, "unmatched cross uniform gap zeroed");
    expect(std::memcmp(ub.data() + 112, zeros.data(), 16) == 0, "tail gap zeroed");
    for (int i = 0; i < 8; ++i) {
        uint16_t got = 0;
        std::memcpy(&got, ub.data() + 96 + size_t(i) * 2, 2);
        expect_eq(got, f32_to_f16(f16_vals[i]), "PS cross F16 converted bit-identically");
    }

    // Truncated PS constant buffer triggers direct_uniforms_all_fit == false -> full zero + clamped copy.
    ps_slots[0].buf.resize(24);  // only 2 of the 8 F16 floats present
    expect(!direct_uniforms_all_fit(mixed.direct_uniforms, mixed.direct_f16_uniforms, ps_slots),
           "truncated PS CB detected by direct_uniforms_all_fit");
    std::memset(ub.data(), 0, ub.size());
    copy_direct_f32_uniforms(ub.data(), vs_f32, vs_slots);
    copy_direct_f32_uniforms(ub.data(), mixed.direct_uniforms, ps_slots);
    copy_direct_f16_uniforms(ub.data(), mixed.direct_f16_uniforms, ps_slots);
    for (int i = 0; i < 8; ++i) {
        uint16_t got = 0;
        std::memcpy(&got, ub.data() + 96 + size_t(i) * 2, 2);
        const uint16_t exp = (i < 2) ? f32_to_f16(f16_vals[i]) : 0u;
        expect_eq(got, exp, "truncated PS CB clamps copy and leaves remainder zero");
    }

    // Cross-stage BoundUbState cache key invalidation:
    // tracks (vs_serial, ps_serial, [vs_slot_keys..., ps_cross_slot_keys...]).
    BoundUbState ub_state;
    const uint64_t keys_draw1[3] = {101, 201, 301};  // VS slot 0 + PS slot 0 + PS slot 1
    ub_state.set(/*vs_serial=*/10, keys_draw1, 3, /*ps_serial=*/42);
    expect(ub_state.matches(10, keys_draw1, 3, 42), "identical consecutive cross-uniform draw hits UB cache");

    const uint64_t keys_ps_mutated[3] = {101, 201, 302};
    expect(!ub_state.matches(10, keys_ps_mutated, 3, 42), "mutated PS cross CB slot invalidates vertex UB cache");

    const uint64_t keys_vs_mutated[3] = {102, 201, 301};
    expect(!ub_state.matches(10, keys_vs_mutated, 3, 42), "mutated VS CB slot invalidates vertex UB cache");

    expect(!ub_state.matches(10, keys_draw1, 3, 43), "switching paired PS serial invalidates vertex UB cache");
    expect(!ub_state.matches(11, keys_draw1, 3, 42), "switching VS serial invalidates vertex UB cache");
    expect(!ub_state.matches1(10, 101), "matches1 never hits a cross-uniform entry with aux_serial != 0");
}

// =========================================================================
// 3. TBDR opaque sort key unit tests (packed SortKey + FullSortItem parity)
// =========================================================================
void test_tbdr_sort_keys() {
    struct Case {
        uint32_t id;
        bool transparent;
        int32_t sl_order;
        int32_t sort_order;
        int32_t queue;
        uint32_t shader_id;
        uint32_t material_id;
        uint32_t mesh_id;
        float dist;
        uint32_t tie;
    };

    const std::vector<Case> items = {
        // Opaque q=2000 (<= 2400): interleaved distances, shaders, materials, meshes
        {0, false, 0, 0, 2000, 20, 200, 50, 1.0f, 10},   // near, shader 20
        {1, false, 0, 0, 2000, 10, 101, 60, 2.0f, 11},   // shader 10, mat 101
        {2, false, 0, 0, 2000, 10, 100, 55, 9.0f, 12},   // far, shader 10, mat 100, mesh 55
        {3, false, 0, 0, 2000, 10, 100, 50, 8.0f, 13},   // far, shader 10, mat 100, mesh 50
        {4, false, 0, 0, 2000, 10, 100, 50, 3.0f, 14},   // near, shader 10, mat 100, mesh 50
        {5, false, 0, 0, 1999, 99, 999, 99, 50.0f, 15},  // lower queue 1999 MUST precede 2000 even with high IDs
        {6, false, 0, 0, 2400, 1, 1, 1, 0.5f, 16},       // queue 2400 MUST follow 2000 even with low IDs
        // AlphaTest q=2450 (> 2400, <= 2500): MUST sort strictly front-to-back by dist, ignoring shader/mat/mesh!
        {7, false, 0, 0, 2450, 50, 500, 500, 2.0f, 20},  // near, high shader
        {8, false, 0, 0, 2450, 1, 1, 1, 10.0f, 21},      // far, low shader
        {9, false, 0, 0, 2450, 25, 250, 250, 5.0f, 22},  // mid
        // Transparent q=3000 (> 2500): MUST sort strictly back-to-front by dist, ignoring shader/mat/mesh!
        {10, true, 0, 0, 3000, 1, 1, 1, 2.0f, 30},       // near (drawn LAST)
        {11, true, 0, 0, 3000, 50, 500, 500, 10.0f, 31}, // far (drawn FIRST)
        {12, true, 0, 0, 3000, 25, 250, 250, 5.0f, 32},  // mid
    };

    auto run_order = [&](bool tbdr) {
        std::vector<detail::SortKey> packed;
        std::vector<detail::FullSortItem> full;
        for (const Case& c : items) {
            detail::SortKey sk;
            const bool ok = detail::make_sort_key(c.id, c.transparent, c.sl_order, c.sort_order, c.queue,
                                                  c.shader_id, c.material_id, c.mesh_id, c.dist, c.tie, tbdr, sk);
            expect(ok, "sort key packs cleanly");
            packed.push_back(sk);
            full.push_back(detail::unpack_sort_key(sk));
        }
        std::sort(packed.begin(), packed.end(), detail::sort_key_less);
        std::sort(full.begin(), full.end(), detail::full_sort_item_less);
        expect_eq(packed.size(), full.size(), "packed and unpacked sort sizes match");
        std::vector<uint32_t> order;
        for (size_t i = 0; i < packed.size(); ++i) {
            expect_eq(packed[i].idx, full[i].idx, "packed SortKey and unpacked FullSortItem ordering match");
            order.push_back(packed[i].idx);
        }
        return order;
    };

    // TBDR ON:
    //   q=1999: [5]
    //   q=2000: (10,100,50,d=3)->4, (10,100,50,d=8)->3, (10,100,55,d=9)->2, (10,101,60,d=2)->1, (20,200,50,d=1)->0
    //   q=2400: [6]
    //   q=2450 (AlphaTest front-to-back): d=2->7, d=5->9, d=10->8
    //   q=3000 (Transparent back-to-front): d=10->11, d=5->12, d=2->10
    const std::vector<uint32_t> expected_tbdr = {5, 4, 3, 2, 1, 0, 6, 7, 9, 8, 11, 12, 10};
    const auto got_tbdr = run_order(true);
    expect(got_tbdr == expected_tbdr,
           "TBDR ON groups q<=2400 by (queue,shader,mat,mesh,dist), preserves 2450 front-to-back and 3000 back-to-front");

    // TBDR OFF (PC default):
    //   q=1999: [5]
    //   q=2000 (front-to-back): d=1->0, d=2->1, d=3->4, d=8->3, d=9->2
    //   q=2400: [6]
    //   q=2450 (front-to-back): d=2->7, d=5->9, d=10->8
    //   q=3000 (back-to-front): d=10->11, d=5->12, d=2->10
    const std::vector<uint32_t> expected_pc = {5, 0, 1, 4, 3, 2, 6, 7, 9, 8, 11, 12, 10};
    const auto got_pc = run_order(false);
    expect(got_pc == expected_pc, "TBDR OFF preserves pure front-to-back for q<=2400");

    // Overflow fallback: shader_id >= (1 << 21) or material_id >= (1 << 20) returns false from make_sort_key
    // so SceneCull unpacks to FullSortItem without silent truncation.
    detail::SortKey sk_overflow;
    expect(!detail::make_sort_key(0, false, 0, 0, 2000, 1u << 21, 1, 1, 1.0f, 0, true, sk_overflow),
           "shader_id >= 2^21 cleanly falls back to FullSortItem");
    expect(!detail::make_sort_key(0, false, 0, 0, 2000, 1, 1u << 20, 1, 1.0f, 0, true, sk_overflow),
           "material_id >= 2^20 cleanly falls back to FullSortItem");
    // Full 32-bit mesh_id fits in key_mid without overflow.
    expect(detail::make_sort_key(0, false, 0, 0, 2000, 1, 1, 0xF00DCAFEu, 1.0f, 0, true, sk_overflow),
           "32-bit mesh_id packs without overflow");
    expect_eq(detail::unpack_sort_key(sk_overflow).mesh_id, 0xF00DCAFEu, "32-bit mesh_id round-trips via unpack_sort_key");
}

// =========================================================================
// 4. End-to-end SceneCull + draw_scene_list TBDR vs PC draw-order check
// =========================================================================
struct SpyBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct SpyProgram final : gfx::Program {
    int tag = 0;
};

struct SpyDevice final : gfx::Device {
    std::vector<gfx::Program*> drawn_ps;
    std::vector<float> drawn_z;
    std::vector<uint8_t> cur_vs_cb0;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<SpyBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<SpyBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<SpyBuffer*>(buf)->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout* = nullptr) override {
        auto p = std::make_unique<SpyProgram>();
        p->stage = stage;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (stage == gfx::Stage::Vertex && slot == 0 && data && size) {
            const auto* b = static_cast<const uint8_t*>(data);
            cur_vs_cb0.assign(b, b + size);
        }
    }
    void set_constants_versioned(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t) override {
        set_constants(stage, slot, data, size);
    }
    void set_constants_borrowed(gfx::Stage stage, int slot, const void* data, size_t size, uint64_t) override {
        set_constants(stage, slot, data, size);
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        drawn_ps.push_back(c.ps);
        float tag_z = -1.0f;
        if (cur_vs_cb0.size() >= 64) {
            // unity_ObjectToWorld translation z sits at m[14] (offset 56).
            std::memcpy(&tag_z, cur_vs_cb0.data() + 56, 4);
        }
        drawn_z.push_back(tag_z);
        gfx::counters().draws++;
    }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Shader* make_spy_shader(SpyDevice& dev, const char* name, int tag, std::shared_ptr<gfx::Program>& out_ps) {
    auto vs = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0));
    auto ps = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0));
    static_cast<SpyProgram*>(ps.get())->tag = tag;
    out_ps = ps;

    auto* sh = new Shader();
    sh->name = name;
    auto sd = std::make_shared<ShaderData>();
    sd->name = name;
    sd->ok = true;
    SubShader sub;
    ShaderPass pass;
    pass.state.ztest = {4.0f, -1};
    pass.state.zwrite = {1.0f, -1};

    ProgramVariant vv;
    vv.program = vs;
    CBLayout cb;
    cb.name = "UnityPerDraw";
    cb.slot = 0;
    cb.size = 64;
    CBParam o2w;
    o2w.name = "unity_ObjectToWorld";
    o2w.prop = property_id("unity_ObjectToWorld");
    o2w.offset = 0;
    o2w.rows = 4;
    o2w.columns = 4;
    o2w.matrix = true;
    cb.params.push_back(o2w);
    vv.cbs.push_back(cb);
    pass.vs.variants.push_back(std::move(vv));

    ProgramVariant pv;
    pv.program = ps;
    pass.ps.variants.push_back(std::move(pv));

    sub.passes.push_back(std::move(pass));
    sd->subshaders.push_back(std::move(sub));
    sh->data = std::move(sd);
    return sh;
}

Mesh* make_unit_tri_mesh() {
    auto* m = new Mesh();
    const Vector3 pos[3] = {{-0.5f, -0.5f, 0}, {0.5f, -0.5f, 0}, {0.0f, 0.5f, 0}};
    const uint32_t idx[3] = {0, 1, 2};
    m->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(pos), 3, true);
    m->set_indices(0, 0, idx, 3, true, 0);
    return m;
}

void test_scene_cull_tbdr_end_to_end() {
    // PC default must be OFF so desktop golden hashes remain deterministic.
    detail::set_tbdr_opaque_sort_for_test(-1);
    expect(!detail::tbdr_opaque_sort_enabled(), "TBDR opaque sort defaults OFF on PC");

    SpyDevice dev;
    set_device_for_test(&dev);

    struct Cleanup {
        std::vector<GameObject*> gos;
        ~Cleanup() {
            detail::set_tbdr_opaque_sort_for_test(-1);
            for (GameObject* go : gos) {
                if (go && !go->is_destroyed()) player::destroy_immediate(go);
            }
            flush_graveyard();
            set_device_for_test(nullptr);
        }
    } cleanup;

    auto* cam_go = new GameObject();
    cleanup.gos.push_back(cam_go);
    auto* cam_tf = new Transform();
    cam_go->add_component(cam_tf);
    cam_tf->local_position = {0, 0, 0};
    auto* cam = new Camera();
    cam_go->add_component(cam);
    cam->orthographic = true;
    cam->orthographic_size = 5.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam_go->set_active_self(true);

    std::shared_ptr<gfx::Program> ps_a, ps_b, ps_cut_a, ps_cut_b, ps_tr_a, ps_tr_b;
    Shader* sh_a = make_spy_shader(dev, "Test/ShaderA", 1, ps_a);
    Shader* sh_b = make_spy_shader(dev, "Test/ShaderB", 2, ps_b);
    Shader* sh_cut_a = make_spy_shader(dev, "Test/CutoutA", 3, ps_cut_a);
    Shader* sh_cut_b = make_spy_shader(dev, "Test/CutoutB", 4, ps_cut_b);
    Shader* sh_tr_a = make_spy_shader(dev, "Test/TransA", 5, ps_tr_a);
    Shader* sh_tr_b = make_spy_shader(dev, "Test/TransB", 6, ps_tr_b);

    auto make_mat = [](Shader* sh, int q) {
        auto* m = new Material();
        m->shader = sh;
        m->render_queue = q;
        return m;
    };
    Material* mat_a1 = make_mat(sh_a, 2000);
    Material* mat_a2 = make_mat(sh_a, 2000);
    Material* mat_b1 = make_mat(sh_b, 2000);
    Material* mat_cut_a = make_mat(sh_cut_a, 2450);
    Material* mat_cut_b = make_mat(sh_cut_b, 2450);
    Material* mat_tr_a = make_mat(sh_tr_a, 3000);
    Material* mat_tr_b = make_mat(sh_tr_b, 3000);

    Mesh* mesh1 = make_unit_tri_mesh();
    Mesh* mesh2 = make_unit_tri_mesh();

    auto spawn = [&](Material* mat, Mesh* mesh, float z) {
        auto* go = new GameObject();
        cleanup.gos.push_back(go);
        auto* tf = new Transform();
        tf->local_position = {0, 0, z};
        go->add_component(tf);
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        go->add_component(mf);
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat);
        go->add_component(mr);
        go->set_active_self(true);
    };

    // Opaque q=2000 at interleaved distances:
    //   z=2:  sh_b / mat_b1 / mesh1
    //   z=4:  sh_a / mat_a2 / mesh1
    //   z=6:  sh_a / mat_a1 / mesh2
    //   z=8:  sh_a / mat_a1 / mesh1
    //   z=10: sh_b / mat_b1 / mesh1
    spawn(mat_b1, mesh1, 2.0f);
    spawn(mat_a2, mesh1, 4.0f);
    spawn(mat_a1, mesh2, 6.0f);
    spawn(mat_a1, mesh1, 8.0f);
    spawn(mat_b1, mesh1, 10.0f);

    // AlphaTest q=2450: near has sh_cut_b (higher shader_id), far has sh_cut_a (lower shader_id).
    spawn(mat_cut_b, mesh1, 3.0f);
    spawn(mat_cut_a, mesh1, 9.0f);

    // Transparent q=3000: near has sh_tr_a, far has sh_tr_b -> far (z=12) MUST draw before near (z=1).
    spawn(mat_tr_a, mesh1, 1.0f);
    spawn(mat_tr_b, mesh1, 12.0f);

    // Disable 3D dynamic batching here so each individual mesh's sorted Z order is observable.
    detail::set_dynamic_batching_3d_for_test(0);

    // Run 1: TBDR OFF -> opaque q=2000 sorted strictly front-to-back (z = 2, 4, 6, 8, 10).
    detail::set_tbdr_opaque_sort_for_test(0);
    dev.drawn_ps.clear();
    dev.drawn_z.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.drawn_z.size(), size_t(9), "all 9 meshes submitted (TBDR OFF)");
    if (dev.drawn_z.size() == 9) {
        const float exp_off[9] = {2.0f, 4.0f, 6.0f, 8.0f, 10.0f, 3.0f, 9.0f, 12.0f, 1.0f};
        for (int i = 0; i < 9; ++i) expect_eq(dev.drawn_z[size_t(i)], exp_off[i], "TBDR OFF draw order");
    }

    // Run 2: TBDR ON ->
    //   q=2000 grouped by (shader, mat, mesh, dist):
    //     sh_a/mat_a1/mesh1 (z=8), sh_a/mat_a1/mesh2 (z=6), sh_a/mat_a2/mesh1 (z=4),
    //     sh_b/mat_b1/mesh1 (z=2), sh_b/mat_b1/mesh1 (z=10)
    //   q=2450 STILL front-to-back: z=3 (sh_cut_b), z=9 (sh_cut_a)
    //   q=3000 STILL back-to-front: z=12 (sh_tr_b), z=1 (sh_tr_a)
    detail::set_tbdr_opaque_sort_for_test(1);
    dev.drawn_ps.clear();
    dev.drawn_z.clear();
    render_camera_scene_components(cam);
    expect_eq(dev.drawn_z.size(), size_t(9), "all 9 meshes submitted (TBDR ON)");
    if (dev.drawn_z.size() == 9) {
        const float exp_on[9] = {8.0f, 6.0f, 4.0f, 2.0f, 10.0f, 3.0f, 9.0f, 12.0f, 1.0f};
        for (int i = 0; i < 9; ++i) expect_eq(dev.drawn_z[size_t(i)], exp_on[i], "TBDR ON draw order");
        // Verify sh_a (3 draws) and sh_b (2 draws) are contiguous (only 1 opaque shader switch instead of 2).
        expect(dev.drawn_ps[0] == ps_a.get() && dev.drawn_ps[1] == ps_a.get() && dev.drawn_ps[2] == ps_a.get(),
               "TBDR ON groups all ShaderA draws back-to-back");
        expect(dev.drawn_ps[3] == ps_b.get() && dev.drawn_ps[4] == ps_b.get(),
               "TBDR ON groups all ShaderB draws back-to-back");
    }
    detail::set_dynamic_batching_3d_for_test(-1);
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_ub_pack_cache();
    test_cross_uniform_layout_and_cache();
    test_tbdr_sort_keys();
    test_scene_cull_tbdr_end_to_end();
    if (radical::test::g_failures == 0) {
        std::printf("PASS: gxm_cross_uniform_tbdr_sort_test\n");
        return 0;
    }
    return 1;
}

#include <cstdio>
#include <cstring>

#include "gfx/gxm/gxm_draw_cache.h"
#include "gfx/gxm/gxm_secondary.h"
#include "gfx/gxm/gxm_vertex_key.h"
#include "gfx/winding.h"
#include "test_runner.h"

namespace {

using namespace radical::gfx;
using namespace radical::gfx::gxm;

int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)

void test_fp_fast_path_and_invalidation() {
    DrawStageCache cache;
    int ps1 = 1, ps2 = 2, vs1 = 3, vs2 = 4;
    BlendState raw_opaque{};
    BlendState raw_alpha{};
    raw_alpha.src = 5;
    raw_alpha.dst = 10;
    BlendState override_blend = raw_alpha;
    override_blend.write_mask = 15;

    const uint64_t k_opaque = pack_blend_key(raw_opaque);
    const uint64_t k_alpha = pack_blend_key(raw_alpha);
    CHECK(k_opaque != k_alpha);

    // Cold cache misses.
    CHECK(!cache.match_fp(&ps1, &vs1, k_opaque, 1));

    // Record (ps1, vs1, opaque, epoch=1) with an effective override blend.
    cache.record_fp(&ps1, &vs1, k_opaque, 1, override_blend);
    CHECK(cache.match_fp(&ps1, &vs1, k_opaque, 1));
    CHECK(pack_blend_key(cache.fp_effective_blend) == pack_blend_key(override_blend));

    // Any key component change must miss.
    CHECK(!cache.match_fp(&ps2, &vs1, k_opaque, 1));
    CHECK(!cache.match_fp(&ps1, &vs2, k_opaque, 1));
    CHECK(!cache.match_fp(&ps1, &vs1, k_alpha, 1));
    CHECK(!cache.match_fp(&ps1, &vs1, k_opaque, 2));  // fp_cache_epoch bump

    // Blend write_mask change must miss.
    BlendState mask_change = raw_opaque;
    mask_change.write_mask = 7;
    CHECK(!cache.match_fp(&ps1, &vs1, pack_blend_key(mask_change), 1));

    // Program release must invalidate matching PS or VS pointers (prevents address-reuse ABA).
    cache.on_program_released(&ps2);
    CHECK(cache.match_fp(&ps1, &vs1, k_opaque, 1));
    cache.on_program_released(&vs1);
    CHECK(!cache.match_fp(&ps1, &vs1, k_opaque, 1));

    cache.record_fp(&ps1, &vs1, k_opaque, 1, override_blend);
    cache.on_program_released(&ps1);
    CHECK(!cache.match_fp(&ps1, &vs1, k_opaque, 1));

    // reset_scene() (begin_scene / clear / scene_quad) must invalidate.
    cache.record_fp(&ps1, &vs1, k_opaque, 1, override_blend);
    cache.reset_scene();
    CHECK(!cache.match_fp(&ps1, &vs1, k_opaque, 1));
}

void test_texture_dirty_mask_and_invalidation() {
    DrawStageCache cache;
    int ps1 = 1, ps2 = 2, vs1 = 3;
    const uint32_t ps1_tex_mask = (1u << 0) | (1u << 2);
    const uint32_t ps1_smp_mask = (1u << 0) | (1u << 2);

    // Cold cache must miss.
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));

    // After binding ps1's textures, consecutive draws with ps1 skip the sampler loop.
    cache.mark_textures_clean(1, &ps1, ps1_tex_mask, ps1_smp_mask);
    CHECK(cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));

    // Binding an UNUSED texture/sampler slot (e.g., slot 5) must NOT dirty ps1.
    cache.on_texture_bound(1, 5);
    cache.on_sampler_bound(1, 5);
    CHECK(cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));

    // Binding a texture on the OTHER stage (VS=0) must NOT dirty PS=1.
    cache.on_texture_bound(0, 0);
    CHECK(cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));

    // Binding a USED texture slot (slot 2) MUST dirty ps1.
    cache.on_texture_bound(1, 2);
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));
    cache.mark_textures_clean(1, &ps1, ps1_tex_mask, ps1_smp_mask);
    CHECK(cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));

    // Binding a USED sampler slot (slot 0) MUST dirty ps1.
    cache.on_sampler_bound(1, 0);
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));
    cache.mark_textures_clean(1, &ps1, ps1_tex_mask, ps1_smp_mask);

    // Switching to another program ps2 must miss (different unit/slot layout possible).
    CHECK(!cache.textures_unchanged(1, &ps2, ps1_tex_mask, ps1_smp_mask));

    // A non-fast-eligible program calling clear_textures_program(1) must prevent stale ps1 reuse.
    cache.clear_textures_program(1);
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));

    // Texture update/rename/mipmap/forget calling invalidate_textures_stage(1) must miss.
    cache.mark_textures_clean(1, &ps1, ps1_tex_mask, ps1_smp_mask);
    cache.mark_textures_clean(0, &vs1, 1u << 0, 1u << 0);
    cache.invalidate_textures_stage(1);
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));
    CHECK(cache.textures_unchanged(0, &vs1, 1u << 0, 1u << 0));  // VS unaffected

    // Program release must invalidate matching stage pointer.
    cache.mark_textures_clean(1, &ps1, ps1_tex_mask, ps1_smp_mask);
    cache.on_program_released(&ps1);
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));
    CHECK(cache.textures_unchanged(0, &vs1, 1u << 0, 1u << 0));

    // reset_scene() must invalidate both stages.
    cache.mark_textures_clean(1, &ps1, ps1_tex_mask, ps1_smp_mask);
    cache.reset_scene();
    CHECK(!cache.textures_unchanged(0, &vs1, 1u << 0, 1u << 0));
    CHECK(!cache.textures_unchanged(1, &ps1, ps1_tex_mask, ps1_smp_mask));
}

void test_stencil_aware_raster_fast_path() {
    DrawStageCache cache;
    auto make_rkey = [](const PipelineState& st, Topology topo) -> uint32_t {
        return uint32_t(st.cull) | (uint32_t(st.ztest) << 8) | (uint32_t(uint8_t(topo)) << 16) |
               (uint32_t(st.front_ccw) << 20) | (uint32_t(st.zwrite) << 21) | (uint32_t(st.scissor) << 22) |
               (uint32_t(st.stencil.enabled) << 23);
    };

    PipelineState st{};
    uint32_t rk = make_rkey(st, Topology::Triangles);
    CHECK(!cache.match_raster(rk, 0, 0, st.stencil));

    // Non-stencil draw hits when state is identical (ignoring unused stencil fields when disabled).
    cache.record_raster(rk, 0, 0, st.stencil);
    CHECK(cache.match_raster(rk, 0, 0, st.stencil));
    PipelineState st_unused_ref = st;
    st_unused_ref.stencil.ref = 42;
    CHECK(cache.match_raster(make_rkey(st_unused_ref, Topology::Triangles), 0, 0, st_unused_ref.stencil));

    // Enabling stencil flips bit 23 -> MUST miss!
    PipelineState st_on = st;
    st_on.stencil.enabled = true;
    st_on.stencil.ref = 1;
    st_on.stencil.read_mask = 0xFF;
    st_on.stencil.write_mask = 0xFF;
    st_on.stencil.front = {3, 2, 0, 0};  // Equal, Replace
    st_on.stencil.back = st_on.stencil.front;
    uint32_t rk_on = make_rkey(st_on, Topology::Triangles);
    CHECK(!cache.match_raster(rk_on, 0, 0, st_on.stencil));

    // Recording stencil-enabled draw allows consecutive identical stencil draws to hit!
    cache.record_raster(rk_on, 0, 0, st_on.stencil);
    CHECK(cache.match_raster(rk_on, 0, 0, st_on.stencil));

    // Any stencil field mutation MUST miss.
    auto check_stencil_mut = [&](auto mut) {
        PipelineState m = st_on;
        mut(m.stencil);
        CHECK(!cache.match_raster(make_rkey(m, Topology::Triangles), 0, 0, m.stencil));
    };
    check_stencil_mut([](StencilState& s) { s.ref = 2; });
    check_stencil_mut([](StencilState& s) { s.read_mask = 0x7F; });
    check_stencil_mut([](StencilState& s) { s.write_mask = 0x0F; });
    check_stencil_mut([](StencilState& s) { s.front.comp = 4; });
    check_stencil_mut([](StencilState& s) { s.front.pass = 1; });
    check_stencil_mut([](StencilState& s) { s.front.fail = 2; });
    check_stencil_mut([](StencilState& s) { s.front.zfail = 3; });
    check_stencil_mut([](StencilState& s) { s.back.comp = 5; });
    check_stencil_mut([](StencilState& s) { s.back.pass = 6; });
    check_stencil_mut([](StencilState& s) { s.back.fail = 7; });
    check_stencil_mut([](StencilState& s) { s.back.zfail = 1; });

    // Any raster field mutation (front_ccw, zwrite, scissor, bias) MUST miss even with identical stencil.
    PipelineState m_ccw = st_on;
    m_ccw.front_ccw = true;
    CHECK(!cache.match_raster(make_rkey(m_ccw, Topology::Triangles), 0, 0, m_ccw.stencil));
    CHECK(!cache.match_raster(rk_on, 0x3f800000u, 0, st_on.stencil));
    CHECK(!cache.match_raster(rk_on, 0, 0x3f800000u, st_on.stencil));

    // Disabling stencil flips bit 23 back to 0 -> MUST miss so set_stencil() resets hardware!
    CHECK(!cache.match_raster(rk, 0, 0, st.stencil));

    // reset_scene() invalidates stencil-enabled raster cache.
    cache.reset_scene();
    CHECK(!cache.match_raster(rk_on, 0, 0, st_on.stencil));
}

void test_vp_fast_path_and_vertex_program_cache() {
    struct FakeVp { int id; };
    VertexProgramCache<FakeVp> vpc;
    DrawStageCache cache;
    int vs1 = 1, vs2 = 2;
    FakeVp vp1{10}, vp2{20}, vp3{30};

    VertexAttrib a1[2] = {
        {Semantic::Position, 0, AttribFormat::Float32, 3, 0, 0},
        {Semantic::TexCoord, 0, AttribFormat::Float32, 2, 1, 0},
    };
    VertexAttrib a2[3] = {
        {Semantic::Position, 0, AttribFormat::Float32, 3, 0, 0},
        {Semantic::Normal, 0, AttribFormat::Float32, 3, 1, 0},
        {Semantic::TexCoord, 0, AttribFormat::Float32, 2, 2, 0},
    };
    DrawCall c1{};
    c1.attribs = a1;
    c1.attrib_count = 2;
    c1.stream_count = 2;
    c1.streams[0].stride = 12;
    c1.streams[1].stride = 8;

    DrawCall c2{};
    c2.attribs = a2;
    c2.attrib_count = 3;
    c2.stream_count = 3;
    c2.streams[0].stride = 12;
    c2.streams[1].stride = 12;
    c2.streams[2].stride = 8;

    const uint8_t so1[2] = {0, 1};
    const uint8_t so2[3] = {0, 1, 2};
    const uint32_t ver0 = vpc.version;
    const auto* e1 = vpc.remember(c1, false, false, &vp1, so1, 2);
    CHECK(e1 != nullptr && e1->vp == &vp1 && vpc.version == ver0 + 1);
    const auto* e2 = vpc.remember(c2, false, false, &vp2, so2, 3);
    CHECK(e2 != nullptr && e2->vp == &vp2 && vpc.version == ver0 + 2);

    // Multi-entry scan hit (c1 is not MRU; c2 is MRU) promotes c1 cleanly.
    CHECK(vpc.find(c2, false, false) == e2);
    CHECK(vpc.find(c1, false, false) == e1);
    // Wide index or identity_skin flips header -> must miss!
    CHECK(vpc.find(c1, true, false) == nullptr);
    CHECK(vpc.find(c1, false, true) == nullptr);
    // Stream stride mutation -> must miss!
    DrawCall c1_stride = c1;
    c1_stride.streams[0].stride = 16;
    CHECK(vpc.find(c1_stride, false, false) == nullptr);
    // Attrib offset mutation -> must miss!
    VertexAttrib a1_off[2] = {a1[0], a1[1]};
    a1_off[1].offset = 4;
    DrawCall c1_off = c1;
    c1_off.attribs = a1_off;
    CHECK(vpc.find(c1_off, false, false) == nullptr);

    // DrawStageCache VP entry tracking & invalidation.
    CHECK(cache.bound_vp_entry(&vs1, vpc.version) == nullptr);
    cache.record_vp(&vs1, e1, vpc.version);
    CHECK(cache.bound_vp_entry(&vs1, vpc.version) == e1);
    CHECK(cache.bound_vp_entry(&vs2, vpc.version) == nullptr);
    CHECK(cache.bound_vp_entry(&vs1, vpc.version + 1) == nullptr);  // version bump invalidates

    // Remembering another entry bumps vpc.version, invalidating stale bound_vp_entry!
    const auto* e3 = vpc.remember(c1, true, false, &vp3, so1, 2);
    CHECK(e3 != nullptr && cache.bound_vp_entry(&vs1, vpc.version) == nullptr);

    cache.record_vp(&vs1, e3, vpc.version);
    cache.on_program_released(&vs2);
    CHECK(cache.bound_vp_entry(&vs1, vpc.version) == e3);
    cache.on_program_released(&vs1);
    CHECK(cache.bound_vp_entry(&vs1, vpc.version) == nullptr);

    cache.record_vp(&vs1, e3, vpc.version);
    cache.reset_scene();
    CHECK(cache.bound_vp_entry(&vs1, vpc.version) == nullptr);
}

void test_tex_layout_sig_and_effective_sampler_key() {
    struct FakeSampler { unsigned unit; int slot; int sampler_slot; };

    // Order-independent exact signature for <= 4 samplers.
    const FakeSampler s_a[2] = {{1, 2, 2}, {0, 0, 0}};
    const FakeSampler s_b[2] = {{0, 0, 0}, {1, 2, 2}};
    const FakeSampler s_diff_slot[2] = {{0, 0, 0}, {1, 3, 2}};
    const FakeSampler s_diff_unit[2] = {{0, 0, 0}, {2, 2, 2}};
    const FakeSampler s_dup_unit[2] = {{0, 0, 0}, {0, 1, 1}};
    const FakeSampler s_five[5] = {{0, 0, 0}, {1, 1, 1}, {2, 2, 2}, {3, 3, 3}, {4, 4, 4}};

    const uint64_t sig_a = pack_tex_layout_sig(s_a, 2);
    const uint64_t sig_b = pack_tex_layout_sig(s_b, 2);
    CHECK(sig_a != 0 && sig_a == sig_b);
    CHECK(pack_tex_layout_sig(s_diff_slot, 2) != sig_a);
    CHECK(pack_tex_layout_sig(s_diff_unit, 2) != sig_a);
    CHECK(pack_tex_layout_sig(s_dup_unit, 2) == 0);
    CHECK(pack_tex_layout_sig(s_five, 5) == 0);
    CHECK(pack_tex_layout_sig(s_a, 0) == 0);

    // Cross-program texture fast-skip via matching layout signature.
    DrawStageCache cache;
    int ps1 = 1, ps2 = 2, ps3 = 3;
    const uint32_t mask = (1u << 0) | (1u << 2);
    CHECK(!cache.textures_unchanged_sig(1, &ps1, sig_a, mask, mask));
    cache.mark_textures_clean(1, &ps1, mask, mask, sig_a);
    // Different program ps2 with IDENTICAL layout sig skips when slots 0 & 2 are clean!
    CHECK(cache.textures_unchanged_sig(1, &ps2, sig_b, mask, mask));
    // Different layout sig MUST miss!
    CHECK(!cache.textures_unchanged_sig(1, &ps3, pack_tex_layout_sig(s_diff_slot, 2), mask, mask));
    // Sig == 0 (e.g. >4 samplers) only matches exact program pointer, never cross-program!
    CHECK(!cache.textures_unchanged_sig(1, &ps3, 0, mask, mask));
    // Dirtying a used slot invalidates cross-program hit.
    cache.on_texture_bound(1, 2);
    CHECK(!cache.textures_unchanged_sig(1, &ps2, sig_b, mask, mask));
    cache.mark_textures_clean(1, &ps2, mask, mask, sig_b);
    CHECK(cache.textures_unchanged_sig(1, &ps1, sig_a, mask, mask));
    // clear_textures_program / invalidate_textures_stage / reset_scene clear tex_sig too.
    cache.clear_textures_program(1);
    CHECK(!cache.textures_unchanged_sig(1, &ps1, sig_a, mask, mask));
    cache.mark_textures_clean(1, &ps1, mask, mask, sig_a);
    cache.invalidate_textures_stage(1);
    CHECK(!cache.textures_unchanged_sig(1, &ps2, sig_b, mask, mask));
    cache.mark_textures_clean(1, &ps1, mask, mask, sig_a);
    cache.reset_scene();
    CHECK(!cache.textures_unchanged_sig(1, &ps2, sig_b, mask, mask));

    // Effective GXM sampler key normalization.
    auto pack_s = [](Filter f, Wrap u, Wrap v) -> uint32_t {
        return uint32_t(f) | (uint32_t(u) << 8) | (uint32_t(v) << 16);
    };
    // 1-mip texture: Trilinear == Bilinear == CompareBilinear.
    CHECK(effective_gxm_sampler_key(pack_s(Filter::Trilinear, Wrap::Repeat, Wrap::Repeat), false, true, false) ==
          effective_gxm_sampler_key(pack_s(Filter::Bilinear, Wrap::Repeat, Wrap::Repeat), false, true, false));
    CHECK(effective_gxm_sampler_key(pack_s(Filter::CompareBilinear, Wrap::Clamp, Wrap::Clamp), false, true, false) ==
          effective_gxm_sampler_key(pack_s(Filter::Bilinear, Wrap::Clamp, Wrap::Clamp), false, true, false));
    // Mipmapped texture: Trilinear != Bilinear.
    CHECK(effective_gxm_sampler_key(pack_s(Filter::Trilinear, Wrap::Repeat, Wrap::Repeat), false, true, true) !=
          effective_gxm_sampler_key(pack_s(Filter::Bilinear, Wrap::Repeat, Wrap::Repeat), false, true, true));
    // Non-wrapping texture: Repeat == Clamp == Mirror.
    CHECK(effective_gxm_sampler_key(pack_s(Filter::Bilinear, Wrap::Repeat, Wrap::Mirror), false, false, false) ==
          effective_gxm_sampler_key(pack_s(Filter::Bilinear, Wrap::Clamp, Wrap::Clamp), false, false, false));
    // Paletted/depth (force_point=true, 1 mip): Bilinear == Point.
    CHECK(effective_gxm_sampler_key(pack_s(Filter::Bilinear, Wrap::Clamp, Wrap::Clamp), true, false, false) ==
          effective_gxm_sampler_key(pack_s(Filter::Point, Wrap::Clamp, Wrap::Clamp), true, false, false));
}

void test_secondary_upload_cross_program_camera_cache() {
    struct FakeSlot {
        std::vector<uint8_t> buf;
        uint64_t cache_key = 1;
        const uint8_t* data() const { return buf.data(); }
        size_t size() const { return buf.size(); }
    };
    FakeSlot slots[4];
    slots[1].buf.assign(64, 0x11);
    slots[1].cache_key = 100;
    slots[2].buf.assign(64, 0x22);
    slots[2].cache_key = 200;

    std::vector<CameraCopy> plan_a = {{1, 0, 0, 64}};
    std::vector<CameraCopy> plan_b = {{1, 0, 0, 64}};  // identical to plan_a on different program
    std::vector<CameraCopy> plan_c = {{2, 0, 0, 64}};  // same dst span, different source slot!

    SecondaryUpload up;
    int dummy_addr = 42;
    up.camera(10, 64, plan_a, slots);
    CHECK(up.bytes.size() == 64 && up.bytes[0] == 0x11 && up.address == nullptr);
    up.address = &dummy_addr;
    up.epoch = 5;

    // Switching to program 20 with identical CameraCopy plan preserves address (no upload!).
    up.camera(20, 64, plan_b, slots);
    CHECK(up.address == &dummy_addr && up.is_verified_program(20));

    // Switching back to program 10 hits verified_progs directly and preserves address.
    up.camera(10, 64, plan_a, slots);
    CHECK(up.address == &dummy_addr);

    // Mutating slot 1 key & bytes invalidates address and updates bytes.
    slots[1].buf.assign(64, 0x33);
    slots[1].cache_key = 101;
    up.camera(20, 64, plan_b, slots);
    CHECK(up.address == nullptr && up.bytes[0] == 0x33);
    up.address = &dummy_addr;

    // Switching to program 30 reading from DIFFERENT slot 2 invalidates verified_progs & updates bytes.
    up.camera(30, 64, plan_c, slots);
    CHECK(up.address == nullptr && up.bytes[0] == 0x22 && !up.is_verified_program(10) && up.is_verified_program(30));

    // Explicit assign() clears verified_progs.
    const uint8_t raw[16] = {9};
    up.assign(raw, sizeof raw);
    CHECK(up.verified_count == 0 && up.camera_program == 0);

    // > kMaxInlineSources (5 distinct constant slots) must fall back cleanly to exact byte comparison
    // and never silently skip mutations on the 5th+ slot.
    FakeSlot many[6];
    for (int i = 0; i < 6; ++i) {
        many[i].buf.assign(16, uint8_t(0x10 + i));
        many[i].cache_key = uint64_t(100 + i);
    }
    std::vector<CameraCopy> plan_5 = {
        {0, 0, 0, 16}, {1, 0, 16, 16}, {2, 0, 32, 16}, {3, 0, 48, 16}, {4, 0, 64, 16},
    };
    up.camera(40, 80, plan_5, many);
    CHECK(up.sources.overflowed && up.bytes.size() == 80 && up.bytes[64] == 0x14 && up.address == nullptr);
    up.address = &dummy_addr;
    // Unchanged bytes on all 5 slots preserve address cleanly.
    up.camera(40, 80, plan_5, many);
    CHECK(up.address == &dummy_addr);
    // Mutating ONLY the 5th (overflowed) slot must invalidate address and copy the new bytes.
    many[4].buf.assign(16, 0x99);
    many[4].cache_key = 999;
    up.camera(40, 80, plan_5, many);
    CHECK(up.address == nullptr && up.bytes[64] == 0x99);
}

}  // namespace

void test_rigid_vs_selection() {
    struct FakeProg : Program {
        int id = 0;
        std::unique_ptr<Program> rigid_vs;
        explicit FakeProg(int i) : id(i) {}
    };

    FakeProg skinned(1);
    skinned.rigid_vs = std::make_unique<FakeProg>(2);
    auto* rigid_ptr = static_cast<FakeProg*>(skinned.rigid_vs.get());

    // Rigid draw (no uniform buffers) -> picks rigid companion VS.
    DrawCall dc{};
    CHECK(!draw_has_vertex_skin_buffer(dc));
    CHECK(select_draw_vertex_program(&skinned, dc) == rigid_ptr);

    // Non-skin UBs (Vertex slot 1 u_PerCamera, Fragment slot 0) -> still picks rigid companion VS.
    UniformBufferBinding frag_ub{};
    frag_ub.stage = Stage::Fragment;
    frag_ub.slot = 0;
    UniformBufferBinding cam_ub{};
    cam_ub.stage = Stage::Vertex;
    cam_ub.slot = 1;
    cam_ub.next = &frag_ub;
    dc.uniform_buffers = &cam_ub;
    CHECK(!draw_has_vertex_skin_buffer(dc));
    CHECK(select_draw_vertex_program(&skinned, dc) == rigid_ptr);

    // GPU-skinned draw (Vertex slot 0 anywhere in chain) -> keeps skinned VS.
    UniformBufferBinding skin_ub{};
    skin_ub.stage = Stage::Vertex;
    skin_ub.slot = 0;
    frag_ub.next = &skin_ub;
    CHECK(draw_has_vertex_skin_buffer(dc));
    CHECK(select_draw_vertex_program(&skinned, dc) == &skinned);

    // GPU-skinned draw with Vertex slot 0 at head of chain -> keeps skinned VS.
    skin_ub.next = nullptr;
    dc.uniform_buffers = &skin_ub;
    CHECK(draw_has_vertex_skin_buffer(dc));
    CHECK(select_draw_vertex_program(&skinned, dc) == &skinned);

    // Program with no rigid companion -> keeps original VS on both rigid and skinned draws.
    FakeProg plain(3);
    dc.uniform_buffers = nullptr;
    CHECK(select_draw_vertex_program(&plain, dc) == &plain);
    CHECK(select_draw_vertex_program<FakeProg>(nullptr, dc) == nullptr);
}

void test_invert_culling_effective_winding_and_raster_key() {
    auto make_gxm_rkey = [](const PipelineState& st, Topology topo) -> uint32_t {
        const bool front_ccw = effective_front_ccw(st.front_ccw);
        const uint32_t eff_ccw = (st.cull != 0 || st.stencil.enabled) ? uint32_t(front_ccw) : 0u;
        return uint32_t(st.cull) | (uint32_t(st.ztest) << 8) | (uint32_t(uint8_t(topo)) << 16) |
               (eff_ccw << 20) | (uint32_t(st.zwrite) << 21) | (uint32_t(st.scissor) << 22) |
               (uint32_t(st.stencil.enabled) << 23);
    };

    invert_culling = false;
    CHECK(!effective_front_ccw(false) && effective_front_ccw(true));
    invert_culling = true;
    CHECK(effective_front_ccw(false) && !effective_front_ccw(true));
    invert_culling = false;

    // Culled draw: flipping GL.invertCulling must miss DrawStageCache::match_raster.
    DrawStageCache cache;
    PipelineState culled{};
    culled.cull = 2;
    culled.front_ccw = false;
    const uint32_t rk_normal = make_gxm_rkey(culled, Topology::Triangles);
    cache.record_raster(rk_normal, 0, 0, culled.stencil);
    CHECK(cache.match_raster(rk_normal, 0, 0, culled.stencil));

    invert_culling = true;
    const uint32_t rk_inverted = make_gxm_rkey(culled, Topology::Triangles);
    CHECK(rk_inverted != rk_normal);
    CHECK(!cache.match_raster(rk_inverted, 0, 0, culled.stencil));
    cache.record_raster(rk_inverted, 0, 0, culled.stencil);
    CHECK(cache.match_raster(rk_inverted, 0, 0, culled.stencil));

    // Stencil-enabled unculled draw: flipping GL.invertCulling must also miss match_raster.
    PipelineState stenciled{};
    stenciled.cull = 0;
    stenciled.front_ccw = false;
    stenciled.stencil.enabled = true;
    stenciled.stencil.front = {3, 2, 0, 0};
    stenciled.stencil.back = {8, 0, 0, 0};
    invert_culling = false;
    const uint32_t rk_st_normal = make_gxm_rkey(stenciled, Topology::Triangles);
    cache.record_raster(rk_st_normal, 0, 0, stenciled.stencil);
    invert_culling = true;
    const uint32_t rk_st_inverted = make_gxm_rkey(stenciled, Topology::Triangles);
    CHECK(rk_st_inverted != rk_st_normal);
    CHECK(!cache.match_raster(rk_st_inverted, 0, 0, stenciled.stencil));

    // Unculled, non-stencil draw: winding has no hardware effect, so invert_culling keeps the same key.
    PipelineState unculled{};
    unculled.cull = 0;
    unculled.front_ccw = false;
    invert_culling = false;
    const uint32_t rk_u0 = make_gxm_rkey(unculled, Topology::Triangles);
    invert_culling = true;
    const uint32_t rk_u1 = make_gxm_rkey(unculled, Topology::Triangles);
    CHECK(rk_u0 == rk_u1);

    invert_culling = false;
}

RADICAL_TEST_MAIN() {
    test_rigid_vs_selection();
    test_invert_culling_effective_winding_and_raster_key();
    test_fp_fast_path_and_invalidation();
    test_texture_dirty_mask_and_invalidation();
    test_stencil_aware_raster_fast_path();
    test_vp_fast_path_and_vertex_program_cache();
    test_tex_layout_sig_and_effective_sampler_key();
    test_secondary_upload_cross_program_camera_cache();
    if (g_failures != 0) {
        std::fprintf(stderr, "gxm_draw_cache_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gxm_draw_cache_test: PASS\n");
    return 0;
}

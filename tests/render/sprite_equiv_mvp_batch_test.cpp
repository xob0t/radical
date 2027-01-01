// Unit tests for:
// 1. Exact Material equivalence (`materials_draw_equivalent`) and dynamic sprite batching of cloned materials
//    (keeping StaticSpriteBatchCache restricted to pointer-identical materials);
// 2. Generic `glstate_matrix_mvp` / `unity_MatrixMVP` canonical DXBC scanning, `programs_cpu_transform_flags`,
//    and SpriteRenderer extended CPU-transform batching;
// 3. `Matrix4::inverse()` affine/2D/diagonal fast paths and `Matrix4::mul_affine()` exact numerical parity.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "player/player.h"
#include "render/camera.h"
#include "render/dxbc_scan.h"
#include "render/geometry_pool.h"
#include "render/lighting.h"
#include "render/material.h"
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
using namespace radical::render;
using radical::test::expect;
using radical::test::expect_eq;
using radical::test::expect_near;

struct TestBuffer final : gfx::Buffer {
    std::vector<uint8_t> data;
};

struct TestDevice final : gfx::Device {
    int draw_calls = 0;
    uint32_t last_index_count = 0;
    std::vector<uint8_t> last_vs_cb0;
    std::vector<gfx::ProgramInput> next_vs_inputs;

    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind kind, size_t size, const void* data,
                                               gfx::BufferUsage usage) override {
        auto b = std::make_unique<TestBuffer>();
        b->kind = kind;
        b->usage = usage;
        b->size = (std::max<size_t>(size, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && size) std::memcpy(b->data.data(), data, size);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t size) override {
        if (!buf || !data || !size || size > buf->size) return false;
        std::memcpy(static_cast<TestBuffer*>(buf)->data.data(), data, size);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t offset, const void* data, size_t size) override {
        if (!buf || !data || !size || offset >= buf->size || size > buf->size - offset) return false;
        std::memcpy(static_cast<TestBuffer*>(buf)->data.data() + offset, data, size);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage stage, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = stage;
        if (stage == gfx::Stage::Vertex && !next_vs_inputs.empty()) p->inputs = next_vs_inputs;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 64; h = 64; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage stage, int slot, const void* data, size_t size) override {
        if (stage == gfx::Stage::Vertex && slot == 0 && data && size) {
            const auto* bytes = static_cast<const uint8_t*>(data);
            last_vs_cb0.assign(bytes, bytes + size);
        }
    }
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall& c) override {
        ++draw_calls;
        last_index_count = c.index_count;
    }
    void backbuffer_size(int& w, int& h) const override { w = 64; h = 64; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

Texture2D* make_1x1_tex(uint8_t r) {
    auto* t = new Texture2D();
    t->width = 1;
    t->height = 1;
    t->texture_format = 4;
    t->pixels = {r, 255, 255, 255};
    t->dirty = true;
    return t;
}

Sprite* make_quad_sprite(Texture2D* tex) {
    auto* sp = new Sprite();
    sp->texture = tex;
    sp->positions = {{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.5f, 0.5f, 0.0f}, {-0.5f, 0.5f, 0.0f}};
    sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    sp->recompute_bounds();
    return sp;
}

Material* clone_material(const Material* src) {
    auto* m = new Material();
    m->shader = src->shader;
    m->props = src->props;
    m->keywords = src->keywords;
    m->render_queue = src->render_queue;
    m->name = src->name + " (Instance)";
    m->touch_keywords();
    return m;
}

struct DxbcAsm {
    std::vector<uint32_t> code;
    static uint32_t swz(int x, int y, int z, int w) { return uint32_t(x | (y << 2) | (z << 4) | (w << 6)); }
    static std::vector<uint32_t> dst(uint32_t type, uint32_t reg, uint32_t mask = 0xf) {
        return {2u | (0u << 2) | (mask << 4) | (type << 12) | (1u << 20), reg};
    }
    static std::vector<uint32_t> src(uint32_t type, uint32_t reg, uint32_t s = 0xE4) {
        return {2u | (1u << 2) | (s << 4) | (type << 12) | (1u << 20), reg};
    }
    static std::vector<uint32_t> cb(uint32_t slot, uint32_t reg, uint32_t s = 0xE4) {
        return {2u | (1u << 2) | (s << 4) | (8u << 12) | (2u << 20), slot, reg};
    }
    void op(uint32_t opcode, std::initializer_list<std::vector<uint32_t>> operands) {
        std::vector<uint32_t> body;
        for (auto& o : operands) body.insert(body.end(), o.begin(), o.end());
        code.push_back(opcode | (uint32_t(body.size() + 1) << 24));
        code.insert(code.end(), body.begin(), body.end());
    }
    std::vector<uint8_t> dxbc() const {
        std::vector<uint32_t> shdr = {(1u << 16) | (4u << 4), uint32_t(code.size() + 3)};
        shdr.insert(shdr.end(), code.begin(), code.end());
        shdr.push_back(62u | (1u << 24));  // ret
        uint32_t chunk = uint32_t(shdr.size() * 4), total = 36 + 8 + chunk;
        std::vector<uint8_t> out(total, 0);
        std::memcpy(out.data(), "DXBC", 4);
        uint32_t hdr[4] = {1, total, 1, 36};
        std::memcpy(&out[20], hdr, 16);
        std::memcpy(&out[36], "SHDR", 4);
        std::memcpy(&out[40], &chunk, 4);
        std::memcpy(&out[44], shdr.data(), chunk);
        return out;
    }
};

// Naive reference general 4x4 cofactor inverse (matching pre-optimization Matrix4::inverse).
Matrix4 reference_cofactor_inverse(const Matrix4& mat) {
    const float* a = mat.m;
    float inv[16];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] + a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] - a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] + a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] - a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] - a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] + a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] - a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] + a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] + a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] - a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] + a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] - a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] - a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] + a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] - a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] + a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    float det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (det == 0.0f) return Matrix4::identity();
    det = 1.0f / det;
    Matrix4 o{};
    for (int i = 0; i < 16; ++i) o.m[i] = inv[i] * det;
    return o;
}

void expect_mat_near(const Matrix4& a, const Matrix4& b, float tol, const char* label) {
    bool ok = true;
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(a.m[i]) || !std::isfinite(b.m[i]) || std::fabs(a.m[i] - b.m[i]) > tol) {
            ok = false;
            break;
        }
    }
    expect(ok, label);
}

void test_materials_draw_equivalent() {
    auto* sh1 = new Shader();
    auto* sh2 = new Shader();
    auto* tex1 = make_1x1_tex(100);
    auto* tex2 = make_1x1_tex(200);

    const int32_t kFloat = property_id("_TestFloat");
    const int32_t kColor = property_id("_Color");
    const int32_t kTex = property_id("_MainTex");
    const int32_t kMat = property_id("_TestMat");
    const int32_t kArr = property_id("_TestArr");
    const int32_t kExtra = property_id("_ExtraProp");

    auto* a = new Material();
    a->shader = sh1;
    a->render_queue = 3000;
    a->keywords = {"PIXELSNAP_ON", "ETC1_EXTERNAL_ALPHA"};
    a->touch_keywords();
    a->props.set_float(kFloat, 0.75f);
    const float col[4] = {0.2f, 0.4f, 0.6f, 0.8f};
    a->props.set_vector(kColor, col);
    a->props.set_texture(kTex, tex1);
    const float st[4] = {2.0f, 3.0f, 0.25f, 0.5f};
    a->props.set_texture_st(kTex, st);
    const Matrix4 mval = Matrix4::trs({1, 2, 3}, {0, 0, 0, 1}, {2, 2, 2});
    a->props.set_matrix(kMat, mval.m);
    const float arr[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    a->props.set_array(kArr, arr, 4);

    Material* b = clone_material(a);

    // Null, self, and exact clone checks.
    expect(!materials_draw_equivalent(nullptr, nullptr), "mat_equiv: nullptr vs nullptr -> false");
    expect(!materials_draw_equivalent(a, nullptr), "mat_equiv: live vs nullptr -> false");
    expect(materials_draw_equivalent(a, a), "mat_equiv: self pointer -> true");
    expect(materials_draw_equivalent(a, b), "mat_equiv: identical clone -> true");

    // Warm compute_crc caches on both, then mutate every single dimension and verify immediate invalidation.
    (void)a->compute_crc();
    (void)b->compute_crc();
    expect(materials_draw_equivalent(a, b), "mat_equiv: warm cached clone -> true");

    // Float mismatch + restore.
    b->props.set_float(kFloat, 0.5f);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing float -> false (cache invalidated)");
    b->props.set_float(kFloat, 0.75f);
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored float -> true");

    // Vector/Color mismatch + restore.
    const float col2[4] = {0.2f, 0.4f, 0.6f, 0.9f};
    b->props.set_vector(kColor, col2);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing color/vector -> false");
    b->props.set_vector(kColor, col);
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored color/vector -> true");

    // Texture pointer mismatch + restore.
    b->props.set_texture(kTex, tex2);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing texture pointer -> false");
    b->props.set_texture(kTex, tex1);
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored texture pointer -> true");

    // Texture ST mismatch + restore.
    const float st2[4] = {2.0f, 3.0f, 0.25f, 0.75f};
    b->props.set_texture_st(kTex, st2);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing texture ST -> false");
    b->props.set_texture_st(kTex, st);
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored texture ST -> true");

    // Matrix mismatch + restore.
    Matrix4 mval2 = mval;
    mval2.m[12] = 99.0f;
    b->props.set_matrix(kMat, mval2.m);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing matrix -> false");
    b->props.set_matrix(kMat, mval.m);
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored matrix -> true");

    // Array mismatch (value & length) + restore.
    const float arr2[4] = {1.0f, 2.0f, 3.0f, 5.0f};
    b->props.set_array(kArr, arr2, 4);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing array element -> false");
    b->props.set_array(kArr, arr, 3);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing array length -> false");
    b->props.set_array(kArr, arr, 4);
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored array -> true");

    // Extra property count mismatch + restore.
    b->props.set_float(kExtra, 0.0f);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing property count -> false");
    b->props.erase(kExtra);
    expect(materials_draw_equivalent(a, b), "mat_equiv: erased extra property -> true");

    // Keyword count, content (even without touch_keywords), and order mismatch + restore.
    b->keywords.push_back("EXTRA_KW");
    b->touch_keywords();
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing keyword count -> false");
    b->keywords.pop_back();
    b->keywords[1] = "OTHER_KW";  // intentionally omit touch_keywords() to prove exact check catches it
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing keyword content -> false");
    b->keywords = {"ETC1_EXTERNAL_ALPHA", "PIXELSNAP_ON"};
    b->touch_keywords();
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing keyword order -> false");
    b->keywords = a->keywords;
    b->touch_keywords();
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored keywords -> true");

    // Render queue mismatch + restore.
    b->render_queue = 3001;
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing render_queue -> false");
    b->render_queue = -1;
    expect(!materials_draw_equivalent(a, b), "mat_equiv: default (-1) vs explicit render_queue -> false");
    b->render_queue = 3000;
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored render_queue -> true");

    // Shader mismatch + restore.
    b->shader = sh2;
    expect(!materials_draw_equivalent(a, b), "mat_equiv: differing shader -> false");
    b->shader = sh1;
    expect(materials_draw_equivalent(a, b), "mat_equiv: restored shader -> true");

    // Destroyed material check.
    retire_object(b);
    expect(!materials_draw_equivalent(a, b), "mat_equiv: destroyed material -> false");

    retire_object(a);
    retire_object(tex1);
    retire_object(tex2);
    retire_object(sh1);
    retire_object(sh2);
    flush_graveyard();
}

void test_mvp_dxbc_and_flags(TestDevice& dev) {
    constexpr uint32_t kAdd = 0, kDp4 = 17, kEndIf = 21, kIf = 31, kMad = 50, kMov = 54, kMul = 56;
    const uint32_t rep_x = DxbcAsm::swz(0, 0, 0, 0);
    const uint32_t rep_y = DxbcAsm::swz(1, 1, 1, 1);
    const uint32_t rep_z = DxbcAsm::swz(2, 2, 2, 2);
    const uint32_t rep_w = DxbcAsm::swz(3, 3, 3, 3);

    // 1. Canonical glstate_matrix_mvp writing directly to o0 (kOutput = 2) with mad v0.w and with add cb[3].
    {
        DxbcAsm a;
        a.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, rep_y), DxbcAsm::cb(1, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(1, 0, rep_x), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(2, 0), DxbcAsm::cb(1, 3), DxbcAsm::src(1, 0, rep_w), DxbcAsm::src(0, 0)});
        a.op(kMov, {DxbcAsm::dst(2, 1, 0x3), DxbcAsm::src(1, 2, DxbcAsm::swz(0, 1, 0, 0))});
        auto blob = a.dxbc();
        uint8_t ord[3] = {9, 9, 9};
        expect(canonical_object_transform(blob.data(), blob.size(), 0, 1, 0, ord),
               "mvp_dxbc: canonical glstate_matrix_mvp (mad -> o0) accepted");
        expect(ord[0] == 1 && ord[1] == 0 && ord[2] == 2, "mvp_dxbc: order (y,x,z) extracted");

        DxbcAsm b;
        b.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, rep_x), DxbcAsm::cb(1, 0)});
        b.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 1), DxbcAsm::src(1, 0, rep_y), DxbcAsm::src(0, 0)});
        b.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        b.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
        auto blob_b = b.dxbc();
        expect(canonical_object_transform(blob_b.data(), blob_b.size(), 0, 1, 0, ord),
               "mvp_dxbc: canonical glstate_matrix_mvp (add -> o0) accepted");
        expect(ord[0] == 0 && ord[1] == 1 && ord[2] == 2, "mvp_dxbc: order (x,y,z) extracted");
    }

    // 2. Canonical glstate_matrix_mvp writing to r0 followed by PIXELSNAP_ON-like _ScreenParams math.
    {
        DxbcAsm a;
        a.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, rep_y), DxbcAsm::cb(1, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(1, 0, rep_x), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 3), DxbcAsm::src(1, 0, rep_w), DxbcAsm::src(0, 0)});
        // Post-MVP clip-space math reading r0 and _ScreenParams (cb0[0]).
        a.op(kMul, {DxbcAsm::dst(0, 1, 0x3), DxbcAsm::src(0, 0, DxbcAsm::swz(0, 1, 0, 0)),
                    DxbcAsm::cb(0, 0, DxbcAsm::swz(0, 1, 0, 0))});
        a.op(kMov, {DxbcAsm::dst(2, 0, 0x3), DxbcAsm::src(0, 1, DxbcAsm::swz(0, 1, 0, 0))});
        a.op(kMov, {DxbcAsm::dst(2, 0, 0xc), DxbcAsm::src(0, 0)});
        auto blob = a.dxbc();
        expect(canonical_object_transform(blob.data(), blob.size(), 0, 1, 0),
               "mvp_dxbc: canonical glstate_matrix_mvp into r0 + clip-space pixel snap accepted");
    }

    // 3. Rejections when writing to o0: partial sum read afterwards (mov or dp4), or control flow present.
    {
        DxbcAsm leak;
        leak.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, rep_y), DxbcAsm::cb(1, 1)});
        leak.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(1, 0, rep_x), DxbcAsm::src(0, 0)});
        leak.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        leak.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
        leak.op(kMov, {DxbcAsm::dst(2, 1), DxbcAsm::src(0, 0)});  // reads partial sum!
        auto b_leak = leak.dxbc();
        expect(!canonical_object_transform(b_leak.data(), b_leak.size(), 0, 1, 0),
               "mvp_dxbc: rejects partial sum leaked via mov after add -> o0");

        DxbcAsm dp4_leak;
        dp4_leak.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, rep_y), DxbcAsm::cb(1, 1)});
        dp4_leak.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(1, 0, rep_x), DxbcAsm::src(0, 0)});
        dp4_leak.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        dp4_leak.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
        dp4_leak.op(kDp4, {DxbcAsm::dst(2, 1, 0x1), DxbcAsm::src(0, 0), DxbcAsm::cb(0, 0)});
        auto b_dp4 = dp4_leak.dxbc();
        expect(!canonical_object_transform(b_dp4.data(), b_dp4.size(), 0, 1, 0),
               "mvp_dxbc: rejects partial sum leaked via dp4 after add -> o0");

        DxbcAsm cf;
        cf.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, rep_y), DxbcAsm::cb(1, 1)});
        cf.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(1, 0, rep_x), DxbcAsm::src(0, 0)});
        cf.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        cf.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
        cf.op(kIf, {DxbcAsm::src(0, 2, rep_x)});
        cf.op(kEndIf, {});
        auto b_cf = cf.dxbc();
        expect(!canonical_object_transform(b_cf.data(), b_cf.size(), 0, 1, 0),
               "mvp_dxbc: rejects control flow when partial sum temp survives");
    }

    // 4. _Flip + glstate_matrix_mvp writing directly to o0.
    {
        DxbcAsm a;
        a.op(kMul, {DxbcAsm::dst(0, 0, 0x3), DxbcAsm::src(1, 0, DxbcAsm::swz(0, 1, 0, 0)),
                    DxbcAsm::cb(0, 2, DxbcAsm::swz(0, 1, 0, 0))});
        a.op(kMul, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 0, rep_y), DxbcAsm::cb(1, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0, rep_x), DxbcAsm::src(0, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::cb(1, 2), DxbcAsm::src(1, 0, rep_z), DxbcAsm::src(0, 0)});
        a.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
        auto blob = a.dxbc();
        expect(canonical_object_transform_with_flip(blob.data(), blob.size(), 0, 1, 0, 0, 2, 0),
               "mvp_dxbc: _Flip + rename + add -> o0 accepted");

        // Leaking r1 (the renamed partial sum) after add -> o0 must be rejected.
        a.op(kMov, {DxbcAsm::dst(2, 1), DxbcAsm::src(0, 1)});
        auto b_leak = a.dxbc();
        expect(!canonical_object_transform_with_flip(b_leak.data(), b_leak.size(), 0, 1, 0, 0, 2, 0),
               "mvp_dxbc: _Flip + rename + add -> o0 rejects leaked earlier accumulator r1");
    }

    // 5. Row-major 4x dp4 canonical transform.
    {
        DxbcAsm a;
        a.op(kDp4, {DxbcAsm::dst(2, 0, 0x1), DxbcAsm::src(1, 0), DxbcAsm::cb(1, 0)});
        a.op(kDp4, {DxbcAsm::dst(2, 0, 0x2), DxbcAsm::src(1, 0), DxbcAsm::cb(1, 1)});
        a.op(kDp4, {DxbcAsm::dst(2, 0, 0x4), DxbcAsm::src(1, 0), DxbcAsm::cb(1, 2)});
        a.op(kDp4, {DxbcAsm::dst(2, 0, 0x8), DxbcAsm::src(1, 0), DxbcAsm::cb(1, 3)});
        auto blob = a.dxbc();
        expect(canonical_object_transform_row_major(blob.data(), blob.size(), 0, 1, 0),
               "mvp_dxbc: row-major 4x dp4 -> o0 accepted");

        // Extra read of POSITION must be rejected.
        a.op(kMov, {DxbcAsm::dst(2, 1), DxbcAsm::src(1, 0)});
        auto b_extra = a.dxbc();
        expect(!canonical_object_transform_row_major(b_extra.data(), b_extra.size(), 0, 1, 0),
               "mvp_dxbc: row-major 4x dp4 rejects extra POSITION read");
    }

    // 5b. Non-component-wise read (sample_l writing .x consuming .xy after r0.x is overwritten) must reject
    //     partial-sum leak in .y, and 5+ distinct dead temp registers must still be tracked without dropping the 5th.
    {
        // sample_l (opcode 72) writing r5.x reading r0.xyzw after r0.x is overwritten so ONLY r0.yzw are dead.
        DxbcAsm a;
        a.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, 0x55), DxbcAsm::cb(1, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::src(1, 0, 0x00), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(0, 2), DxbcAsm::src(1, 0, 0xAA), DxbcAsm::cb(1, 2), DxbcAsm::src(0, 1)});
        a.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 2), DxbcAsm::cb(1, 3)});
        // Overwrite r0.x with a clean input (v1.x) so only r0.yzw remain dead partial-sum lanes.
        a.op(kMov, {DxbcAsm::dst(0, 0, 0x1), DxbcAsm::src(1, 1, 0x00)});
        // Cross-lane opcode (sample_l = 72) writing .x only, reading r0.xyzw (must catch surviving r0.y!).
        a.op(72u, {DxbcAsm::dst(0, 5, 0x1), DxbcAsm::src(0, 0)});
        auto blob = a.dxbc();
        expect(!canonical_object_transform(blob.data(), blob.size(), 0, 1, 0),
               "mvp_dxbc: rejects cross-lane sample_l reading surviving partial sum in non-dst-mask lane .y");
    }
    {
        // 3 distinct partial accumulators (r0, r1, r2) -> o0 plus 2 separate surviving _Flip temps (r3.x, r4.y) = 5 regs.
        DxbcAsm a;
        a.op(kMul, {DxbcAsm::dst(0, 3, 0x1), DxbcAsm::src(1, 0, 0x00), DxbcAsm::cb(0, 0, 0x00)});
        a.op(kMul, {DxbcAsm::dst(0, 4, 0x2), DxbcAsm::src(1, 0, 0x55), DxbcAsm::cb(0, 0, 0x55)});
        a.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(0, 4, 0x55), DxbcAsm::cb(1, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 1), DxbcAsm::src(0, 3, 0x00), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(0, 2), DxbcAsm::src(1, 0, 0xAA), DxbcAsm::cb(1, 2), DxbcAsm::src(0, 1)});
        a.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 2), DxbcAsm::cb(1, 3)});
        // Subsequent read of the 5th dead temp (r4.y) must be caught and rejected!
        a.op(kMov, {DxbcAsm::dst(2, 1, 0x2), DxbcAsm::src(0, 4, 0x55)});
        auto blob = a.dxbc();
        expect(!canonical_object_transform_with_flip(blob.data(), blob.size(), 0, 1, 0, 0, 0, 0),
               "mvp_dxbc: DeadTempSet tracks >=5 dead regs and rejects subsequent read of 5th flipped temp");
    }
    {
        // Relative-indexed operand between `_Flip` mul and first matrix op must be conservatively rejected
        // (e.g. `mov o1, cb2[r3.x]` reading a flipped lane through dynamic indexing).
        auto rel_cb = [](uint32_t slot, uint32_t idx_reg, uint8_t idx_lane) {
            std::vector<uint32_t> op;
            // 2D operand (CB), type=8 (kConstBuf), sel=1 (swizzle 0xE4), rep0=0 (imm32 slot), rep1=2 (relative).
            uint32_t tok = 2u | (1u << 2) | (0xE4u << 4) | (8u << 12) | (2u << 20) | (0u << 22) | (2u << 25);
            op.push_back(tok);
            op.push_back(slot);
            // Relative index sub-operand: 1D temp r[idx_reg].(idx_lane) (sel=2 scalar select)
            uint32_t sub = 2u | (2u << 2) | (uint32_t(idx_lane) << 4) | (0u << 12) | (1u << 20) | (0u << 22);
            op.push_back(sub);
            op.push_back(idx_reg);
            return op;
        };
        DxbcAsm a;
        a.op(kMul, {DxbcAsm::dst(0, 3, 0x1), DxbcAsm::src(1, 0, 0x00), DxbcAsm::cb(0, 0, 0x00)});
        a.op(kMul, {DxbcAsm::dst(0, 3, 0x2), DxbcAsm::src(1, 0, 0x55), DxbcAsm::cb(0, 0, 0x55)});
        a.op(kMov, {DxbcAsm::dst(2, 1), rel_cb(2, 3, 0)});
        a.op(kMul, {DxbcAsm::dst(0, 0), DxbcAsm::src(0, 3, 0x55), DxbcAsm::cb(1, 1)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::src(0, 3, 0x00), DxbcAsm::cb(1, 0), DxbcAsm::src(0, 0)});
        a.op(kMad, {DxbcAsm::dst(0, 0), DxbcAsm::src(1, 0, 0xAA), DxbcAsm::cb(1, 2), DxbcAsm::src(0, 0)});
        a.op(kAdd, {DxbcAsm::dst(2, 0), DxbcAsm::src(0, 0), DxbcAsm::cb(1, 3)});
        auto blob = a.dxbc();
        expect(!canonical_object_transform_with_flip(blob.data(), blob.size(), 0, 1, 0, 0, 0, 0),
               "mvp_dxbc: rejects relative-indexed operand between _Flip and first matrix op");
    }

    // 6. programs_cpu_transform_flags acceptance & rejection matrix for MVP shaders.
    auto make_param = [](const char* name, int offset = 0) {
        CBParam cp;
        cp.prop = property_id(name);
        cp.name = name;
        cp.offset = offset;
        cp.matrix = true;
        cp.rows = 4;
        cp.columns = 4;
        return cp;
    };
    auto make_mvp_pair = [&](const char* mvp_name, bool with_flip, const char* extra_vs_mat = nullptr,
                             const char* extra_ps_mat = nullptr,
                             std::vector<gfx::ProgramInput> vs_inputs = {}) {
        dev.next_vs_inputs = std::move(vs_inputs);
        ProgramVariant vs, ps;
        vs.materialized = ps.materialized = true;
        vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
        ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
        dev.next_vs_inputs.clear();
        vs.canonical_mvp_transform = !with_flip;
        vs.canonical_mvp_transform_with_flip = with_flip;
        CBLayout cb;
        cb.slot = 0;
        cb.size = 128;
        cb.params.push_back(make_param(mvp_name, 0));
        if (extra_vs_mat) cb.params.push_back(make_param(extra_vs_mat, 64));
        vs.cbs.push_back(std::move(cb));
        if (extra_ps_mat) {
            CBLayout pcb;
            pcb.slot = 0;
            pcb.size = 64;
            pcb.params.push_back(make_param(extra_ps_mat, 0));
            ps.cbs.push_back(std::move(pcb));
        }
        return std::make_pair(std::move(vs), std::move(ps));
    };

    {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false);
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(2u),
                  "mvp_flags: canonical glstate_matrix_mvp sets sprite bit (2) only, not DrawMesh bit (1)");
    }
    {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", true);
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(2u),
                  "mvp_flags: canonical glstate_matrix_mvp with _Flip sets sprite bit (2) only");
    }
    {
        auto [vs, ps] = make_mvp_pair("unity_MatrixMVP", false);
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects unity_MatrixMVP (only column-major glstate_matrix_mvp is Vita-Cg-proven)");
    }
    {
        // Pixel-snapped MVP variant (reads _ScreenParams) must be rejected by default to avoid 1-px snap drift.
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false, "_ScreenParams");
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects pixel-snapped glstate_matrix_mvp reading _ScreenParams by default");
    }
    for (const char* forbidden : {"unity_ObjectToWorld", "unity_WorldToObject", "unity_MatrixMV",
                                  "glstate_matrix_modelview0", "unity_MatrixMVP"}) {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false, forbidden);
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects glstate_matrix_mvp VS that also reads another object matrix");
    }
    for (const char* forbidden_ps : {"glstate_matrix_mvp", "unity_MatrixMVP", "unity_ObjectToWorld",
                                     "unity_WorldToObject", "unity_MatrixMV", "glstate_matrix_modelview0"}) {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false, nullptr, forbidden_ps);
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects glstate_matrix_mvp when PS reads any object matrix");
    }
    {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false, nullptr, nullptr,
                                      {{gfx::Semantic::Position, 0, 0}, {gfx::Semantic::Normal, 0, 1}});
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects glstate_matrix_mvp VS reading Normal input");
    }
    {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false, nullptr, nullptr,
                                      {{gfx::Semantic::Position, 0, 0}, {gfx::Semantic::Tangent, 0, 1}});
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects glstate_matrix_mvp VS reading Tangent input");
    }
    {
        auto [vs, ps] = make_mvp_pair("glstate_matrix_mvp", false);
        vs.canonical_mvp_transform = false;
        expect_eq(detail::programs_cpu_transform_flags(&vs, &ps), uint8_t(0u),
                  "mvp_flags: rejects non-canonical glstate_matrix_mvp VS");
    }
}

void test_end_to_end_sprite_batching(TestDevice& dev) {
    // Build a synthetic glstate_matrix_mvp sprite shader (like Unity 5.x Sprites/Shadow or Sprites/Default).
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    sh->data->render_queue = 3000;
    {
        SubShader sub;
        ShaderPass pass;
        {
            ProgramVariant vs;
            vs.materialized = true;
            vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs.canonical_mvp_transform = true;
            vs.canonical_transform_order[0] = 1;
            vs.canonical_transform_order[1] = 0;
            vs.canonical_transform_order[2] = 2;
            CBLayout cb0;
            cb0.slot = 0;
            cb0.size = 64;
            CBParam mvp;
            mvp.prop = property_id("glstate_matrix_mvp");
            mvp.name = "glstate_matrix_mvp";
            mvp.offset = 0;
            mvp.matrix = true;
            mvp.rows = 4;
            mvp.columns = 4;
            cb0.params.push_back(mvp);
            vs.cbs.push_back(std::move(cb0));
            pass.vs.variants.push_back(std::move(vs));
        }
        {
            ProgramVariant ps;
            ps.materialized = true;
            ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            pass.ps.variants.push_back(std::move(ps));
        }
        sub.passes.push_back(std::move(pass));
        sh->data->subshaders.push_back(std::move(sub));
    }

    auto* tex = make_1x1_tex(180);
    Sprite* sp = make_quad_sprite(tex);

    auto* mat0 = new Material();
    mat0->shader = sh;
    const float white[4] = {1, 1, 1, 1};
    mat0->props.set_vector(property_id("_Color"), white);
    Material* mat1 = clone_material(mat0);
    Material* mat2 = clone_material(mat0);

    // Camera looking at the 3 sprites.
    auto* cam_go = new GameObject();
    auto* cam_tr = new Transform();
    cam_tr->local_position = {0, 0, -10};
    cam_go->add_component(cam_tr);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 10.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam_go->add_component(cam);

    auto make_sr = [&](Material* m, float x) {
        auto* go = new GameObject();
        auto* tr = new Transform();
        tr->local_position = {x, 0.0f, 0.0f};
        go->add_component(tr);
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, m);
        sr->enabled = true;
        go->add_component(sr);
        return std::make_tuple(go, tr, sr);
    };

    auto [g0, t0, sr0] = make_sr(mat0, -2.0f);
    auto [g1, t1, sr1] = make_sr(mat1, 0.0f);
    auto [g2, t2, sr2] = make_sr(mat2, 2.0f);
    (void)t0; (void)t1; (void)t2;

    // Set camera matrices in renderer so glstate_matrix_mvp gets cam.vp.
    const Matrix4 test_view = Matrix4::trs({0, 0, 10}, {0, 0, 0, 1}, {1, 1, 1});
    const Matrix4 test_proj = Matrix4::ortho(-10, 10, -10, 10, 0.1f, 100.0f);
    const Matrix4 vp_expected = gpu_projection(test_proj, false) * test_view;
    detail::g_gl.view = test_view;
    detail::g_gl.proj = test_proj;
    ++detail::g_gl_ver;

    // 1. Cloned identical materials with glstate_matrix_mvp shader batch into 1 dynamic draw call!
    set_sprite_extended_batch_for_test(1);
    set_sprite_static_batch_for_test(1);
    // Warm persistent white color span in geometry_pool so spans_before isolates StaticSpriteBatchCache spans.
    gfx::Buffer* warm_wb = nullptr;
    uint32_t warm_woff = 0;
    expect(constant_white_color_buffer(warm_wb, warm_woff) && warm_wb != nullptr,
           "e2e: warm persistent white color span");
    const size_t spans_before = geometry::stats(gfx::BufferKind::Vertex).spans;
    dev.draw_calls = 0;
    dev.last_index_count = 0;
    dev.last_vs_cb0.clear();
    render_camera_scene_components(cam, 1);
    expect_eq(dev.draw_calls, 1, "e2e: 3 sprites with cloned equivalent glstate_matrix_mvp materials merge into 1 draw");
    expect_eq(dev.last_index_count, 18u, "e2e: merged batch draws all 3 quads (18 indices)");
    expect(dev.last_vs_cb0.size() >= 64, "e2e: glstate_matrix_mvp CB0 uploaded");
    if (dev.last_vs_cb0.size() >= 64) {
        Matrix4 uploaded{};
        std::memcpy(uploaded.m, dev.last_vs_cb0.data(), 64);
        expect_mat_near(uploaded, vp_expected, 1e-5f, "e2e: batched glstate_matrix_mvp receives identity world -> cam.vp");
    }

    // Cloned materials must NOT promote into StaticSpriteBatchCache across repeated static frames.
    for (int f = 2; f <= 6; ++f) {
        dev.draw_calls = 0;
        render_camera_scene_components(cam, f);
        expect_eq(dev.draw_calls, 1, "e2e: cloned equivalent run stays 1 dynamic draw across frames");
    }
    expect_eq(geometry::stats(gfx::BufferKind::Vertex).spans, spans_before,
              "e2e: StaticSpriteBatchCache stays restricted to pointer-identical materials (0 static spans for clones)");

    // 2. Mutating a property on mat1 breaks equivalence -> 3 separate draw calls!
    const float red[4] = {1, 0, 0, 1};
    mat1->props.set_vector(property_id("_Color"), red);
    dev.draw_calls = 0;
    render_camera_scene_components(cam, 7);
    expect_eq(dev.draw_calls, 3, "e2e: mutating _Color on cloned mat1 splits batch into 3 draws");

    // Restoring _Color re-merges into 1 draw call.
    mat1->props.set_vector(property_id("_Color"), white);
    dev.draw_calls = 0;
    render_camera_scene_components(cam, 8);
    expect_eq(dev.draw_calls, 1, "e2e: restoring _Color on mat1 re-merges into 1 draw");

    // Mutating a keyword on mat1 breaks equivalence -> 3 separate draw calls.
    mat1->keywords.push_back("PIXELSNAP_ON");
    mat1->touch_keywords();
    dev.draw_calls = 0;
    render_camera_scene_components(cam, 9);
    expect_eq(dev.draw_calls, 3, "e2e: enabling keyword on mat1 splits batch into 3 draws");
    mat1->keywords.clear();
    mat1->touch_keywords();

    // 3. Disabling extended sprite batching disables glstate_matrix_mvp batching (3 draws).
    set_sprite_extended_batch_for_test(0);
    dev.draw_calls = 0;
    render_camera_scene_components(cam, 10);
    expect_eq(dev.draw_calls, 3, "e2e: extended batching off disables glstate_matrix_mvp batching");
    set_sprite_extended_batch_for_test(-1);

    // 4. Sharing pointer-identical mat0 DOES promote to StaticSpriteBatchCache after stable frames.
    sr1->set_shared_material(0, mat0);
    sr2->set_shared_material(0, mat0);
    for (int f = 11; f <= 14; ++f) {
        dev.draw_calls = 0;
        render_camera_scene_components(cam, f);
        expect_eq(dev.draw_calls, 1, "e2e: pointer-identical glstate_matrix_mvp sprites batch into 1 draw");
    }
    expect(geometry::stats(gfx::BufferKind::Vertex).spans > spans_before,
           "e2e: pointer-identical sprites still promote to StaticSpriteBatchCache");

    set_sprite_static_batch_for_test(-1);

    for (Object* o : std::vector<Object*>{sr0, sr1, sr2, g0, g1, g2, cam, cam_go, mat0, mat1, mat2, sp, tex, sh})
        retire_object(o);
    flush_graveyard();
}

void test_onepass_lit_cloned_materials(TestDevice& dev) {
    set_sprite_onepass_lights_for_test(1);
    const int32_t saved_plc = pixel_light_count();
    set_pixel_light_count(4);
    active_render_settings().spot_cookie_id = 0;
    active_render_settings().ambient_mode = 3;
    active_render_settings().ambient_sky = {0.2f, 0.2f, 0.2f, 1.0f};
    active_render_settings().changed();

    const char* sname = "Sprites/Diffuse";
    const CgProgram* cg0 = find_cg_program(sname, 0, {});
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    sh->data->name = sname;
    sh->data->ok = true;
    sh->data->render_queue = 3000;
    sh->data->keyword_names = {"DIRECTIONAL", "VERTEXLIGHT_ON", "POINT", "SPOT"};
    {
        auto make_cb0 = [](bool with_4light) {
            CBLayout cb0;
            cb0.name = "UnityPerDraw";
            cb0.slot = 0;
            cb0.size = 192;
            CBParam o2w;
            o2w.prop = property_id("unity_ObjectToWorld");
            o2w.name = "unity_ObjectToWorld";
            o2w.offset = 0;
            o2w.rows = 4;
            o2w.columns = 4;
            o2w.matrix = true;
            cb0.params.push_back(o2w);
            CBParam vp;
            vp.prop = property_id("unity_MatrixVP");
            vp.name = "unity_MatrixVP";
            vp.offset = 64;
            vp.rows = 4;
            vp.columns = 4;
            vp.matrix = true;
            cb0.params.push_back(vp);
            if (with_4light) {
                CBParam px;
                px.prop = property_id("unity_4LightPosX0");
                px.name = "unity_4LightPosX0";
                px.offset = 128;
                px.rows = 4;
                px.columns = 1;
                cb0.params.push_back(px);
            }
            CBParam lc;
            lc.prop = property_id("_LightColor0");
            lc.name = "_LightColor0";
            lc.offset = 144;
            lc.rows = 4;
            lc.columns = 1;
            cb0.params.push_back(lc);
            return cb0;
        };
        SubShader sub;
        ShaderPass p0;
        p0.type = 0;
        p0.tags["LightMode"] = "ForwardBase";
        {
            ProgramVariant vs0;
            vs0.materialized = true;
            vs0.keywords = {0};
            vs0.key = {sname, 0, gfx::Stage::Vertex, {"DIRECTIONAL"}};
            vs0.cg = cg0;
            vs0.canonical_object_transform = true;
            vs0.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs0.cbs.push_back(make_cb0(false));
            p0.vs.variants.push_back(std::move(vs0));

            ProgramVariant vs1;
            vs1.materialized = true;
            vs1.keywords = {0, 1};
            vs1.key = {sname, 0, gfx::Stage::Vertex, {"DIRECTIONAL", "VERTEXLIGHT_ON"}};
            vs1.cg = cg0;
            vs1.canonical_object_transform = true;
            vs1.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
            vs1.cbs.push_back(make_cb0(true));
            p0.vs.variants.push_back(std::move(vs1));

            ProgramVariant ps0;
            ps0.materialized = true;
            ps0.keywords = {0};
            ps0.key = {sname, 0, gfx::Stage::Fragment, {"DIRECTIONAL"}};
            ps0.cg = cg0;
            ps0.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
            ps0.cbs.push_back(make_cb0(false));
            TexBinding tb;
            tb.prop = property_id("_MainTex");
            tb.name = "_MainTex";
            tb.slot = 0;
            tb.sampler_slot = 0;
            ps0.textures.push_back(tb);
            p0.ps.variants.push_back(std::move(ps0));
        }
        sub.passes.push_back(std::move(p0));
        sh->data->subshaders.push_back(std::move(sub));
    }

    auto* tex = make_1x1_tex(210);
    Sprite* sp = make_quad_sprite(tex);
    auto* mat0 = new Material();
    mat0->shader = sh;
    const float white[4] = {1, 1, 1, 1};
    mat0->props.set_vector(property_id("_Color"), white);
    Material* mat1 = clone_material(mat0);
    Material* mat2 = clone_material(mat0);

    auto* light_go = new GameObject();
    auto* light_tr = new Transform();
    light_tr->local_position = {0, 0, -5};
    light_go->add_component(light_tr);
    auto* light = new Light();
    light->type = 1;  // Directional
    light->color = {1, 1, 1, 1};
    light->intensity = 1.0f;
    light->enabled = true;
    light_go->add_component(light);

    auto* cam_go = new GameObject();
    auto* cam_tr = new Transform();
    cam_tr->local_position = {0, 0, -10};
    cam_go->add_component(cam_tr);
    auto* cam = new Camera();
    cam->orthographic = true;
    cam->orthographic_size = 10.0f;
    cam->near_clip = 0.1f;
    cam->far_clip = 100.0f;
    cam_go->add_component(cam);

    auto make_sr = [&](Material* m, float x) {
        auto* go = new GameObject();
        auto* tr = new Transform();
        tr->local_position = {x, 0.0f, 0.0f};
        go->add_component(tr);
        auto* sr = new SpriteRenderer();
        sr->sprite = sp;
        sr->set_shared_material(0, m);
        sr->enabled = true;
        go->add_component(sr);
        return std::make_tuple(go, tr, sr);
    };
    auto [g0, t0, sr0] = make_sr(mat0, -2.0f);
    auto [g1, t1, sr1] = make_sr(mat1, 0.0f);
    auto [g2, t2, sr2] = make_sr(mat2, 2.0f);
    (void)t0; (void)t1; (void)t2;

    begin_camera_lighting();
    dev.draw_calls = 0;
    dev.last_index_count = 0;
    render_camera_scene_components(cam, 20);
    expect_eq(dev.draw_calls, 1, "lit_e2e: 3 lit sprites with cloned equivalent materials merge into 1 one-pass draw");
    expect_eq(dev.last_index_count, 18u, "lit_e2e: merged lit batch draws all 3 quads (18 indices)");

    // Mutating mat1's _Color splits the lit batch into 3 draws.
    const float blue[4] = {0, 0, 1, 1};
    mat1->props.set_vector(property_id("_Color"), blue);
    dev.draw_calls = 0;
    render_camera_scene_components(cam, 21);
    expect_eq(dev.draw_calls, 3, "lit_e2e: mutating _Color on cloned lit mat1 splits batch into 3 draws");

    set_pixel_light_count(saved_plc);
    set_sprite_onepass_lights_for_test(-1);

    for (Object* o :
         std::vector<Object*>{sr0, sr1, sr2, g0, g1, g2, light, light_go, cam, cam_go, mat0, mat1, mat2, sp, tex, sh})
        retire_object(o);
    flush_graveyard();
}

void test_matrix_fast_paths() {
    auto quat_axis_angle = [](Vector3 axis, float rad) {
        const float len = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
        const float s = std::sin(rad * 0.5f) / len;
        return Quaternion{axis.x * s, axis.y * s, axis.z * s, std::cos(rad * 0.5f)};
    };

    struct Case {
        const char* name;
        Matrix4 m;
        float tol;
    };

    Matrix4 shear2d = Matrix4::identity();
    shear2d.at(0, 0) = -2.5f;
    shear2d.at(0, 1) = 1.25f;
    shear2d.at(1, 0) = 0.75f;
    shear2d.at(1, 1) = 3.0f;
    shear2d.at(2, 2) = -0.5f;
    shear2d.at(0, 3) = 11.5f;
    shear2d.at(1, 3) = -7.25f;
    shear2d.at(2, 3) = 4.0f;

    Matrix4 shear3d = Matrix4::trs({3.5f, -2.25f, 8.0f}, quat_axis_angle({1, 2, -1}, 1.1f), {-2.0f, 1.5f, -0.75f});
    shear3d.at(0, 1) += 0.4f;
    shear3d.at(1, 2) -= 0.3f;
    shear3d.at(2, 0) += 0.2f;

    const std::vector<Case> invertible_cases = {
        {"identity", Matrix4::identity(), 1e-6f},
        {"translate+pos_scale", Matrix4::trs({12.5f, -3.25f, 7.0f}, {0, 0, 0, 1}, {2.5f, 0.5f, 4.0f}), 1e-5f},
        {"flipX_sprite", Matrix4::trs({5.0f, -2.0f, 1.0f}, {0, 0, 0, 1}, {-1.0f, 1.0f, 1.0f}), 1e-6f},
        {"flipY_sprite", Matrix4::trs({-4.0f, 9.0f, 2.0f}, {0, 0, 0, 1}, {2.0f, -3.0f, 1.0f}), 1e-5f},
        {"flipXYZ_sprite", Matrix4::trs({1.5f, 2.5f, -3.5f}, {0, 0, 0, 1}, {-2.0f, -4.0f, -0.5f}), 1e-5f},
        {"2d_rot_z_nonuniform", Matrix4::trs({10.0f, -6.0f, 2.5f}, quat_axis_angle({0, 0, 1}, 0.85f), {-1.5f, 2.25f, 1.0f}), 1e-5f},
        {"2d_shear_neg_scale", shear2d, 1e-5f},
        {"3d_rot_nonuniform_neg", Matrix4::trs({-8.0f, 4.5f, 15.0f}, quat_axis_angle({0.3f, 0.7f, -0.5f}, 1.7f), {1.5f, -2.0f, 0.75f}), 1e-4f},
        {"3d_shear", shear3d, 1e-4f},
        {"perspective_non_affine", Matrix4::perspective(60.0f, 16.0f / 9.0f, 0.3f, 500.0f), 1e-4f},
    };

    for (const Case& c : invertible_cases) {
        const Matrix4 got = c.m.inverse();
        const Matrix4 ref = reference_cofactor_inverse(c.m);
        expect_mat_near(got, ref, c.tol, c.name);
        expect_mat_near(c.m * got, Matrix4::identity(), 1e-4f, c.name);
        expect_mat_near(got * c.m, Matrix4::identity(), 1e-4f, c.name);
    }

    // Extreme-scale 2D affine matrix where 1/det2 overflows float32 despite finite full 4x4 inverse:
    // must fall back cleanly to the general 4x4 cofactor inverse without producing inf/NaN.
    {
        Matrix4 extreme = Matrix4::identity();
        const float s = std::ldexp(1.0f, -64);
        const float z = std::ldexp(1.0f, 64);
        extreme.at(0, 0) = s;
        extreme.at(0, 1) = s;
        extreme.at(1, 0) = 0.0f;
        extreme.at(1, 1) = s;
        extreme.at(2, 2) = z;
        const Matrix4 got = extreme.inverse();
        const Matrix4 ref = reference_cofactor_inverse(extreme);
        expect_mat_near(got, ref, 1e-4f, "matrix_inverse: extreme-scale 2D affine falls back to finite 4x4 inverse");
    }

    // Singular matrices must return exact identity().
    Matrix4 sing_x = Matrix4::trs({1, 2, 3}, {0, 0, 0, 1}, {0.0f, 2.0f, 3.0f});
    Matrix4 sing_y = Matrix4::trs({1, 2, 3}, {0, 0, 0, 1}, {2.0f, 0.0f, 3.0f});
    Matrix4 sing_z = Matrix4::trs({1, 2, 3}, {0, 0, 0, 1}, {2.0f, 3.0f, 0.0f});
    Matrix4 sing_2d = Matrix4::identity();
    sing_2d.at(0, 0) = 2.0f; sing_2d.at(0, 1) = 4.0f;
    sing_2d.at(1, 0) = 1.0f; sing_2d.at(1, 1) = 2.0f;  // det2 == 0
    Matrix4 sing_3d = Matrix4::trs({1, 2, 3}, quat_axis_angle({1, 1, 1}, 0.7f), {1.0f, 0.0f, 2.0f});
    for (const Matrix4& s : {sing_x, sing_y, sing_z, sing_2d, sing_3d}) {
        expect_mat_near(s.inverse(), Matrix4::identity(), 0.0f, "matrix_inverse: singular returns exact identity");
    }

    // Matrix4::mul_affine exact parity vs operator*.
    const Matrix4 ortho_vp = gpu_projection(Matrix4::ortho(-12, 12, -7, 7, 0.1f, 200.0f), false) *
                             Matrix4::trs({3.0f, -4.0f, 10.0f}, {0, 0, 0, 1}, {1, 1, 1});
    const Matrix4 persp_vp = gpu_projection(Matrix4::perspective(60.0f, 1.5f, 0.2f, 300.0f), true) *
                             Matrix4::trs({1.0f, 2.0f, 15.0f}, quat_axis_angle({0, 1, 0}, 0.3f), {1, 1, 1});
    const Matrix4 world_diag = Matrix4::trs({-5.5f, 3.25f, 1.0f}, {0, 0, 0, 1}, {-2.0f, 1.5f, 1.0f});
    const Matrix4 world_rot = Matrix4::trs({4.0f, -1.5f, 2.0f}, quat_axis_angle({0.2f, -0.4f, 1.0f}, 0.9f), {1.5f, -0.75f, 2.0f});
    const Matrix4 non_affine_rhs = Matrix4::perspective(45.0f, 1.33f, 0.5f, 100.0f);

    expect_mat_near(ortho_vp.mul_affine(world_diag), ortho_vp * world_diag, 1e-6f, "mul_affine: ortho_vp * diag");
    expect_mat_near(ortho_vp.mul_affine(world_rot), ortho_vp * world_rot, 1e-6f, "mul_affine: ortho_vp * rot");
    expect_mat_near(persp_vp.mul_affine(world_diag), persp_vp * world_diag, 1e-6f, "mul_affine: persp_vp * diag");
    expect_mat_near(persp_vp.mul_affine(world_rot), persp_vp * world_rot, 1e-6f, "mul_affine: persp_vp * rot");
    expect_mat_near(persp_vp.mul_affine(non_affine_rhs), persp_vp * non_affine_rhs, 0.0f,
                    "mul_affine: non-affine RHS fallback");
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_materials_draw_equivalent();
    test_matrix_fast_paths();

    TestDevice dev;
    set_device_for_test(&dev);
    test_mvp_dxbc_and_flags(dev);
    test_end_to_end_sprite_batching(dev);
    test_onepass_lit_cloned_materials(dev);
    set_device_for_test(nullptr);

    return radical::test::summary("sprite_equiv_mvp_batch");
}

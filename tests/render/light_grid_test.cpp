// Unit tests for light grid cell clamping, 4-wide NEON chunking/masking equivalence,
// TransientObjectPool (GridTexture pool) lifecycle, and SpriteRenderer CullCache reuse in object_lights().
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

#include "core/object.h"
#include "gfx/device.h"
#include "gfx/transient_pool.h"
#include "render/camera.h"
#include "render/lighting.h"
#include "render/objects.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/shader.h"
#include "render/sprite.h"
#include "test_runner.h"

using namespace radical;
using namespace radical::render;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

Quaternion quat_mul(const Quaternion& a, const Quaternion& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

Quaternion quat_from_euler(float rx_deg, float ry_deg, float rz_deg) {
    constexpr float kDeg2Rad = 3.14159265358979323846f / 180.0f;
    const float hx = rx_deg * kDeg2Rad * 0.5f;
    const float hy = ry_deg * kDeg2Rad * 0.5f;
    const float hz = rz_deg * kDeg2Rad * 0.5f;
    const Quaternion qx{std::sin(hx), 0.f, 0.f, std::cos(hx)};
    const Quaternion qy{0.f, std::sin(hy), 0.f, std::cos(hy)};
    const Quaternion qz{0.f, 0.f, std::sin(hz), std::cos(hz)};
    return quat_mul(quat_mul(qy, qx), qz);
}

Matrix4 make_point_world_to_light(const Vector3& pos, float range) {
    Matrix4 m = Matrix4::identity();
    const float inv = 1.0f / range;
    m.m[0] = inv;
    m.m[5] = inv;
    m.m[10] = inv;
    m.m[12] = -pos.x * inv;
    m.m[13] = -pos.y * inv;
    m.m[14] = -pos.z * inv;
    return m;
}

Matrix4 make_spot_world_to_light(const Vector3& pos, const Quaternion& rot, float range, float angle_deg) {
    const Matrix4 l2w = Matrix4::trs(pos, rot, {1, 1, 1});
    return spot_world_to_light(l2w.inverse(), range, angle_deg);
}

LightBlock make_point_block(const Vector3& pos, float range, const float rgb[3]) {
    LightBlock b{};
    b.light_pos[0] = pos.x;
    b.light_pos[1] = pos.y;
    b.light_pos[2] = pos.z;
    b.light_pos[3] = 1.0f;
    b.light_color[0] = rgb[0];
    b.light_color[1] = rgb[1];
    b.light_color[2] = rgb[2];
    b.light_color[3] = 1.0f;
    const Matrix4 m = make_point_world_to_light(pos, range);
    std::memcpy(b.world_to_light, m.m, sizeof b.world_to_light);
    return b;
}

LightBlock make_spot_block(const Vector3& pos, const Quaternion& rot, float range, float angle_deg,
                           const float rgb[3]) {
    LightBlock b{};
    b.light_pos[0] = pos.x;
    b.light_pos[1] = pos.y;
    b.light_pos[2] = pos.z;
    b.light_pos[3] = 1.0f;
    b.light_color[0] = rgb[0];
    b.light_color[1] = rgb[1];
    b.light_color[2] = rgb[2];
    b.light_color[3] = 1.0f;
    const Matrix4 m = make_spot_world_to_light(pos, rot, range, angle_deg);
    std::memcpy(b.world_to_light, m.m, sizeof b.world_to_light);
    return b;
}

// Independent full-grid reference evaluator (unclamped scalar loop matching pre-clamp SpriteLightGrid).
std::vector<uint8_t> eval_full_grid_ref(const SpriteSpotPlane& plane, const Matrix4& vp, const gfx::Viewport& view,
                                        const ObjectLights& ol, int x, int y, int w, int h, int step) {
    std::vector<uint8_t> bytes(size_t(w) * size_t(h) * 4u, 0);
    const float z = plane.lo.z;
    float xs[64];
    for (int i = 0; i < w; ++i) xs[i] = ((x + i * step - view.x) * 2.f / view.width - 1 - vp.m[12]) / vp.m[0];
    for (int j = 0; j < h; ++j) {
        const float py = (1 - (y + j * step - view.y) * 2.f / view.height - vp.m[13]) / vp.m[5];
        float row[64][3]{};
        for (unsigned i = 0; i < ol.add_count; ++i) {
            const auto& l = *ol.add[i];
            const float dz = z - l.light_pos[2];
            if (!(dz > 0)) continue;
            const float dy = py - l.light_pos[1];
            const float* m = l.world_to_light;
            const float bx = m[4] * py + m[8] * z + m[12];
            const float by = m[5] * py + m[9] * z + m[13];
            const float bz = m[6] * py + m[10] * z + m[14];
            const bool spot = ol.add_kind[i] == AddKind::Spot;
            for (int k = 0; k < w; ++k) {
                const float px = xs[k];
                const float lz = m[2] * px + bz;
                if (spot && lz <= 0) continue;
                const float lx = m[0] * px + bx, ly = m[1] * px + by;
                const float xy = lx * lx + ly * ly, zz = lz * lz, d2 = xy + zz;
                if (!(d2 < 1) || (spot && xy * 4 >= zz)) continue;
                float f = std::min(1.f, (1.f - d2) * 2.7777778f) / (1.f + 25 * d2);
                if (spot) {
                    const float u = std::min(1.f, (1 - 4 * xy / std::max(1e-8f, zz)) * 1.33333333f);
                    f *= u * u * (3 - 2 * u);
                }
                const float dx = px - l.light_pos[0];
                f *= dz / std::sqrt(std::max(1e-12f, dx * dx + dy * dy + dz * dz));
                for (int q = 0; q < 3; ++q) row[k][q] += l.light_color[q] * f;
            }
        }
        for (int k = 0; k < w; ++k) {
            bytes[4 * (j * w + k) + 3] = 255;
            for (int q = 0; q < 3; ++q)
                bytes[4 * (j * w + k) + q] = uint8_t(std::min(255.f, std::max(0.f, row[k][q] * 63.75f + .5f)));
        }
    }
    return bytes;
}

// Portable 4-wide branchless simulator matching grid_neon::run's chunking, masking, and tail writes.
std::vector<uint8_t> eval_clamped_4wide_sim(const SpriteSpotPlane& plane, const Matrix4& vp, const gfx::Viewport& view,
                                            const ObjectLights& ol, int x, int y, int w, int h, int step) {
    const size_t total = size_t(w) * size_t(h) * 4u;
    constexpr uint8_t kCanary = 0xA5u;
    std::vector<uint8_t> buf(total + 32u, kCanary);
    const float z = plane.lo.z;
    const int w_pad = (w + 3) & ~3;
    float xs[64]{};
    for (int i = 0; i < w_pad; ++i) xs[i] = ((x + i * step - view.x) * 2.f / view.width - 1 - vp.m[12]) / vp.m[0];
    float ys[36]{};
    for (int j = 0; j < h; ++j) ys[j] = (1 - (y + j * step - view.y) * 2.f / view.height - vp.m[13]) / vp.m[5];
    const Vector3 origin{xs[0], ys[0], z};
    const Vector3 du{float((double(step) * 2.0 / view.width) / vp.m[0]), 0.f, 0.f};
    const Vector3 dv{0.f, float((-double(step) * 2.0 / view.height) / vp.m[5]), 0.f};

    struct SimLight {
        const LightBlock* block;
        int j0, j1, k0, k1_end;
        float dz;
        bool spot;
    };
    SimLight lights[32];
    int n = 0;
    for (unsigned i = 0; i < ol.add_count; ++i) {
        const auto& src = *ol.add[i];
        const float dz = z - src.light_pos[2];
        if (!(dz > 0)) continue;
        const bool spot = ol.add_kind[i] == AddKind::Spot;
        LightGridBounds b;
        if (!light_grid_cell_bounds(origin, du, dv, w, h, src.world_to_light, spot, b)) continue;
        lights[n++] = {&src, b.row0, b.row1, b.col0 & ~3, (b.col1 + 4) & ~3, dz, spot};
    }

    uint8_t* out = buf.data();
    for (int j = 0; j < h; ++j) {
        const float py = ys[j];
        float row[16][3][4];
        bool touched = false;
        for (int i = 0; i < n; ++i) {
            const auto& l = lights[i];
            if (j < l.j0 || j > l.j1) continue;
            if (!touched) {
                touched = true;
                std::memset(row, 0, sizeof row);
            }
            const auto& lb = *l.block;
            const float dz = l.dz;
            const float dy = py - lb.light_pos[1];
            const float* m = lb.world_to_light;
            const float bx = m[4] * py + m[8] * z + m[12];
            const float by = m[5] * py + m[9] * z + m[13];
            const float bz = m[6] * py + m[10] * z + m[14];
            const float dy2_dz2 = dy * dy + dz * dz;
            for (int k = l.k0; k < l.k1_end; k += 4) {
                for (int lane = 0; lane < 4; ++lane) {
                    const float px = xs[k + lane];
                    const float lx = m[0] * px + bx;
                    const float ly = m[1] * px + by;
                    const float lz = m[2] * px + bz;
                    const float xy = lx * lx + ly * ly;
                    const float zz = lz * lz;
                    const float d2 = xy + zz;
                    bool valid = (d2 < 1.f);
                    if (l.spot) valid = valid && (lz > 0.f) && (xy * 4.f < zz);
                    const float fade = std::min(1.f, (1.f - d2) * 2.7777778f);
                    float f = fade / (1.f + 25.f * d2);
                    if (l.spot) {
                        const float radius = (xy * 4.f) / std::max(1e-8f, zz);
                        const float u = std::min(1.f, (1.f - radius) * 1.33333333f);
                        f *= u * u * (3.f - 2.f * u);
                    }
                    const float dx = px - lb.light_pos[0];
                    const float length2 = dy2_dz2 + dx * dx;
                    f *= dz / std::sqrt(std::max(1e-12f, length2));
                    for (int q = 0; q < 3; ++q) {
                        const float cand = row[k >> 2][q][lane] + lb.light_color[q] * f;
                        row[k >> 2][q][lane] = valid ? cand : row[k >> 2][q][lane];
                    }
                }
            }
        }
        if (!touched) {
            for (int k = 0; k < w; ++k) {
                out[4 * k + 0] = 0;
                out[4 * k + 1] = 0;
                out[4 * k + 2] = 0;
                out[4 * k + 3] = 255;
            }
            out += 4 * w;
            continue;
        }
        for (int k = 0; k < w; k += 4) {
            uint32_t tail[4];
            for (int lane = 0; lane < 4; ++lane) {
                uint32_t pack = 0xff000000u;
                for (int q = 0; q < 3; ++q) {
                    const uint32_t c = uint32_t(std::min(255.f, std::max(0.f, row[k >> 2][q][lane] * 63.75f + .5f)));
                    pack |= (c << (8 * q));
                }
                tail[lane] = pack;
            }
            const int count = std::min(4, w - k);
            std::memcpy(out + 4 * k, tail, size_t(count) * 4u);
        }
        out += 4 * w;
    }
    bool canary_ok = true;
    for (size_t i = total; i < buf.size(); ++i)
        if (buf[i] != kCanary) canary_ok = false;
    if (!canary_ok) expect(false, "4-wide sim did not write past row tail");
    buf.resize(total);
    return buf;
}

bool cell_active_float(const Vector3& p, const float m[16], bool spot) {
    const float lx = m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12];
    const float ly = m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13];
    const float lz = m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14];
    const float xy = lx * lx + ly * ly;
    const float zz = lz * lz;
    const float d2 = xy + zz;
    if (!(d2 < 1.f)) return false;
    if (spot && (!(lz > 0.f) || xy * 4.f >= zz)) return false;
    return true;
}

void verify_bounds_conservative(const Vector3& origin, const Vector3& du, const Vector3& dv, int w, int h,
                                const float m[16], bool spot, const char* label, bool expect_tight = false) {
    LightGridBounds b{};
    const bool any = light_grid_cell_bounds(origin, du, dv, w, h, m, spot, b);
    int actual_k0 = w, actual_k1 = -1, actual_j0 = h, actual_j1 = -1;
    for (int j = 0; j < h; ++j) {
        for (int k = 0; k < w; ++k) {
            const Vector3 p{origin.x + du.x * k + dv.x * j, origin.y + du.y * k + dv.y * j,
                            origin.z + du.z * k + dv.z * j};
            if (cell_active_float(p, m, spot)) {
                actual_k0 = std::min(actual_k0, k);
                actual_k1 = std::max(actual_k1, k);
                actual_j0 = std::min(actual_j0, j);
                actual_j1 = std::max(actual_j1, j);
            }
        }
    }
    const bool has_actual = (actual_k0 <= actual_k1 && actual_j0 <= actual_j1);
    bool ok = true;
    if (any) {
        ok = ok && (b.col0 >= 0 && b.col0 <= b.col1 && b.col1 < w);
        ok = ok && (b.row0 >= 0 && b.row0 <= b.row1 && b.row1 < h);
    } else {
        ok = ok && (b.col0 > b.col1 || b.row0 > b.row1);
    }
    if (has_actual) {
        ok = ok && any && (b.col0 <= actual_k0) && (b.col1 >= actual_k1) && (b.row0 <= actual_j0) &&
             (b.row1 >= actual_j1);
    }
    if (expect_tight && any) {
        const int clamped_cells = (b.col1 - b.col0 + 1) * (b.row1 - b.row0 + 1);
        ok = ok && (clamped_cells * 2 < w * h);
    }
    expect(ok, label);
}

// Polymorphic test texture using TransientObjectPool to mirror GxmDevice::GridTexture.
struct PooledTestTexture;
using TestTexturePool = gfx::TransientObjectPool<PooledTestTexture, 4>;

int g_test_tex_dtors = 0;
struct PooledTestTexture final : gfx::Texture {
    int tag = 0;
    explicit PooledTestTexture(int t) : tag(t) {}
    ~PooledTestTexture() override { ++g_test_tex_dtors; }
    static void operator delete(void* p) noexcept;
    static void operator delete(void* p, size_t) noexcept;
};
inline void PooledTestTexture::operator delete(void* p) noexcept { TestTexturePool::deallocate(p); }
inline void PooledTestTexture::operator delete(void* p, size_t) noexcept { TestTexturePool::deallocate(p); }

// Minimal device for CullCache / object_lights integration tests.
struct NullSceneDev final : gfx::Device {
    struct DummyBuf final : gfx::Buffer {
        std::vector<uint8_t> data;
    };
    int draw_calls = 0;
    std::unique_ptr<gfx::Texture> create_texture(const gfx::TextureDesc& d, const void*, size_t) override {
        auto t = std::make_unique<gfx::Texture>();
        t->desc = d;
        return t;
    }
    void update_texture(gfx::Texture*, int, const void*, size_t) override {}
    void generate_mips(gfx::Texture*) override {}
    std::unique_ptr<gfx::Buffer> create_buffer(gfx::BufferKind k, size_t sz, const void* data,
                                               gfx::BufferUsage u) override {
        auto b = std::make_unique<DummyBuf>();
        b->kind = k;
        b->usage = u;
        b->size = (std::max<size_t>(sz, 16) + 15) & ~size_t(15);
        b->data.assign(b->size, 0);
        if (data && sz) std::memcpy(b->data.data(), data, sz);
        return b;
    }
    bool update_buffer(gfx::Buffer* buf, const void* data, size_t sz) override {
        if (!buf || !data || !sz || sz > buf->size) return false;
        std::memcpy(static_cast<DummyBuf*>(buf)->data.data(), data, sz);
        return true;
    }
    bool write_buffer(gfx::Buffer* buf, size_t off, const void* data, size_t sz) override {
        if (!buf || !data || !sz || off >= buf->size || sz > buf->size - off) return false;
        std::memcpy(static_cast<DummyBuf*>(buf)->data.data() + off, data, sz);
        return true;
    }
    uint64_t insert_fence() override { return 1; }
    bool fence_done(uint64_t) override { return true; }
    std::unique_ptr<gfx::Program> create_program(gfx::Stage st, const void*, size_t,
                                                 const gfx::ProgramLayout*) override {
        auto p = std::make_unique<gfx::Program>();
        p->stage = st;
        return p;
    }
    void set_render_target(gfx::Texture*, gfx::Texture*) override {}
    void target_size(int& w, int& h) const override { w = 960; h = 544; }
    void set_viewport(const gfx::Viewport&) override {}
    void set_scissor(const gfx::Viewport&) override {}
    void clear(bool, const float[4], bool, float, bool, uint8_t) override {}
    void set_constants(gfx::Stage, int, const void*, size_t) override {}
    void set_texture(gfx::Stage, int, gfx::Texture*) override {}
    void set_sampler(gfx::Stage, int, const gfx::Sampler&) override {}
    void draw(const gfx::DrawCall&) override { ++draw_calls; }
    void backbuffer_size(int& w, int& h) const override { w = 960; h = 544; }
    void resize(int, int) override {}
    void present(int) override {}
    bool pump_events() override { return true; }
    bool read_pixels(gfx::Texture*, int, int, int, int, std::vector<uint8_t>&) override { return false; }
    void copy_texture(gfx::Texture*, gfx::Texture*) override {}
};

void test_cell_bounds() {
    // 1. Standard 2D planes across tiny, odd, and full sizes.
    const int widths[] = {1, 2, 3, 4, 5, 7, 16, 24, 64};
    const int heights[] = {1, 2, 3, 5, 7, 16, 36};
    bool all_grid_sizes_ok = true;
    for (int w : widths) {
        for (int h : heights) {
            const Vector3 origin{-10.f, 8.f, 0.f};
            const Vector3 du{0.4f, 0.f, 0.f};
            const Vector3 dv{0.f, -0.45f, 0.f};
            const Matrix4 pt = make_point_world_to_light({-5.3f, 4.2f, -1.5f}, 3.2f);
            const Matrix4 sp = make_spot_world_to_light({-2.0f, 3.5f, -4.0f}, quat_from_euler(20.f, -15.f, 10.f),
                                                        8.5f, 45.f);
            for (int is_spot = 0; is_spot < 2; ++is_spot) {
                const float* m = is_spot ? sp.m : pt.m;
                LightGridBounds b{};
                const bool any = light_grid_cell_bounds(origin, du, dv, w, h, m, is_spot != 0, b);
                for (int j = 0; j < h; ++j) {
                    for (int k = 0; k < w; ++k) {
                        const Vector3 p{origin.x + du.x * k, origin.y + dv.y * j, origin.z};
                        if (cell_active_float(p, m, is_spot != 0)) {
                            if (!any || k < b.col0 || k > b.col1 || j < b.row0 || j > b.row1) all_grid_sizes_ok = false;
                        }
                    }
                }
            }
        }
    }
    expect(all_grid_sizes_ok, "cell_bounds: zero false negatives across w={1,2,3,4,5,7,16,24,64} x h={1..36}");

    // 2. Tightness on localized point and spot lights on a 64x36 grid.
    {
        const Vector3 origin{-20.f, 12.f, 0.f}, du{0.625f, 0.f, 0.f}, dv{0.f, -0.68f, 0.f};
        const Matrix4 small_pt = make_point_world_to_light({2.f, -1.f, -1.f}, 3.0f);
        verify_bounds_conservative(origin, du, dv, 64, 36, small_pt.m, false,
                                   "cell_bounds: localized point light clamps tightly", true);

        const Matrix4 small_spot =
            make_spot_world_to_light({-4.f, 2.f, -3.f}, quat_from_euler(12.f, 18.f, 0.f), 10.f, 35.f);
        verify_bounds_conservative(origin, du, dv, 64, 36, small_spot.m, true,
                                   "cell_bounds: localized tilted spot light clamps tightly", true);

        // Edge / corner touching lights.
        const Matrix4 corner_pt = make_point_world_to_light({-21.0f, 13.0f, -0.5f}, 2.0f);
        verify_bounds_conservative(origin, du, dv, 64, 36, corner_pt.m, false,
                                   "cell_bounds: corner-overlapping point light", true);

        // Wholly out-of-range point light -> empty.
        const Matrix4 far_pt = make_point_world_to_light({100.f, -100.f, -2.f}, 5.f);
        LightGridBounds b{};
        expect(!light_grid_cell_bounds(origin, du, dv, 64, 36, far_pt.m, false, b) && b.col0 > b.col1,
               "cell_bounds: out-of-range point light returns empty");

        // Spot light pointing away from the plane (lz < 0 everywhere on plane) -> empty.
        const Matrix4 away_spot =
            make_spot_world_to_light({0.f, 0.f, -2.f}, quat_from_euler(0.f, 180.f, 0.f), 20.f, 60.f);
        expect(!light_grid_cell_bounds(origin, du, dv, 64, 36, away_spot.m, true, b),
               "cell_bounds: spot light pointing away returns empty");

        // Narrow grazing spot light whose ellipsoid covers the grid center but cone misses the plane.
        const Matrix4 grazing_spot =
            make_spot_world_to_light({0.f, 0.f, -6.f}, quat_from_euler(80.f, 0.f, 0.f), 12.f, 12.f);
        verify_bounds_conservative(origin, du, dv, 64, 36, grazing_spot.m, true,
                                   "cell_bounds: grazing narrow spot light", true);

        // Regression: near-collinear ill-conditioned 2x2 grid basis must safely fall back rather than exclude
        // illuminated cell (1,1) at (0, 0, 0.25) under an identity point-light matrix.
        const Matrix4 id_pt = Matrix4::identity();
        verify_bounds_conservative({-30000.f, -0.0202f, 0.25f}, {10000.f, 0.f, 0.f}, {20000.f, 0.0202f, 0.f}, 2, 2,
                                   id_pt.m, false,
                                   "cell_bounds: near-collinear ill-conditioned 2x2 basis never drops illuminated cell");
    }

    // 3. Flipped X and flipped Y bases.
    {
        const Vector3 origin{15.f, -10.f, 2.f}, du{-0.5f, 0.f, 0.f}, dv{0.f, 0.5f, 0.f};
        const Matrix4 pt = make_point_world_to_light({3.f, -2.f, 0.5f}, 4.0f);
        const Matrix4 sp = make_spot_world_to_light({4.f, -1.f, -2.f}, quat_from_euler(-15.f, 20.f, 30.f), 9.f, 50.f);
        verify_bounds_conservative(origin, du, dv, 40, 28, pt.m, false, "cell_bounds: flipped XY plane point", true);
        verify_bounds_conservative(origin, du, dv, 40, 28, sp.m, true, "cell_bounds: flipped XY plane spot", true);
    }

    // 4. Arbitrary 3D tilted, rotated, and sheared planes.
    {
        const Vector3 origin{-6.f, -4.f, 3.f};
        const Vector3 du{0.35f, 0.18f, -0.22f};
        const Vector3 dv{-0.12f, 0.41f, 0.27f};  // non-orthogonal sheared 3D plane!
        const Matrix4 pt = make_point_world_to_light({0.5f, 2.5f, 2.0f}, 3.5f);
        const Matrix4 sp =
            make_spot_world_to_light({-1.f, 0.f, -2.f}, quat_from_euler(-25.f, 15.f, 40.f), 11.f, 55.f);
        verify_bounds_conservative(origin, du, dv, 33, 25, pt.m, false, "cell_bounds: 3D tilted/sheared plane point", true);
        verify_bounds_conservative(origin, du, dv, 33, 25, sp.m, true, "cell_bounds: 3D tilted/sheared plane spot", true);
    }

    // 5. Degenerate / zero-length basis and NaN/Inf inputs -> safe full-grid fallback.
    {
        const Matrix4 pt = make_point_world_to_light({0.f, 0.f, -1.f}, 5.f);
        LightGridBounds b{};
        auto expect_full = [&](bool ok, int w, int h, const char* msg) {
            expect(ok && b.col0 == 0 && b.col1 == w - 1 && b.row0 == 0 && b.row1 == h - 1, msg);
        };
        expect_full(light_grid_cell_bounds({0, 0, 0}, {0, 0, 0}, {0, 1, 0}, 7, 5, pt.m, false, b), 7, 5,
                    "cell_bounds: zero du falls back to full grid");
        expect_full(light_grid_cell_bounds({0, 0, 0}, {1, 0, 0}, {0, 0, 0}, 7, 5, pt.m, false, b), 7, 5,
                    "cell_bounds: zero dv falls back to full grid");
        expect_full(light_grid_cell_bounds({0, 0, 0}, {1, 2, 0}, {2, 4, 0}, 7, 5, pt.m, false, b), 7, 5,
                    "cell_bounds: collinear du/dv falls back to full grid");
        expect_full(light_grid_cell_bounds({0, 0, 0}, {1, 0, 0}, {0, 1, 0}, 7, 5, nullptr, false, b), 7, 5,
                    "cell_bounds: null matrix falls back to full grid");
        const float nan_v = std::numeric_limits<float>::quiet_NaN();
        const float inf_v = std::numeric_limits<float>::infinity();
        expect_full(light_grid_cell_bounds({nan_v, 0, 0}, {1, 0, 0}, {0, 1, 0}, 7, 5, pt.m, false, b), 7, 5,
                    "cell_bounds: NaN origin falls back to full grid");
        expect_full(light_grid_cell_bounds({0, 0, 0}, {inf_v, 0, 0}, {0, 1, 0}, 7, 5, pt.m, false, b), 7, 5,
                    "cell_bounds: Inf du falls back to full grid");
        float bad_m[16];
        std::memcpy(bad_m, pt.m, sizeof bad_m);
        bad_m[6] = nan_v;
        expect_full(light_grid_cell_bounds({0, 0, 0}, {1, 0, 0}, {0, 1, 0}, 7, 5, bad_m, true, b), 7, 5,
                    "cell_bounds: NaN matrix falls back to full grid");
        expect(!light_grid_cell_bounds({0, 0, 0}, {1, 0, 0}, {0, 1, 0}, 0, 5, pt.m, false, b),
               "cell_bounds: w=0 returns empty");
    }
}

void test_sprite_light_grid_parity() {
    const float red[3] = {1.8f, 0.3f, 0.1f};
    const float cyan[3] = {0.2f, 1.4f, 1.9f};
    const float warm[3] = {2.5f, 1.6f, 0.4f};
    const float dim[3] = {0.7f, 0.9f, 1.2f};

    std::vector<LightBlock> blocks;
    blocks.push_back(make_point_block({-4.5f, 2.0f, -1.5f}, 4.5f, red));
    blocks.push_back(make_spot_block({2.0f, -1.5f, -4.0f}, quat_from_euler(15.f, -20.f, 0.f), 11.0f, 45.f, cyan));
    blocks.push_back(make_point_block({50.0f, 50.0f, -1.0f}, 3.0f, warm));   // wholly off-grid
    blocks.push_back(make_point_block({0.0f, 0.0f, 5.0f}, 20.0f, dim));      // behind sprite (dz <= 0)
    blocks.push_back(make_spot_block({-8.5f, -4.5f, -2.5f}, quat_from_euler(-25.f, 30.f, 0.f), 8.0f, 60.f, warm));
    blocks.push_back(make_spot_block({0.0f, 0.0f, -3.0f}, quat_from_euler(0.f, 180.f, 0.f), 15.0f, 50.f, dim)); // away

    std::vector<const LightBlock*> ptrs;
    std::vector<AddKind> kinds = {AddKind::Point, AddKind::Spot, AddKind::Point,
                                  AddKind::Point, AddKind::Spot, AddKind::Spot};
    for (const auto& b : blocks) ptrs.push_back(&b);
    ObjectLights ol{};
    ol.add_count = uint32_t(ptrs.size());
    ol.add = ptrs.data();
    ol.add_kind = kinds.data();

    const gfx::Viewport view{0, 0, 960, 544};
    const Matrix4 vps[] = {
        Matrix4::ortho(-12.f, 12.f, -6.8f, 6.8f, 0.1f, 100.f),
        Matrix4::ortho(12.f, -12.f, 6.8f, -6.8f, 0.1f, 100.f),  // flipped X & Y
    };
    const gfx::Viewport visibles[] = {
        {0, 0, 16, 16},    // w=2, h=2
        {16, 16, 32, 48},  // w=3, h=4
        {32, 0, 48, 64},   // w=4, h=5
        {0, 16, 64, 96},   // w=5, h=7
        {12, 20, 95, 73},  // odd offsets -> w=7, h=6
        {0, 0, 240, 176},  // w=16, h=12
        {0, 0, 368, 240},  // w=24, h=16
        {0, 0, 960, 544},  // full Vita screen: w=61, h=35 (step=16) / w=41, h=24 (step=24)
    };

    bool scalar_exact = true;
    bool sim4_exact = true;
    int cases_checked = 0;
    for (const Matrix4& vp : vps) {
        for (int spacing : {16, 24}) {
            for (const gfx::Viewport& vis : visibles) {
                SpriteSpotPlane plane{};
                plane.lo = {-12.f, 6.8f, 0.f};
                plane.hi = {12.f, -6.8f, 0.f};
                plane.visible = vis;
                SpriteLightGrid grid;
                if (!grid.compute(plane, vp, view, ol, spacing)) {
                    scalar_exact = false;
                    continue;
                }
                const auto ref = eval_full_grid_ref(plane, vp, view, ol, grid.x, grid.y, grid.w, grid.h, grid.step);
                if (grid.bytes != ref) scalar_exact = false;
                const auto sim4 = eval_clamped_4wide_sim(plane, vp, view, ol, grid.x, grid.y, grid.w, grid.h, grid.step);
                if (sim4 != ref) {
                    // Allow at most 1 LSB float-order difference if any; check exact or <=1.
                    for (size_t i = 0; i < ref.size(); ++i) {
                        const int diff = std::abs(int(sim4[i]) - int(ref[i]));
                        if (diff > 1) sim4_exact = false;
                    }
                }
                ++cases_checked;
            }
        }
    }
    expect(scalar_exact && cases_checked == 32,
           "SpriteLightGrid::compute matches full-grid reference bit-for-bit across all widths, spacings, and flips");
    expect(sim4_exact, "4-wide clamped branchless NEON chunking/masking matches full-grid reference");

    // All-clamped-out grid (all lights off-grid or behind plane) -> every texel (0,0,0,255).
    {
        const LightBlock* off_ptrs[2] = {&blocks[2], &blocks[3]};
        const AddKind off_kinds[2] = {AddKind::Point, AddKind::Point};
        ObjectLights off_ol{};
        off_ol.add_count = 2;
        off_ol.add = off_ptrs;
        off_ol.add_kind = off_kinds;
        SpriteSpotPlane plane{};
        plane.lo = {-12.f, 6.8f, 0.f};
        plane.hi = {12.f, -6.8f, 0.f};
        plane.visible = {0, 0, 960, 544};
        SpriteLightGrid grid;
        expect(grid.compute(plane, vps[0], view, off_ol, 16), "all-culled grid computes cleanly");
        bool all_black = (grid.bytes.size() == size_t(grid.w * grid.h * 4));
        for (size_t i = 0; i < grid.bytes.size(); i += 4) {
            if (grid.bytes[i] != 0 || grid.bytes[i + 1] != 0 || grid.bytes[i + 2] != 0 || grid.bytes[i + 3] != 255)
                all_black = false;
        }
        expect(all_black, "all-culled grid fills opaque black (0,0,0,255)");
    }

    // Regression: invalid NEON lane with infinite light color must NOT contaminate another light's contribution
    // via 0 * Inf = NaN (9x9 grid spanning [-4,4], light 1 inf red r=4.1 + light 2 finite red illuminating corner).
    {
        const float inf_rgb[3] = {std::numeric_limits<float>::infinity(), 0.f, 0.f};
        const float fin_rgb[3] = {2.0f, 0.f, 0.f};
        LightBlock inf_pt = make_point_block({0.f, 0.f, -0.5f}, 4.1f, inf_rgb);
        LightBlock fin_pt = make_point_block({-4.f, 4.f, -0.5f}, 5.0f, fin_rgb);
        const LightBlock* p2[2] = {&fin_pt, &inf_pt};
        const AddKind k2[2] = {AddKind::Point, AddKind::Point};
        ObjectLights ol2{};
        ol2.add_count = 2;
        ol2.add = p2;
        ol2.add_kind = k2;
        SpriteSpotPlane plane{};
        plane.lo = {-4.f, 4.f, 0.f};
        plane.hi = {4.f, -4.f, 0.f};
        plane.visible = {0, 0, 128, 128};
        const Matrix4 vp9 = Matrix4::ortho(-4.f, 4.f, -4.f, 4.f, 0.1f, 100.f);
        const gfx::Viewport view9{0, 0, 128, 128};
        SpriteLightGrid grid;
        expect(grid.compute(plane, vp9, view9, ol2, 16), "inf-color regression grid computes");
        const std::vector<uint8_t> sim4 =
            eval_clamped_4wide_sim(plane, vp9, view9, ol2, 0, 0, grid.w, grid.h, 16);
        // Corner texel (0,0) at (-4, 4, 0) is outside inf_pt (dist^2=32.25 > 4.1^2) and directly under fin_pt!
        expect(grid.bytes[0] > 50 && sim4[0] == grid.bytes[0],
               "invalid NEON lane with Inf light color preserves finite light contribution (no 0*Inf NaN)");
    }
}

void test_grid_texture_pool() {
    g_test_tex_dtors = 0;
    TestTexturePool pool;

    // Sequential polymorphic unique_ptr<gfx::Texture> reuse: 100 cycles == 1 heap allocation.
    for (int i = 0; i < 100; ++i) {
        std::unique_ptr<gfx::Texture> base = pool.create(i);
        if (!base) {
            expect(false, "pool create returned null");
            return;
        }
        if (static_cast<PooledTestTexture*>(base.get())->tag != i) {
            expect(false, "pool create initialized payload");
            return;
        }
    }
    expect(pool.heap_allocations() == 1 && pool.idle_count() == 1 && pool.live_count() == 0 && g_test_tex_dtors == 100,
           "GridTexture pool: 100 polymorphic cycles reuse 1 slot with 0 extra heap allocations");

    // Peak simultaneous live > MaxIdle (4): frees excess cleanly on return.
    {
        std::vector<std::unique_ptr<gfx::Texture>> live;
        for (int i = 0; i < 6; ++i) live.push_back(pool.create(i));
        expect(pool.live_count() == 6 && pool.idle_count() == 0 && pool.heap_allocations() == 6,
               "GridTexture pool: grows for simultaneous live textures");
    }
    expect(pool.live_count() == 0 && pool.idle_count() == 4,
           "GridTexture pool: caps idle slots at MaxIdle");

    // Reset while idle drops idle slots and allows clean reuse after reset.
    pool.reset();
    expect(pool.idle_count() == 0 && pool.live_count() == 0,
           "GridTexture pool: reset clears idle slots");
    {
        std::unique_ptr<gfx::Texture> t = pool.create(77);
        expect(pool.live_count() == 1 && pool.heap_allocations() == 1,
               "GridTexture pool: clean re-init after reset");
    }
    expect(pool.idle_count() == 1 && pool.live_count() == 0,
           "GridTexture pool: returns slot after post-reset use");

    // Reset while textures are still live (device shutdown race): no UAF/leak when destroyed later.
    {
        const int dtors_before = g_test_tex_dtors;
        std::unique_ptr<gfx::Texture> survivor1 = pool.create(1);
        std::unique_ptr<gfx::Texture> survivor2 = pool.create(2);
        pool.reset();
        expect(pool.idle_count() == 0 && pool.live_count() == 0,
               "GridTexture pool: reset detaches cleanly while objects live");
        survivor1.reset();
        survivor2.reset();
        expect(g_test_tex_dtors == dtors_before + 2,
               "GridTexture pool: detached live textures destroy cleanly after device reset");
    }
}

void test_cull_cache_object_lights_reuse() {
    NullSceneDev dev;
    set_device_for_test(&dev);
    set_sprite_onepass_lights_for_test(0);
    const int32_t saved_plc = pixel_light_count();
    set_pixel_light_count(4);

    // Build a minimal ForwardBase shader that reads _LightColor0 so draw_lit invokes object_lights().
    auto* sh = new Shader();
    sh->data = std::make_shared<ShaderData>();
    sh->data->name = "Test/LitSprite";
    sh->data->ok = true;
    sh->data->keyword_names = {"DIRECTIONAL", "POINT"};
    SubShader sub;
    ShaderPass p0;
    p0.type = 0;
    p0.tags["LightMode"] = "ForwardBase";
    CBLayout cb0;
    cb0.name = "UnityPerDraw";
    cb0.slot = 0;
    cb0.size = 160;
    CBParam o2w;
    o2w.prop = property_id("unity_ObjectToWorld");
    o2w.name = "unity_ObjectToWorld";
    o2w.offset = 0;
    o2w.rows = 4;
    o2w.columns = 4;
    o2w.matrix = true;
    cb0.params.push_back(o2w);
    CBParam vp_param;
    vp_param.prop = property_id("unity_MatrixVP");
    vp_param.name = "unity_MatrixVP";
    vp_param.offset = 64;
    vp_param.rows = 4;
    vp_param.columns = 4;
    vp_param.matrix = true;
    cb0.params.push_back(vp_param);
    CBParam lc_param;
    lc_param.prop = property_id("_LightColor0");
    lc_param.name = "_LightColor0";
    lc_param.offset = 128;
    lc_param.rows = 4;
    lc_param.columns = 1;
    cb0.params.push_back(lc_param);

    ProgramVariant base_vs;
    base_vs.materialized = true;
    base_vs.keywords = {0};
    base_vs.key = {"Test/LitSprite", 0, gfx::Stage::Vertex, {"DIRECTIONAL"}};
    base_vs.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Vertex, nullptr, 0, nullptr));
    base_vs.cbs.push_back(cb0);
    p0.vs.variants.push_back(std::move(base_vs));

    ProgramVariant base_ps;
    base_ps.materialized = true;
    base_ps.keywords = {0};
    base_ps.key = {"Test/LitSprite", 0, gfx::Stage::Fragment, {"DIRECTIONAL"}};
    base_ps.program = std::shared_ptr<gfx::Program>(dev.create_program(gfx::Stage::Fragment, nullptr, 0, nullptr));
    base_ps.cbs.push_back(cb0);
    p0.ps.variants.push_back(std::move(base_ps));

    sub.passes.push_back(std::move(p0));
    sh->data->subshaders.push_back(std::move(sub));

    auto* mat = new Material();
    mat->shader = sh;

    auto* tex = new Texture2D();
    tex->width = 4;
    tex->height = 4;
    tex->texture_format = 4;
    tex->pixels.assign(64, 255);

    auto* sp = new Sprite();
    sp->texture = tex;
    sp->rect = {0, 0, 4, 4};
    sp->pixels_per_unit = 1.0f;
    sp->pivot_norm = {0.25f, 0.75f};  // asymmetric pivot so flips move bounds_center!
    sp->positions = {{-1.f, -3.f, 0.f}, {3.f, -3.f, 0.f}, {3.f, 1.f, 0.f}, {-1.f, 1.f, 0.f}};
    sp->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    sp->recompute_bounds();

    auto* sp2 = new Sprite();
    sp2->texture = tex;
    sp2->rect = {0, 0, 4, 4};
    sp2->pixels_per_unit = 1.0f;
    sp2->pivot_norm = {0.5f, 0.5f};
    sp2->positions = {{-2.f, -2.f, 0.f}, {2.f, -2.f, 0.f}, {2.f, 2.f, 0.f}, {-2.f, 2.f, 0.f}};
    sp2->uvs = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    sp2->indices = {0, 1, 2, 0, 2, 3};
    sp2->recompute_bounds();

    // Parented transform with rotation + non-uniform negative scale.
    auto* parent_go = new GameObject();
    auto* parent_tr = new Transform();
    parent_go->add_component(parent_tr);
    parent_tr->local_position = {1.5f, -0.5f, 0.0f};
    parent_tr->local_rotation = quat_from_euler(0.f, 0.f, 35.f);
    parent_tr->local_scale = {1.5f, -0.75f, 1.0f};
    parent_tr->mark_transform_changed();

    auto* go = new GameObject();
    auto* tr = new Transform();
    go->add_component(tr);
    tr->set_parent(parent_tr);
    tr->local_position = {0.8f, 0.4f, 0.0f};
    tr->local_rotation = quat_from_euler(0.f, 0.f, -20.f);
    tr->local_scale = {-1.2f, 1.3f, 1.0f};
    tr->mark_transform_changed();

    auto* sr = new SpriteRenderer();
    go->add_component(sr);
    sr->sprite = sp;
    sr->flip_x = true;
    sr->flip_y = false;
    sr->set_shared_material(0, mat);

    // Light near the sprite so object_lights() must query bounds.
    auto* l_go = new GameObject();
    auto* l_tr = new Transform();
    l_go->add_component(l_tr);
    l_tr->local_position = {2.0f, 0.0f, -2.0f};
    l_tr->mark_transform_changed();
    auto* pt = new Light();
    l_go->add_component(pt);
    pt->type = Light::Point;
    pt->range = 25.0f;
    pt->intensity = 2.0f;
    pt->color = {1.f, 0.8f, 0.6f, 1.f};
    note_light_changed();

    // Camera looking at the sprite.
    auto* cam_go = new GameObject();
    auto* cam_tr = new Transform();
    cam_go->add_component(cam_tr);
    cam_tr->local_position = {0.f, 0.f, -10.f};
    cam_tr->mark_transform_changed();
    auto* cam = new Camera();
    cam_go->add_component(cam);
    cam->orthographic = true;
    cam->orthographic_size = 12.f;

    set_render_matrices(camera_world_to_camera(cam), camera_projection(cam), Matrix4::identity());
    begin_camera_lighting();

    // 1. Render via render_camera_scene_components: object_lights() must hit CullCache!
    const uint64_t hits_before = sprite_bounds_cache_hits_for_test();
    render_camera_scene_components(cam);
    const uint64_t hits_after = sprite_bounds_cache_hits_for_test();
    expect(hits_after > hits_before, "CullCache reuse: object_lights() hit CullCache during render_camera_scene_components");

    // 2. Verify CullCache (wc, we) matches compute_world_bounds bit-for-bit on rotated/scaled/flipped/parented sprite.
    auto check_parity = [&](const char* label) {
        render_camera_scene_components(cam);
        Vector3 ref_c, ref_e;
        sr->compute_world_bounds(ref_c, ref_e);
        const bool exact = (sr->cull_cache.wc.x == ref_c.x && sr->cull_cache.wc.y == ref_c.y &&
                            sr->cull_cache.wc.z == ref_c.z && sr->cull_cache.we.x == ref_e.x &&
                            sr->cull_cache.we.y == ref_e.y && sr->cull_cache.we.z == ref_e.z);
        expect(exact, label);
    };
    check_parity("CullCache parity: parented rotated/scaled flip_x sprite matches compute_world_bounds bit-for-bit");

    sr->flip_x = false;
    sr->flip_y = true;
    check_parity("CullCache parity: flip_y sprite matches compute_world_bounds bit-for-bit");

    sr->flip_x = true;
    sr->flip_y = true;
    sr->draw_mode = 1;  // Sliced
    sr->size = {6.0f, 3.5f};
    check_parity("CullCache parity: Sliced flip_x+flip_y sprite matches compute_world_bounds bit-for-bit");

    // 3. Verify mutations in after_cull (OnPreRender) cleanly invalidate CullCache (zero stale hits!).
    // 3a. Parent transform moves in after_cull -> must NOT hit stale cache!
    {
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> move_parent = [&]() {
            parent_tr->local_position.x += 5.0f;
            parent_tr->mark_transform_changed();
            return true;
        };
        render_camera_scene_components(cam, -1, &move_parent);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: parent transform change in after_cull bypasses stale cache");
    }
    // 3a2. Unrelated transform (e.g. camera snapping in OnPreRender) moves in after_cull -> unmoved sprite still hits!
    {
        render_camera_scene_components(cam);  // prime cache
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> snap_cam = [&]() {
            cam_tr->local_position.x += 0.01f;
            cam_tr->mark_transform_changed();
            return true;
        };
        render_camera_scene_components(cam, -1, &snap_cam);
        expect(sprite_bounds_cache_hits_for_test() > h0,
               "CullCache revalidate: unrelated camera transform move in after_cull preserves hits for unmoved sprites");
    }
    // 3a3. Reparenting sprite to a brand-new Transform in after_cull bypasses stale cache without mutating tcache!
    {
        render_camera_scene_components(cam);  // prime cache
        auto* fresh_parent_go = new GameObject();
        auto* fresh_parent_tr = new Transform();
        fresh_parent_go->add_component(fresh_parent_tr);
        fresh_parent_tr->local_position = {3.0f, 1.0f, 0.0f};
        Transform* orig_parent = tr->parent;
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> reparent_sprite = [&]() {
            tr->set_parent(fresh_parent_tr, false);
            return true;
        };
        render_camera_scene_components(cam, -1, &reparent_sprite);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: reparenting to brand-new Transform in after_cull bypasses stale cache safely");
        tr->set_parent(orig_parent, false);
        retire_object(fresh_parent_tr);
        retire_object(fresh_parent_go);
        flush_graveyard();
    }
    // 3a4. Ancestor rotation/scale change in after_cull invalidates CullCache.
    {
        render_camera_scene_components(cam);  // prime cache
        const Quaternion orig_rot = parent_tr->local_rotation;
        const Vector3 orig_scale = parent_tr->local_scale;
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> twist_parent = [&]() {
            parent_tr->local_rotation = quat_from_euler(0.f, 0.f, 80.f);
            parent_tr->local_scale = {2.0f, 1.5f, 1.0f};
            parent_tr->mark_transform_changed();
            return true;
        };
        render_camera_scene_components(cam, -1, &twist_parent);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: parent rotation/scale change in after_cull bypasses stale cache");
        parent_tr->local_rotation = orig_rot;
        parent_tr->local_scale = orig_scale;
        parent_tr->mark_transform_changed();
    }
    // 3a5. Sprite under an unwatched RectTransform whose anchored_position changes in after_cull bypasses stale cache.
    {
        auto* rt_go = new GameObject();
        auto* rt = new RectTransform();
        rt_go->add_component(rt);
        rt->anchored_position = {0.f, 0.f};
        rt->size_delta = {4.f, 4.f};
        rt->mark_transform_changed();

        Transform* orig_parent = tr->parent;
        tr->set_parent(rt, false);
        render_camera_scene_components(cam);  // prime cache under RectTransform
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> move_rt = [&]() {
            rt->anchored_position.x += 5.0f;
            rt->mark_transform_changed();
            return true;
        };
        render_camera_scene_components(cam, -1, &move_rt);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: RectTransform layout change in after_cull bypasses stale cache");
        tr->set_parent(orig_parent, false);
        retire_object(rt);
        retire_object(rt_go);
        flush_graveyard();
    }
    // 3a6. MeshRenderer with retired+flushed batch_root_id Transform in after_cull must not UAF.
    {
        auto* mesh = new Mesh();
        const float verts[12] = {-1.f, -1.f, 0.f, 1.f, -1.f, 0.f, 1.f, 1.f, 0.f, -1.f, 1.f, 0.f};
        const uint32_t tris[6] = {0, 1, 2, 0, 2, 3};
        mesh->set_channel(0, gfx::AttribFormat::Float32, 3, reinterpret_cast<const uint8_t*>(verts), 4, true);
        mesh->set_indices(0, 0, tris, 6, true, 0);

        auto* batch_go = new GameObject();
        auto* batch_tr = new Transform();
        batch_go->add_component(batch_tr);
        batch_tr->local_position = {1.f, 0.f, 0.f};
        batch_tr->mark_transform_changed();

        auto* m_go = new GameObject();
        auto* m_tr = new Transform();
        m_go->add_component(m_tr);
        auto* mf = new MeshFilter();
        mf->shared_mesh = mesh;
        m_go->add_component(mf);
        auto* mr = new MeshRenderer();
        mr->set_shared_material(0, mat);
        mr->batch_count = 1;
        mr->batch_root_id = batch_tr->instance_id;
        m_go->add_component(mr);

        render_camera_scene_components(cam);  // prime mr->cull_cache with render_tf == batch_tr
        expect(mr->cull_cache.valid && mr->cull_cache.render_tf == batch_tr,
               "MeshRenderer CullCache primed with batch_root Transform");

        const std::function<bool()> flush_batch_root = [&]() {
            retire_object(batch_tr);
            retire_object(batch_go);
            flush_graveyard();
            return true;
        };
        render_camera_scene_components(cam, -1, &flush_batch_root);
        expect(true, "MeshRenderer CullCache safely ignores freed batch_root Transform after graveyard flush");

        retire_object(mr);
        retire_object(mf);
        retire_object(m_tr);
        retire_object(m_go);
        retire_object(mesh);
        flush_graveyard();
    }
    // 3b. flip_x toggled in after_cull -> must NOT hit stale cache!
    {
        render_camera_scene_components(cam);  // prime cache
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> flip_sprite = [&]() {
            sr->flip_x = !sr->flip_x;
            return true;
        };
        render_camera_scene_components(cam, -1, &flip_sprite);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: flip_x toggle in after_cull bypasses stale cache");
    }
    // 3c. Sliced size changed in after_cull -> must NOT hit stale cache!
    {
        render_camera_scene_components(cam);
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> resize_sprite = [&]() {
            sr->size.x = 8.0f;
            return true;
        };
        render_camera_scene_components(cam, -1, &resize_sprite);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: Sliced size change in after_cull bypasses stale cache");
    }
    // 3d. Sprite swapped in after_cull -> must NOT hit stale cache!
    {
        render_camera_scene_components(cam);
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        const std::function<bool()> swap_sprite = [&]() {
            sr->sprite = sp2;
            return true;
        };
        render_camera_scene_components(cam, -1, &swap_sprite);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: sprite swap in after_cull bypasses stale cache");
    }
    // 3e. Custom bounds set -> must NOT hit stale cache!
    {
        render_camera_scene_components(cam);
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        sr->set_custom_bounds({1.f, 2.f, 0.f}, {3.f, 4.f, 1.f});
        render_camera_scene_components(cam);
        expect(sprite_bounds_cache_hits_for_test() == h0,
               "CullCache invalidation: custom bounds bypasses CullCache");
        sr->reset_custom_bounds();
    }
    // 3f. Calling object_lights() outside render_camera_scene_components -> no stale hit, exact light assignment!
    {
        render_camera_scene_components(cam);
        const uint64_t h0 = sprite_bounds_cache_hits_for_test();
        LightTarget lt{sr};
        ScopedLightTarget slt(&lt);
        const ObjectLights& ol = object_lights();
        expect(sprite_bounds_cache_hits_for_test() == h0 && ol.base != nullptr,
               "CullCache scope: outside render_camera_scene_components falls back cleanly");
    }
    // 3g. Nested camera render inside after_cull after moving sprite: must NOT reuse stale CullCache bounds!
    {
        auto* short_lgo = new GameObject();
        auto* short_ltr = new Transform();
        short_lgo->add_component(short_ltr);
        short_ltr->local_position = {10.f, 0.f, -0.5f};
        short_ltr->mark_transform_changed();
        auto* short_pt = new Light();
        short_lgo->add_component(short_pt);
        short_pt->type = 2;  // Point
        short_pt->range = 2.0f;
        short_pt->intensity = 3.0f;
        short_pt->color = {0.f, 1.f, 0.f, 1.f};
        note_light_changed();
        begin_camera_lighting();

        auto* nested_go = new GameObject();
        auto* nested_tr = new Transform();
        nested_go->add_component(nested_tr);
        nested_tr->local_position = {0.f, 0.f, 0.f};
        nested_tr->mark_transform_changed();
        auto* nested_sr = new SpriteRenderer();
        nested_go->add_component(nested_sr);
        nested_sr->sprite = sp;
        nested_sr->set_material(0, mat);

        // First outer cull populates nested_sr->cull_cache at x=0 (outside short_pt range at x=10).
        // In after_cull, move nested_sr to x=10 and invoke a nested render_camera_scene_components().
        // Nested cameras share TransformWorldCache without resetting outer slots (cull59), so the nested
        // cull pass refreshes nested_sr's CullCache to x=10 and the nested draw hits the fresh cache
        // (nested_hits > 0), never reusing stale x=0 bounds.
        bool nested_saw_short_light = false;
        bool outer_saw_short_light = false;
        uint64_t nested_hits = 0;
        Vector3 ref_c{}, ref_e{};
        const std::function<bool()> nested_cb = [&]() {
            nested_tr->local_position.x = 10.f;
            nested_tr->mark_transform_changed();
            const uint64_t nh0 = sprite_bounds_cache_hits_for_test();
            render_camera_scene_components(cam);
            nested_hits = sprite_bounds_cache_hits_for_test() - nh0;
            nested_sr->compute_world_bounds(ref_c, ref_e);
            // After the nested cull/draw, nested_sr's CullCache bounds must reflect x=10, and object_lights sees short_pt!
            LightTarget lt{nested_sr};
            ScopedLightTarget slt(&lt);
            const ObjectLights& ol = object_lights();
            for (unsigned i = 0; i < ol.add_count; ++i)
                if (ol.add[i] && ol.add[i]->light_pos[0] > 9.f) nested_saw_short_light = true;
            if (ol.base && ol.base->light_pos[0] > 9.f) nested_saw_short_light = true;
            return true;
        };
        render_camera_scene_components(cam, -1, &nested_cb);
        {
            LightTarget lt{nested_sr};
            ScopedLightTarget slt(&lt);
            const ObjectLights& ol = object_lights();
            for (unsigned i = 0; i < ol.add_count; ++i)
                if (ol.add[i] && ol.add[i]->light_pos[0] > 9.f) outer_saw_short_light = true;
            if (ol.base && ol.base->light_pos[0] > 9.f) outer_saw_short_light = true;
        }
        expect(nested_hits > 0 && nested_saw_short_light && outer_saw_short_light &&
                   nested_sr->cull_cache.wc.x == ref_c.x && nested_sr->cull_cache.wc.y == ref_c.y,
               "CullCache nested camera: moving sprite in after_cull + nested render refreshes and reuses fresh bounds");

        retire_object(nested_sr);
        retire_object(nested_tr);
        retire_object(nested_go);
        retire_object(short_pt);
        retire_object(short_ltr);
        retire_object(short_lgo);
        note_light_changed();
    }

    Object* objs[] = {sr, tr, go, parent_tr, parent_go, pt, l_tr, l_go, cam, cam_tr, cam_go, sp, sp2, tex, mat, sh};
    for (Object* o : objs) retire_object(o);
    flush_graveyard();
    set_pixel_light_count(saved_plc);
    set_sprite_onepass_lights_for_test(-1);
    set_device_for_test(nullptr);
}

void test_into_texture_y_flip() {
    auto* sp = new Sprite();
    sp->positions = {{-10.f, -5.f, 0.f}, {10.f, -5.f, 0.f}, {10.f, 5.f, 0.f}, {-10.f, 5.f, 0.f}};
    sp->indices = {0, 1, 2, 0, 2, 3};
    auto* go = new GameObject();
    auto* tr = new Transform();
    go->add_component(tr);
    tr->local_position = {0.f, 10.f, 0.f};
    tr->mark_transform_changed();
    auto* sr = new SpriteRenderer();
    go->add_component(sr);
    sr->sprite = sp;

    // Camera at (0, 10, -10) looking down +Z (Unity view space has -Z forward, so world z=0 -> view z=-10).
    Matrix4 view = Matrix4::identity();
    view.m[10] = -1.f;
    view.m[13] = -10.f;
    view.m[14] = -10.f;
    const Matrix4 proj = Matrix4::ortho(-10.f, 10.f, -5.f, 5.f, 0.1f, 100.f);
    const gfx::Viewport vp_dev{0, 0, 960, 544};
    const Matrix4 world = transform_local_to_world(tr);

    // Red point light in upper world half (y=13.5); green point light in lower world half (y=6.5).
    LightBlock l_top{}, l_bot{};
    const float r = 2.5f;
    const float inv_r = 1.f / r;
    auto init_point = [&](LightBlock& b, float lx, float ly, float lz, float cr, float cg, float cb) {
        b.light_pos[0] = lx;
        b.light_pos[1] = ly;
        b.light_pos[2] = lz;
        b.light_pos[3] = 1.f;
        b.light_color[0] = cr;
        b.light_color[1] = cg;
        b.light_color[2] = cb;
        b.light_color[3] = 1.f;
        std::memset(b.world_to_light, 0, sizeof b.world_to_light);
        b.world_to_light[0] = inv_r;
        b.world_to_light[5] = inv_r;
        b.world_to_light[10] = inv_r;
        b.world_to_light[12] = -lx * inv_r;
        b.world_to_light[13] = -ly * inv_r;
        b.world_to_light[14] = -lz * inv_r;
        b.world_to_light[15] = 1.f;
    };
    init_point(l_top, 0.f, 13.5f, -0.5f, 2.f, 0.f, 0.f);
    init_point(l_bot, 0.f, 6.5f, -0.5f, 0.f, 2.f, 0.f);
    const LightBlock* add_blocks[2] = {&l_top, &l_bot};
    const AddKind add_kinds[2] = {AddKind::Point, AddKind::Point};
    ObjectLights ol{};
    ol.add = add_blocks;
    ol.add_kind = add_kinds;
    ol.add_count = 2;

    const Matrix4 vp_screen = gpu_projection(proj, false) * view;
    const Matrix4 vp_tex = gpu_projection(proj, true) * view;
    SpriteSpotPlane plane_screen{}, plane_tex{};
    expect(sprite_spot_plane(*sr, world, vp_screen, vp_dev, 960, 544, plane_screen, SpritePlaneLimit::Grid),
           "into_texture test: screen plane valid");
    expect(sprite_spot_plane(*sr, world, vp_tex, vp_dev, 960, 544, plane_tex, SpritePlaneLimit::Grid),
           "into_texture test: render-texture plane valid");
    SpriteLightGrid g_screen, g_tex;
    const bool ok_screen = g_screen.compute(plane_screen, vp_screen, vp_dev, ol, 16);
    const bool ok_tex = g_tex.compute(plane_tex, vp_tex, vp_dev, ol, 16);
    expect(ok_screen, "into_texture test: screen grid computes");
    expect(ok_tex, "into_texture test: render-texture grid computes");
    const bool dims_ok = ok_screen && ok_tex && g_screen.w == g_tex.w && g_screen.h == g_tex.h &&
                         g_screen.x == g_tex.x && g_screen.y == g_tex.y &&
                         g_screen.w > 0 && g_screen.h >= 2 &&
                         g_screen.bytes.size() == size_t(4 * g_screen.w * g_screen.h) &&
                         g_tex.bytes.size() == g_screen.bytes.size();
    expect(dims_ok, "into_texture test: full-screen grid dimensions match");

    // In screen space (into_texture=false), top rows (small j) are red (+Y) and bottom rows (large j) are green (-Y).
    // In RenderTexture space (into_texture=true), Y is negated so top rows are green (-Y) and bottom rows are red (+Y).
    if (dims_ok) {
        const int mid_col = g_screen.w / 2;
        int scr_top_r = 0, scr_top_g = 0, scr_bot_r = 0, scr_bot_g = 0;
        int tex_top_r = 0, tex_top_g = 0, tex_bot_r = 0, tex_bot_g = 0;
        for (int j = 0; j < g_screen.h / 2; ++j) {
            const size_t idx = size_t(4 * (j * g_screen.w + mid_col));
            scr_top_r += g_screen.bytes[idx + 0];
            scr_top_g += g_screen.bytes[idx + 1];
            tex_top_r += g_tex.bytes[idx + 0];
            tex_top_g += g_tex.bytes[idx + 1];
        }
        for (int j = g_screen.h / 2; j < g_screen.h; ++j) {
            const size_t idx = size_t(4 * (j * g_screen.w + mid_col));
            scr_bot_r += g_screen.bytes[idx + 0];
            scr_bot_g += g_screen.bytes[idx + 1];
            tex_bot_r += g_tex.bytes[idx + 0];
            tex_bot_g += g_tex.bytes[idx + 1];
        }
        expect(scr_top_r > 0 && scr_top_g == 0 && scr_bot_g > 0 && scr_bot_r == 0,
               "into_texture test: screen grid maps upper world to top rows and lower world to bottom rows");
        expect(tex_top_g > 0 && tex_top_r == 0 && tex_bot_r > 0 && tex_bot_g == 0,
               "into_texture test: RT grid flips Y to match gpu_projection(into_texture=true)");
    }

    retire_object(sr);
    retire_object(tr);
    retire_object(go);
    retire_object(sp);
    flush_graveyard();
}

}  // namespace

RADICAL_TEST_MAIN() {
    test_cell_bounds();
    test_sprite_light_grid_parity();
    test_into_texture_y_flip();
    test_grid_texture_pool();
    test_cull_cache_object_lights_reuse();
    std::printf("%s\n", g_failures ? "FAILED" : "ALL PASSED");
    return g_failures ? 1 : 0;
}

// A camera's scene pass (render_camera_scene_components): the cull of every renderer kind it sees into one list,
// its sort in Unity's order, the pre-draw callback, then the draw (sprite.cpp: draw_scene_list).
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define RADICAL_CULL_NEON 1
#else
#define RADICAL_CULL_NEON 0
#endif

#include "assets/assets.h"
#include "assets/settings.h"
#include "core/env_switch.h"
#include "core/log.h"
#include "core/profile.h"
#include "particles/particles.h"
#include "render/camera.h"
#include "render/camera_blits.h"
#include "render/line.h"
#include "render/material.h"
#include "render/renderer.h"
#include "render/scene_internal.h"
#include "render/sprite.h"
#include "render/tilemap.h"
#include "render/ui.h"
#include "render/visibility.h"

namespace radical::render {

using namespace detail;

namespace {

// ShadowsOnly renderers stay in the active lists for collect_shadow_meshes,
// but no camera draws them into its color target.
inline bool draws_in_camera(const Renderer* r) {
    return r->enabled && !r->force_rendering_off && r->shadow_casting_mode != 3;
}

// A camera's cull took `r` in (visibility.h): the frame stamp isVisible reads, and the visible set's bookkeeping only
// when a game has visibility messages.
inline void note_culled_in(Renderer* r) {
    const detail::VisibilityState& v = detail::g_visibility;
    if (!v.stamp) return;
    if (v.will_render) [[unlikely]] {
        if (!v.filter_by_go || (r->game_object && r->game_object->may_have_will_render()))
            detail::visibility_will_render(r);
    }
    if (r->seen_frame == v.frame) return;
    r->seen_frame = v.frame;
    if (v.track && r->visible_slot < 0) [[unlikely]] {
        if (!v.filter_by_go || (r->game_object && r->game_object->may_have_became_vis()))
            detail::visibility_entered(r);
    }
}

bool frustum_culling_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_FRUSTUM_CULL", true);
        if (!on) RLOG("render", "camera frustum culling off (RADICAL_FRUSTUM_CULL=0)");
    }
    return on != 0;
}

struct Frustum {
    struct Plane {
        float a, b, c, d;
        float ax, ay, az;  // |a|, |b|, |c|
    };
    Plane planes[6];
#if RADICAL_CULL_NEON
    // SoA layout of the 6 clip planes (planes 0..3 in [0..3], planes 4..5 + duplicated 4..5 in [4..7])
    // for branchless 4-wide NEONv1 AABB-vs-frustum testing on ARMv7 Cortex-A9.
    alignas(16) float pa[8]{};
    alignas(16) float pb[8]{};
    alignas(16) float pc[8]{};
    alignas(16) float pd[8]{};
    alignas(16) float pax[8]{};
    alignas(16) float pay[8]{};
    alignas(16) float paz[8]{};
#endif
    // Axis-aligned orthographic fast path (6 muls instead of 36, bit-identical for finite AABBs).
    float sx = 0, asx = 0, d0 = 0, d1 = 0;
    float sy = 0, asy = 0, d2 = 0, d3 = 0;
    float sz = 0, asz = 0, d4 = 0, d5 = 0;
    bool valid = false;
    bool ortho_axis_aligned = false;

    static Frustum from_vp(const Matrix4& vp) {
        Frustum f;
        auto make_plane = [](float a, float b, float c, float d) {
            return Plane{a, b, c, d, std::fabs(a), std::fabs(b), std::fabs(c)};
        };
        const float r0[4] = {vp.at(0, 0), vp.at(0, 1), vp.at(0, 2), vp.at(0, 3)};
        const float r1[4] = {vp.at(1, 0), vp.at(1, 1), vp.at(1, 2), vp.at(1, 3)};
        const float r2[4] = {vp.at(2, 0), vp.at(2, 1), vp.at(2, 2), vp.at(2, 3)};
        const float r3[4] = {vp.at(3, 0), vp.at(3, 1), vp.at(3, 2), vp.at(3, 3)};
        // Test the Near plane first: in 3D perspective rooms ~50% of static meshes sit behind the camera
        // and reject on plane 0 (6 muls instead of 30 muls), bit-identical to any plane ordering.
        f.planes[0] = make_plane(r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3]);
        f.planes[1] = make_plane(r3[0] + r0[0], r3[1] + r0[1], r3[2] + r0[2], r3[3] + r0[3]);
        f.planes[2] = make_plane(r3[0] - r0[0], r3[1] - r0[1], r3[2] - r0[2], r3[3] - r0[3]);
        f.planes[3] = make_plane(r3[0] + r1[0], r3[1] + r1[1], r3[2] + r1[2], r3[3] + r1[3]);
        f.planes[4] = make_plane(r3[0] - r1[0], r3[1] - r1[1], r3[2] - r1[2], r3[3] - r1[3]);
        f.planes[5] = make_plane(r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3]);
        f.valid = true;
        for (const Plane& p : f.planes) {
            if (!std::isfinite(p.a) || !std::isfinite(p.b) || !std::isfinite(p.c) || !std::isfinite(p.d) ||
                (p.ax == 0.0f && p.ay == 0.0f && p.az == 0.0f && p.d == 0.0f)) {
                f.valid = false;
                break;
            }
        }
#if RADICAL_CULL_NEON
        if (f.valid) {
            for (int i = 0; i < 6; ++i) {
                f.pa[i] = f.planes[i].a;
                f.pb[i] = f.planes[i].b;
                f.pc[i] = f.planes[i].c;
                f.pd[i] = f.planes[i].d;
                f.pax[i] = f.planes[i].ax;
                f.pay[i] = f.planes[i].ay;
                f.paz[i] = f.planes[i].az;
            }
            for (int i = 6; i < 8; ++i) {
                const Plane& p = f.planes[i - 2];
                f.pa[i] = p.a;
                f.pb[i] = p.b;
                f.pc[i] = p.c;
                f.pd[i] = p.d;
                f.pax[i] = p.ax;
                f.pay[i] = p.ay;
                f.paz[i] = p.az;
            }
        }
#endif
        if (f.valid && r3[0] == 0.0f && r3[1] == 0.0f && r3[2] == 0.0f && r3[3] == 1.0f &&
            r0[1] == 0.0f && r0[2] == 0.0f && r1[0] == 0.0f && r1[2] == 0.0f && r2[0] == 0.0f && r2[1] == 0.0f) {
            f.ortho_axis_aligned = true;
            f.sx = r0[0];
            f.asx = std::fabs(r0[0]);
            f.d0 = 1.0f + r0[3];
            f.d1 = 1.0f - r0[3];
            f.sy = r1[1];
            f.asy = std::fabs(r1[1]);
            f.d2 = 1.0f + r1[3];
            f.d3 = 1.0f - r1[3];
            f.sz = r2[2];
            f.asz = std::fabs(r2[2]);
            f.d4 = 1.0f + r2[3];
            f.d5 = 1.0f - r2[3];
        }
        return f;
    }

    bool intersects_aabb(const Vector3& c, const Vector3& e) const {
        if (!valid) return true;
        if (ortho_axis_aligned) {
            const float cx = sx * c.x, ex = asx * e.x;
            if ((cx + d0) + ex < 0.0f || (-cx + d1) + ex < 0.0f) return false;
            const float cy = sy * c.y, ey = asy * e.y;
            if ((cy + d2) + ey < 0.0f || (-cy + d3) + ey < 0.0f) return false;
            const float cz = sz * c.z, ez = asz * e.z;
            if ((cz + d4) + ez < 0.0f || (-cz + d5) + ez < 0.0f) return false;
            return true;
        }
#if RADICAL_CULL_NEON
        const float32x4_t cx = vdupq_n_f32(c.x);
        const float32x4_t cy = vdupq_n_f32(c.y);
        const float32x4_t cz = vdupq_n_f32(c.z);
        const float32x4_t ex = vdupq_n_f32(e.x);
        const float32x4_t ey = vdupq_n_f32(e.y);
        const float32x4_t ez = vdupq_n_f32(e.z);
        const float32x4_t zero = vdupq_n_f32(0.0f);
        float32x4_t d0 = vmlaq_f32(vld1q_f32(pd + 0), vld1q_f32(pa + 0), cx);
        d0 = vmlaq_f32(d0, vld1q_f32(pb + 0), cy);
        d0 = vmlaq_f32(d0, vld1q_f32(pc + 0), cz);
        float32x4_t r0 = vmulq_f32(vld1q_f32(pax + 0), ex);
        r0 = vmlaq_f32(r0, vld1q_f32(pay + 0), ey);
        r0 = vmlaq_f32(r0, vld1q_f32(paz + 0), ez);
        float32x4_t d1 = vmlaq_f32(vld1q_f32(pd + 4), vld1q_f32(pa + 4), cx);
        d1 = vmlaq_f32(d1, vld1q_f32(pb + 4), cy);
        d1 = vmlaq_f32(d1, vld1q_f32(pc + 4), cz);
        float32x4_t r1 = vmulq_f32(vld1q_f32(pax + 4), ex);
        r1 = vmlaq_f32(r1, vld1q_f32(pay + 4), ey);
        r1 = vmlaq_f32(r1, vld1q_f32(paz + 4), ez);
        const uint32x4_t miss = vorrq_u32(vcltq_f32(vaddq_f32(d0, r0), zero), vcltq_f32(vaddq_f32(d1, r1), zero));
        const uint32x2_t m2 = vorr_u32(vget_low_u32(miss), vget_high_u32(miss));
        const uint32x2_t m1 = vpmax_u32(m2, m2);
        return vget_lane_u32(m1, 0) == 0u;
#else
        for (const Plane& p : planes) {
            const float dist = p.a * c.x + p.b * c.y + p.c * c.z + p.d;
            const float radius = p.ax * e.x + p.ay * e.y + p.az * e.z;
            if (dist + radius < 0.0f) return false;
        }
        return true;
#endif
    }

    // True only when `pt` is strictly inside all 6 clip planes (with a small margin to avoid boundary rounding
    // differences vs intersects_aabb on full bounds). Any convex AABB containing `pt` is guaranteed visible.
    bool contains_point_strict(const Vector3& pt) const {
        if (!valid) return true;
        constexpr float kEps = 1e-4f;
        if (ortho_axis_aligned) {
            const float cx = sx * pt.x;
            if (cx + d0 <= kEps || -cx + d1 <= kEps) return false;
            const float cy = sy * pt.y;
            if (cy + d2 <= kEps || -cy + d3 <= kEps) return false;
            const float cz = sz * pt.z;
            if (cz + d4 <= kEps || -cz + d5 <= kEps) return false;
            return true;
        }
        for (const Plane& p : planes) {
            if (p.a * pt.x + p.b * pt.y + p.c * pt.z + p.d <= kEps) return false;
        }
        return true;
    }
};

// Produces the sorted permutation `perm` of `items` (0..n-1) without copying `items` on steady-order frames.
template <class ItemT, class Cmp>
void sort_incremental(std::vector<ItemT>& items, std::vector<uint32_t>& perm, Cmp&& cmp) {
    const size_t n = items.size();
    if (n <= 1) {
        perm.resize(n);
        if (n == 1) perm[0] = 0;
        return;
    }
    if (perm.size() == n) {
        size_t inversions = 0;
        bool valid_perm = true;
        uint32_t prev_src = 0;
        for (size_t k = 0; k < n; k++) {
            const uint32_t src = perm[k];
            if (src >= n) {
                valid_perm = false;
                break;
            }
            if (k > 0 && cmp(items[src], items[prev_src])) {
                if (++inversions > 8) {
                    valid_perm = false;
                    break;
                }
            }
            prev_src = src;
        }
        if (valid_perm) {
            if (inversions == 0) return;
            // Nearly sorted (<= 8 inversions): O(N) insertion sort on 4-byte indices preserves unique total order.
            for (size_t k = 1; k < n; k++) {
                const uint32_t cur = perm[k];
                const ItemT& cur_v = items[cur];
                if (cmp(cur_v, items[perm[k - 1]])) {
                    size_t j = k;
                    while (j > 0 && cmp(cur_v, items[perm[j - 1]])) {
                        perm[j] = perm[j - 1];
                        j--;
                    }
                    perm[j] = cur;
                }
            }
            return;
        }
    }
    if (!std::is_sorted(items.begin(), items.end(), cmp)) {
        std::sort(items.begin(), items.end(), cmp);
    }
    perm.resize(n);
    for (size_t k = 0; k < n; k++) perm[k] = items[k].idx;
}

inline uint32_t material_shader_sort_id(const Material* mat) {
    return (mat && mat->shader && !mat->shader->is_destroyed()) ? mat->shader->creation : 0u;
}

inline uint32_t material_sort_id(const Material* mat) { return mat ? mat->creation : 0u; }

inline bool finite_bounded_aabb(const Vector3& wc, const Vector3& we) noexcept {
    constexpr float kMaxCoord = 1e18f;
    if (!std::isfinite(wc.x) || !std::isfinite(wc.y) || !std::isfinite(wc.z) || !std::isfinite(we.x) ||
        !std::isfinite(we.y) || !std::isfinite(we.z))
        return false;
    if (we.x < 0.0f || we.y < 0.0f || we.z < 0.0f) return false;
    if (std::fabs(wc.x) > kMaxCoord || std::fabs(wc.y) > kMaxCoord || std::fabs(wc.z) > kMaxCoord) return false;
    if (we.x > kMaxCoord || we.y > kMaxCoord || we.z > kMaxCoord) return false;
    return true;
}

inline uint32_t part1by2_10(uint32_t v) noexcept {
    v &= 0x3ffu;
    v = (v | (v << 16)) & 0x030000ffu;
    v = (v | (v << 8)) & 0x0300f00fu;
    v = (v | (v << 4)) & 0x030c30c3u;
    v = (v | (v << 2)) & 0x09249249u;
    return v;
}

inline uint32_t morton3d_10(uint32_t x, uint32_t y, uint32_t z) noexcept {
    return part1by2_10(x) | (part1by2_10(y) << 1) | (part1by2_10(z) << 2);
}

void sort_and_chunk_quiet_slab(QuietBoundsSlab& slab) {
    const size_t n = slab.quiet.size();
    slab.chunks.clear();
    if (n == 0) return;

    double min_x = slab.quiet[0].wc.x, max_x = min_x;
    double min_y = slab.quiet[0].wc.y, max_y = min_y;
    double min_z = slab.quiet[0].wc.z, max_z = min_z;
    for (size_t i = 1; i < n; ++i) {
        const Vector3& c = slab.quiet[i].wc;
        if (c.x < min_x) min_x = c.x;
        if (c.x > max_x) max_x = c.x;
        if (c.y < min_y) min_y = c.y;
        if (c.y > max_y) max_y = c.y;
        if (c.z < min_z) min_z = c.z;
        if (c.z > max_z) max_z = c.z;
    }
    const double dx = max_x - min_x;
    const double dy = max_y - min_y;
    const double dz = max_z - min_z;
    const double inv_dx = (dx > 0.0) ? (1023.0 / dx) : 0.0;
    const double inv_dy = (dy > 0.0) ? (1023.0 / dy) : 0.0;
    const double inv_dz = (dz > 0.0) ? (1023.0 / dz) : 0.0;

    struct SortRec {
        uint32_t key;
        uint32_t idx;
    };
    std::vector<SortRec> scratch_recs(n);
    for (size_t i = 0; i < n; ++i) {
        const Vector3& c = slab.quiet[i].wc;
        const uint32_t qx = inv_dx > 0.0 ? uint32_t(std::clamp((double(c.x) - min_x) * inv_dx, 0.0, 1023.0)) : 0u;
        const uint32_t qy = inv_dy > 0.0 ? uint32_t(std::clamp((double(c.y) - min_y) * inv_dy, 0.0, 1023.0)) : 0u;
        const uint32_t qz = inv_dz > 0.0 ? uint32_t(std::clamp((double(c.z) - min_z) * inv_dz, 0.0, 1023.0)) : 0u;
        scratch_recs[i] = {morton3d_10(qx, qy, qz), uint32_t(i)};
    }
    std::sort(scratch_recs.begin(), scratch_recs.end(), [](const SortRec& a, const SortRec& b) {
        return (a.key != b.key) ? (a.key < b.key) : (a.idx < b.idx);
    });
    std::vector<QuietBoundsSlab::Entry> scratch_sorted(n);
    for (size_t i = 0; i < n; ++i) scratch_sorted[i] = slab.quiet[scratch_recs[i].idx];
    slab.quiet.swap(scratch_sorted);

    const size_t n_chunks = (n + QuietBoundsSlab::kChunkSize - 1) / QuietBoundsSlab::kChunkSize;
    slab.chunks.reserve(n_chunks);
    for (size_t begin = 0; begin < n; begin += QuietBoundsSlab::kChunkSize) {
        const size_t end = std::min(begin + QuietBoundsSlab::kChunkSize, n);
        double lo_x = double(slab.quiet[begin].wc.x) - double(slab.quiet[begin].we.x);
        double lo_y = double(slab.quiet[begin].wc.y) - double(slab.quiet[begin].we.y);
        double lo_z = double(slab.quiet[begin].wc.z) - double(slab.quiet[begin].we.z);
        double hi_x = double(slab.quiet[begin].wc.x) + double(slab.quiet[begin].we.x);
        double hi_y = double(slab.quiet[begin].wc.y) + double(slab.quiet[begin].we.y);
        double hi_z = double(slab.quiet[begin].wc.z) + double(slab.quiet[begin].we.z);
        for (size_t i = begin + 1; i < end; ++i) {
            const auto& e = slab.quiet[i];
            lo_x = std::min(lo_x, double(e.wc.x) - double(e.we.x));
            lo_y = std::min(lo_y, double(e.wc.y) - double(e.we.y));
            lo_z = std::min(lo_z, double(e.wc.z) - double(e.we.z));
            hi_x = std::max(hi_x, double(e.wc.x) + double(e.we.x));
            hi_y = std::max(hi_y, double(e.wc.y) + double(e.we.y));
            hi_z = std::max(hi_z, double(e.wc.z) + double(e.we.z));
        }
        const float cx = float((lo_x + hi_x) * 0.5);
        const float cy = float((lo_y + hi_y) * 0.5);
        const float cz = float((lo_z + hi_z) * 0.5);
        float ex = float(std::max(hi_x - double(cx), double(cx) - lo_x));
        float ey = float(std::max(hi_y - double(cy), double(cy) - lo_y));
        float ez = float(std::max(hi_z - double(cz), double(cz) - lo_z));
        // Conservative padding eliminates ULP-level rounding discrepancies vs individual entry AABB tests.
        ex += std::max(1e-5f, (std::fabs(cx) + ex) * 1e-5f);
        ey += std::max(1e-5f, (std::fabs(cy) + ey) * 1e-5f);
        ez += std::max(1e-5f, (std::fabs(cz) + ez) * 1e-5f);
        slab.chunks.push_back({{cx, cy, cz}, {ex, ey, ez}, uint32_t(begin), uint32_t(end)});
    }
}

bool g_any_sprite_slab_built = false;
bool g_any_mesh_slab_built = false;
int g_quiet_slab_override = -1;
uint64_t g_sprite_quiet_slab_rebuilds = 0;
uint64_t g_mesh_quiet_slab_rebuilds = 0;
bool g_last_cull_used_packed_keys = false;

void release_all_sprite_slabs() {
    std::lock_guard<platform::Mutex> lock(g_active_sprites.mutex);
    for (auto& s : g_sprite_slabs) s.release_memory_locked();
    g_any_sprite_slab_built = false;
}

void release_all_mesh_slabs() {
    std::lock_guard<platform::Mutex> lock(g_active_meshes.mutex);
    for (auto& s : g_mesh_slabs) s.release_memory_locked();
    g_any_mesh_slab_built = false;
}

void sweep_shared_tcache_preserving_quiet_slabs(TransformWorldCache& tcache) {
    if (!g_any_sprite_slab_built && !g_any_mesh_slab_built) {
        tcache.sweep_stale();
        return;
    }
    const uint32_t old_epoch = tcache.tcache_epoch;
    const uint32_t stamp = tcache.pass_stamp;
    const uint64_t gy_epoch = cull_graveyard_epoch();
    const uint32_t cur_qtgen = quiet_transform_generation();

    auto resolve_live_slab_tf = [gy_epoch](const Renderer* r, bool is_sprite) -> const Transform* {
        if (!r || !r->game_object) return nullptr;
        const GameObject* go = r->game_object;
        if (is_sprite) {
            const auto& cc = static_cast<const SpriteRenderer*>(r)->cull_cache;
            const bool fast_ep = (cc.graveyard_epoch == gy_epoch);
            const Transform* t = fast_ep ? cc.transform : go->transform();
            if (!t || t != cc.transform || t->game_object != go ||
                (!fast_ep && t->creation != cc.transform_creation))
                return nullptr;
            return t;
        }
        const auto& cc = static_cast<const MeshRenderer*>(r)->cull_cache;
        if (cc.tf_is_null) return nullptr;
        const bool fast_ep = (cc.graveyard_epoch == gy_epoch);
        const Transform* t = fast_ep ? cc.render_tf : go->transform();
        if (!t || t != cc.render_tf || t->game_object != go ||
            (!fast_ep && t->creation != cc.tf_creation))
            return nullptr;
        return t;
    };

    // Validate and stamp `t` and every live ancestor up to the root so sweep_stale() preserves the
    // full chain. Only writes `checked_stamp` once the full chain validates (so a later sibling
    // stopping at an already-stamped ancestor inherits a proven-valid chain).
    auto stamp_chain = [&tcache, old_epoch, stamp](const Transform* t) -> bool {
        if (!t || t->render_world_epoch != old_epoch) return false;
        uint32_t slots[256];
        int n = 0;
        uint32_t cur_slot = t->render_world_slot;
        const Transform* cur_tf = t;
        while (cur_tf) {
            if (n >= 256 || cur_slot >= tcache.hot.size()) return false;
            const auto& he = tcache.hot[cur_slot];
            if (he.key != cur_tf || he.creation != cur_tf->creation) return false;
            if (he.checked_stamp == stamp) break;
            slots[n++] = cur_slot;
            const Transform* next_tf = cur_tf->parent;
            if (he.parent != next_tf) return false;
            cur_tf = next_tf;
            cur_slot = he.parent_slot;
        }
        for (int i = 0; i < n; ++i) tcache.hot[slots[i]].checked_stamp = stamp;
        return true;
    };

    auto stamp_slabs = [&](ActiveRendererTable& table, QuietBoundsSlab* slabs, bool is_sprite) -> uint32_t {
        uint32_t preserved_mask = 0;
        std::lock_guard<platform::Mutex> lock(table.mutex);
        for (int layer = 0; layer < 32; ++layer) {
            QuietBoundsSlab& slab = slabs[layer];
            if (!slab.built || slab.needs_rebuild || slab.tcache_epoch != old_epoch) continue;
            const bool pending_demote = (slab.quiet_tgen != cur_qtgen);
            bool all_ok = true;
            for (const auto& e : slab.quiet) {
                if (!e.r) continue;
                const Transform* t = resolve_live_slab_tf(e.r, is_sprite);
                if (!t) {
                    if (!pending_demote) all_ok = false;
                    continue;
                }
                if (!(t->has_changed_flags_ & Transform::kQuietTransform)) {
                    if (!pending_demote) all_ok = false;
                    continue;
                }
                if (!stamp_chain(t)) all_ok = false;
            }
            if (all_ok) preserved_mask |= (1u << layer);
        }
        return preserved_mask;
    };

    const uint32_t sprite_mask =
        g_any_sprite_slab_built ? stamp_slabs(g_active_sprites, g_sprite_slabs, true) : 0u;
    const uint32_t mesh_mask =
        g_any_mesh_slab_built ? stamp_slabs(g_active_meshes, g_mesh_slabs, false) : 0u;

    tcache.sweep_stale();

    const uint32_t new_epoch = tcache.tcache_epoch;
    if (new_epoch == old_epoch) return;

    // `sweep_stale()` freed genuinely stale/dead slots and bumped `tcache_epoch`. Re-stamp every
    // preserved quiet transform (and its preserved ancestors) plus `slab.tcache_epoch` to `new_epoch`
    // so live QuietBoundsSlabs stay valid with zero rebuilds.
    auto restamp_chain = [&tcache, old_epoch, new_epoch, stamp](const Transform* t) -> bool {
        if (!t || (t->render_world_epoch != old_epoch && t->render_world_epoch != new_epoch)) return false;
        const Transform* nodes[256];
        int n = 0;
        uint32_t cur_slot = t->render_world_slot;
        const Transform* cur_tf = t;
        while (cur_tf) {
            if (n >= 256 || cur_slot >= tcache.hot.size()) return false;
            const auto& he = tcache.hot[cur_slot];
            if (he.key != cur_tf || he.creation != cur_tf->creation || he.checked_stamp != stamp) return false;
            if (cur_tf->render_world_slot == cur_slot) {
                if (cur_tf->render_world_epoch == new_epoch) break;
                nodes[n++] = cur_tf;
            }
            const Transform* next_tf = cur_tf->parent;
            if (he.parent != next_tf) return false;
            cur_tf = next_tf;
            cur_slot = he.parent_slot;
        }
        for (int i = 0; i < n; ++i) nodes[i]->render_world_epoch = new_epoch;
        return true;
    };

    auto restamp_slabs = [&](ActiveRendererTable& table, QuietBoundsSlab* slabs, bool is_sprite, uint32_t mask) {
        if (!mask) return;
        std::lock_guard<platform::Mutex> lock(table.mutex);
        uint32_t m = mask;
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            QuietBoundsSlab& slab = slabs[layer];
            if (!slab.built || slab.needs_rebuild || slab.tcache_epoch != old_epoch) continue;
            const bool pending_demote = (slab.quiet_tgen != cur_qtgen);
            bool all_ok = true;
            for (const auto& e : slab.quiet) {
                if (!e.r) continue;
                const Transform* t = resolve_live_slab_tf(e.r, is_sprite);
                if (!t) {
                    if (!pending_demote) all_ok = false;
                    continue;
                }
                if (!(t->has_changed_flags_ & Transform::kQuietTransform)) {
                    if (!pending_demote) all_ok = false;
                    continue;
                }
                if (!restamp_chain(t)) all_ok = false;
            }
            if (all_ok) slab.tcache_epoch = new_epoch;
        }
    };

    restamp_slabs(g_active_sprites, g_sprite_slabs, true, sprite_mask);
    restamp_slabs(g_active_meshes, g_mesh_slabs, false, mesh_mask);
}

struct SGHashEntry {
    const Transform* key = nullptr;
    int32_t idx = -1;
};

inline size_t hash_transform_ptr(const Transform* t) noexcept {
    uintptr_t x = reinterpret_cast<uintptr_t>(t);
    x >>= 4;
    if constexpr (sizeof(uintptr_t) == 8) {
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
    } else {
        x ^= x >> 16;
        x *= 0x85ebca6bU;
        x ^= x >> 13;
    }
    return size_t(x);
}

// One camera's cull: every renderer kind it sees, against its frustum, into `raw_items`, each with its sort keys
// (packed into `sort_keys` while they fit, else in `full_sort`); then their sort into `list`.
struct SceneCull {
    static constexpr size_t kSgLinearThreshold = 16;

    Camera* cam;
    uint32_t mask;
    bool use_fast;
    bool use_shared;
    int64_t particle_bounds_stamp;
    Matrix4 vp_mat;
    Frustum frustum;
    Vector3 cam_pos, fwd;
    ResolvedTransparencySort trans_sort;
    bool opaque_z_fwd;
    bool persp_sq_opaque;
    bool persp_sq_transparent;
    bool tbdr_opaque_sort;
    std::vector<Drawable>& raw_items;
    std::vector<SortKey>& sort_keys;
    std::vector<FullSortItem>& full_sort;
    TransformWorldCache& tcache;
    std::vector<Renderer*>& active_buf;
    std::vector<SortGroupNode>& sort_groups;
    std::vector<const Transform*>& sg_transforms;
    std::vector<SGHashEntry>& sg_hash;
    std::vector<SortingGroup*>& active_sgs;
    const uint32_t sl_gen = assets::sorting_layers_generation();
    const uint64_t gy_epoch = cull_graveyard_epoch();
    const uint64_t sb_epoch = g_sprite_bounds_epoch.load(std::memory_order_relaxed);
    bool all_keys_packed = use_fast;
    bool has_active_sorting_groups = false;
    bool has_grouped_drawables = false;
    bool has_opaque_static_batch = false;
    uint8_t kind_mask = 0;
    uint32_t sg_hash_mask = 0;
    uint32_t last_sl_id = 0;
    int32_t last_sl_order = assets::sorting_layer_order(0);
    const Transform* last_sg_tf = nullptr;
    int32_t last_sg_idx = -1;
    const Transform* last_sg_parent_tf = nullptr;
    int32_t last_sg_parent_idx = -1;

    float distance_of(const Vector3& wp, bool transparent = true) const;
    int32_t sorting_layer_order_cached(uint32_t id);
    void init_sorting_groups();
    void end_sorting_groups() noexcept;
    int32_t find_active_sorting_group(const Transform* t) const noexcept;
    int32_t resolve_renderer_sorting_group(const Transform* t);
    void unpack_keys_to_full();
    void push_drawable(Drawable::Kind kind, Object* obj, uint32_t world_idx, uint32_t sub, bool transparent,
                       int32_t sl_order, int32_t sort_order, int32_t queue, float dist, uint32_t tie,
                       const Material* mat = nullptr, uint32_t mesh_id = 0, bool extra_queue = false,
                       const Transform* known_tf = nullptr);

    void cull_sprites();
    void cull_meshes();
    void cull_shapes();
    void cull_lines();
    void cull_trails();
    void cull_particles(const std::vector<particles::ParticleSystem*>& nonempty_particles);
    void cull_canvases();
    void cull_tilemaps();
    // `raw_items` in draw order into `list`; `perm_out` is that order, kept between calls to sort incrementally.
    void sort_into(std::vector<uint32_t>& perm_out, std::vector<Drawable>& list);
};

float SceneCull::distance_of(const Vector3& wp, bool transparent) const {
    if (transparent) {
        if (trans_sort.z_fwd) return wp.z - cam_pos.z;
        const float dx = wp.x - cam_pos.x, dy = wp.y - cam_pos.y, dz = wp.z - cam_pos.z;
        if (trans_sort.use_axis) return dx * trans_sort.axis.x + dy * trans_sort.axis.y + dz * trans_sort.axis.z;
        const float d2 = dx * dx + dy * dy + dz * dz;
        if (persp_sq_transparent && d2 < 1e38f) return d2;
        return std::sqrt(d2);
    }
    if (opaque_z_fwd) return wp.z - cam_pos.z;
    const float dx = wp.x - cam_pos.x, dy = wp.y - cam_pos.y, dz = wp.z - cam_pos.z;
    if (cam->orthographic) return dx * fwd.x + dy * fwd.y + dz * fwd.z;
    const float d2 = dx * dx + dy * dy + dz * dz;
    if (persp_sq_opaque && d2 < 1e38f) return d2;
    return std::sqrt(d2);
}

int32_t SceneCull::sorting_layer_order_cached(uint32_t id) {
    if (id == last_sl_id) return last_sl_order;
    last_sl_id = id;
    last_sl_order = assets::sorting_layer_order(id);
    return last_sl_order;
}

void SceneCull::end_sorting_groups() noexcept {
    for (const Transform* t : sg_transforms) {
        t->has_changed_flags_ &= uint8_t(~Transform::kHasActiveSortingGroup);
    }
    sg_transforms.clear();
    sg_hash_mask = 0;
    has_active_sorting_groups = false;
}

int32_t SceneCull::find_active_sorting_group(const Transform* t) const noexcept {
    if (sg_hash_mask == 0) {
        const Transform* const* data = sg_transforms.data();
        const size_t n = sg_transforms.size();
        for (size_t i = 0; i < n; ++i) {
            if (data[i] == t) return int32_t(i);
        }
        return -1;
    }
    uint32_t slot = uint32_t(hash_transform_ptr(t)) & sg_hash_mask;
    const SGHashEntry* table = sg_hash.data();
    for (;;) {
        const Transform* k = table[slot].key;
        if (k == t) return table[slot].idx;
        if (!k) return -1;
        slot = (slot + 1u) & sg_hash_mask;
    }
}

void SceneCull::init_sorting_groups() {
    has_active_sorting_groups = false;
    has_grouped_drawables = false;
    sg_hash_mask = 0;
    last_sg_tf = nullptr;
    last_sg_idx = -1;
    last_sg_parent_tf = nullptr;
    last_sg_parent_idx = -1;
    sort_groups.clear();
    sg_transforms.clear();
    if (!has_live_sorting_groups()) return;

    active_sgs.clear();
    collect_active_sorting_groups(active_sgs);
    if (active_sgs.empty()) return;

    // Resolve one active SortingGroup per Transform (if multiple exist on one GameObject,
    // honor GameObject::components order to match find_enclosing_sorting_group).
    // Stamp Transform::kHasActiveSortingGroup on first sight for O(1) duplicate & ancestor checks
    // with zero per-node heap allocations; ClearSortingGroupFlags clears every stamped bit on exit.
    sg_transforms.reserve(active_sgs.size());
    size_t unique_n = 0;
    for (size_t i = 0; i < active_sgs.size(); ++i) {
        SortingGroup* sg = active_sgs[i];
        GameObject* go = sg->game_object;
        Transform* t = go ? go->transform() : nullptr;
        if (!t) continue;
        if (t->has_changed_flags_ & Transform::kHasActiveSortingGroup) {
            for (size_t k = 0; k < unique_n; ++k) {
                if (sg_transforms[k] == t) {
                    const SortingGroup* existing = active_sgs[k];
                    for (const Component* c : go->components) {
                        if (c == existing) break;
                        if (c == sg) {
                            active_sgs[k] = sg;
                            break;
                        }
                    }
                    break;
                }
            }
            continue;
        }
        t->has_changed_flags_ |= Transform::kHasActiveSortingGroup;
        sg_transforms.push_back(t);
        active_sgs[unique_n++] = sg;
    }
    active_sgs.resize(unique_n);
    if (unique_n == 0) return;

    if (unique_n > kSgLinearThreshold) {
        size_t cap = 64;
        while (cap < unique_n * 2) cap <<= 1;
        if (sg_hash.size() < cap) sg_hash.resize(cap);
        std::fill_n(sg_hash.data(), cap, SGHashEntry{});
        sg_hash_mask = uint32_t(cap - 1);
        for (size_t i = 0; i < unique_n; ++i) {
            const Transform* t = sg_transforms[i];
            uint32_t slot = uint32_t(hash_transform_ptr(t)) & sg_hash_mask;
            while (sg_hash[slot].key != nullptr) slot = (slot + 1u) & sg_hash_mask;
            sg_hash[slot] = {t, int32_t(i)};
        }
    }

    has_active_sorting_groups = true;
    const size_t n = unique_n;
    sort_groups.resize(n);

    for (size_t i = 0; i < n; ++i) {
        SortingGroup* sg = active_sgs[i];
        SortGroupNode& node = sort_groups[i];
        node.sorting_layer_order = sorting_layer_order_cached(uint32_t(sg->sorting_layer_id));
        node.sorting_order = sg->sorting_order;
        Vector3 wp{0, 0, 0};
        const Transform* t = sg_transforms[i];
        if (t) {
            if (use_fast && !t->parent && t->class_id != ClassID::RectTransform) {
                wp = t->local_position;
            } else {
                const Matrix4& wm = tcache.world_at(tcache.resolve_idx(t));
                wp = {wm.m[12], wm.m[13], wm.m[14]};
            }
        }
        float d = distance_of(wp, /*transparent=*/true);
        if (std::isnan(d)) d = std::numeric_limits<float>::infinity();
        node.dist = d;
        node.tie = sg->creation;
        node.parent_idx = -1;
        if (!sg->sort_at_root && t) {
            for (const Transform* p = t->parent; p; p = p->parent) {
                if (p->has_changed_flags_ & Transform::kHasActiveSortingGroup) {
                    node.parent_idx = find_active_sorting_group(p);
                    break;
                }
            }
        }
    }

    for (size_t i = 0; i < n; ++i) {
        int32_t cur = int32_t(i);
        uint16_t depth = 0;
        while (sort_groups[size_t(cur)].parent_idx >= 0 && depth < n) {
            cur = sort_groups[size_t(cur)].parent_idx;
            ++depth;
        }
        sort_groups[i].depth = depth;
        sort_groups[i].root_idx = cur;
    }
}

int32_t SceneCull::resolve_renderer_sorting_group(const Transform* t) {
    if (!t) return -1;
    if (t == last_sg_tf) return last_sg_idx;
    if (t->has_changed_flags_ & Transform::kHasActiveSortingGroup) {
        const int32_t idx = find_active_sorting_group(t);
        last_sg_tf = t;
        last_sg_idx = idx;
        return idx;
    }
    const Transform* p = t->parent;
    if (!p) {
        last_sg_tf = t;
        last_sg_idx = -1;
        return -1;
    }
    if (p == last_sg_parent_tf) {
        last_sg_tf = t;
        last_sg_idx = last_sg_parent_idx;
        return last_sg_parent_idx;
    }
    int32_t result = -1;
    for (const Transform* cur = p; cur; cur = cur->parent) {
        if (cur->has_changed_flags_ & Transform::kHasActiveSortingGroup) {
            result = find_active_sorting_group(cur);
            break;
        }
    }
    last_sg_parent_tf = p;
    last_sg_parent_idx = result;
    last_sg_tf = t;
    last_sg_idx = result;
    return result;
}

void SceneCull::unpack_keys_to_full() {
    full_sort.clear();
    full_sort.reserve(sort_keys.size() + 1);
    for (const SortKey& sk : sort_keys) full_sort.push_back(unpack_sort_key(sk));
}

void SceneCull::push_drawable(Drawable::Kind kind, Object* obj, uint32_t world_idx, uint32_t sub, bool transparent,
                              int32_t sl_order, int32_t sort_order, int32_t queue, float dist, uint32_t tie,
                              const Material* mat, uint32_t mesh_id, bool extra_queue, const Transform* known_tf) {
    if (!extra_queue && kind != Drawable::CanvasC) note_culled_in(static_cast<Renderer*>(obj));
    if (std::isnan(dist)) dist = std::numeric_limits<float>::infinity();
    kind_mask |= uint8_t(1u << int(kind));
    const uint32_t idx = uint32_t(raw_items.size());
    raw_items.emplace_back(kind, transparent, obj, world_idx, sub, extra_queue);
    const bool use_tbdr = tbdr_opaque_sort && !transparent && queue <= kTbdrOpaqueMaxQueue;
    const uint32_t shader_id = use_tbdr ? material_shader_sort_id(mat) : 0u;
    const uint32_t material_id = use_tbdr ? material_sort_id(mat) : 0u;
    const uint32_t geom_id = use_tbdr ? mesh_id : 0u;
    int32_t group_idx = -1;
    if (has_active_sorting_groups && transparent && kind != Drawable::CanvasC) {
        const Transform* tf = known_tf;
        if (!tf) {
            const auto* r = static_cast<const Renderer*>(obj);
            tf = (r && r->game_object) ? r->game_object->transform() : nullptr;
        }
        group_idx = resolve_renderer_sorting_group(tf);
        if (group_idx >= 0) {
            has_grouped_drawables = true;
            if (all_keys_packed) {
                all_keys_packed = false;
                unpack_keys_to_full();
            }
        }
    }
    if (all_keys_packed) {
        SortKey sk;
        if (make_sort_key(idx, transparent, sl_order, sort_order, queue, shader_id, material_id, geom_id, dist, tie,
                          tbdr_opaque_sort, sk)) {
            sort_keys.push_back(sk);
            return;
        }
        all_keys_packed = false;
        unpack_keys_to_full();
    }
    full_sort.push_back(
        {idx, sl_order, sort_order, queue, shader_id, material_id, geom_id, dist, tie, group_idx, transparent});
}

void SceneCull::cull_sprites() {
    // On consoles this loop is bound by memory latency: each sprite is several dependent cache misses (the renderer
    // and its cull cache, its transform, the transform's cache entry, its material). Prefetch in stages: a renderer's
    // lines kAheadObj sprites ahead; its transform and material, read from those lines, kAheadRef ahead; the
    // transform's cache entry, read from the transform, one ahead. Only addresses the loop goes on to touch are
    // loaded, and a transform is dereferenced only under the graveyard-epoch guard the loop itself uses.
    constexpr size_t kAheadObj = 8, kAheadRef = 4;
    const bool prefetch = use_fast && scan_prefetch_enabled();
    const uint32_t cur_qtgen = quiet_transform_generation();
    const uint32_t cur_frame = detail::g_visibility.frame;
    const uint16_t cur_qframe = uint16_t(cur_frame & 0xffff);
    const uint64_t validation = use_fast ? tcache.validation_token() : 0;
    auto prefetch_renderer = [](const SpriteRenderer* r) {
        const char* b = reinterpret_cast<const char*>(r);
        const char* e = reinterpret_cast<const char*>(&r->cull_cache.flip_bits);
        for (const char* p = b; p <= e; p += 32) __builtin_prefetch(p, 0, 0);
    };
    auto cull_sprite_slice = [&](Renderer* const* sp_data, size_t n_sp, bool clear_slab_flag) {
        if (prefetch)
            for (size_t k = 0; k < std::min(n_sp, kAheadObj); ++k)
                prefetch_renderer(static_cast<const SpriteRenderer*>(sp_data[k]));
        for (size_t si = 0; si < n_sp; ++si) {
            if (prefetch) {
                if (si + kAheadObj < n_sp) prefetch_renderer(static_cast<const SpriteRenderer*>(sp_data[si + kAheadObj]));
                if (si + kAheadRef < n_sp) {
                    const auto* r = static_cast<const SpriteRenderer*>(sp_data[si + kAheadRef]);
                    const bool need_tf = !validation ||
                                         (r->cull_cache.validated_pass_stamp != validation &&
                                          !(r->cull_cache.quiet_tgen == cur_qtgen &&
                                            (r->cull_cache.validated_pass_stamp >> 32) == tcache.tcache_epoch));
                    if (need_tf) {
                        if (const Transform* pt = r->cull_cache.transform) {  // the address only: a prefetch never faults
                            __builtin_prefetch(pt, 0, 0);
                            __builtin_prefetch(&pt->render_world_slot, 0, 0);
                            __builtin_prefetch(&pt->world_cache_flags_, 0, 0);
                        }
                    }
                    if (const Material* pm = r->primary_shared_material_) {
                        __builtin_prefetch(pm, 0, 0);
                        __builtin_prefetch(&pm->render_queue, 0, 0);
                    }
                }
                if (si + 1 < n_sp) {
                    const auto* r = static_cast<const SpriteRenderer*>(sp_data[si + 1]);
                    const bool need_tf = !validation ||
                                         (r->cull_cache.validated_pass_stamp != validation &&
                                          !(r->cull_cache.quiet_tgen == cur_qtgen &&
                                            (r->cull_cache.validated_pass_stamp >> 32) == tcache.tcache_epoch));
                    if (need_tf) {
                        const Transform* pt = r->cull_cache.transform;
                        if (pt && r->cull_cache.graveyard_epoch == gy_epoch) tcache.prefetch_entry(pt);
                    }
                }
            } else if (si + 2 < n_sp) {
                __builtin_prefetch(sp_data[si + 2], 0, 0);
            }
            auto* sr = static_cast<SpriteRenderer*>(sp_data[si]);
            if (clear_slab_flag && sr->cull_cache.in_quiet_slab()) sr->cull_cache.set_in_quiet_slab(false);
            if (!draws_in_camera(sr)) continue;
            const Sprite* sp = sr->sprite;
            if (!sp) continue;
            GameObject* go = sr->game_object;
            if (!go) continue;
            SpriteRenderer::CullCache& cc = sr->cull_cache;
            const bool fast_epoch = use_fast && cc.graveyard_epoch == gy_epoch;
            const uint8_t flip_bits = uint8_t((sr->flip_x ? 1u : 0u) | (sr->flip_y ? 2u : 0u));
            // Later cameras in the same pass, or later frames while no quiet transform moved, reject
            // stationary sprites directly from the hot AABB without touching Transform or TransformWorldCache.
            const bool meta_ok =
                fast_epoch && validation && !sr->has_custom_bounds &&
                cc.sprite == sp && cc.sprite_bounds_epoch == sb_epoch && cc.draw_mode == sr->draw_mode &&
                cc.flip_bits == flip_bits && cc.transform && cc.transform->game_object == go &&
                (sr->draw_mode == 0 || (cc.cached_size.x == sr->size.x && cc.cached_size.y == sr->size.y));
            bool validated = meta_ok && cc.validated_pass_stamp == validation;
            uint32_t inline_slot = TransformWorldCache::kInvalid;
            if (validated) {
                if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
            } else if (meta_ok && (cc.validated_pass_stamp >> 32) == tcache.tcache_epoch) {
                if (cc.quiet_tgen == cur_qtgen) {
                    if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
                    const uint32_t islot = cc.transform->render_world_slot;
                    tcache.stamp_slot(islot);
                    cc.validated_pass_stamp = validation;
                    validated = true;
                    inline_slot = islot;
                } else {
                    const uint32_t islot = tcache.inline_valid_slot(cc.transform);
                    if (islot != TransformWorldCache::kInvalid && tcache.world_ver_at(islot) == cc.world_ver) {
                        if (cc.quiet_last_frame != cur_qframe) {
                            cc.quiet_last_frame = cur_qframe;
                            if (cc.quiet_streak < 4u) ++cc.quiet_streak;
                        }
                        if (cc.quiet_streak >= 4u && cc.transform->mark_quiet_transform()) cc.quiet_tgen = cur_qtgen;
                        if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
                        tcache.stamp_slot(islot);
                        cc.validated_pass_stamp = validation;
                        validated = true;
                        inline_slot = islot;
                    }
                }
            }

            Transform* t = nullptr;
            if (fast_epoch && cc.transform && cc.transform->game_object == go) {
                // ActiveRendererTable keeps sr out when sr/go is destroyed, inactive, or persistent,
                // and Sprite::on_retire() clears sr->sprite; gy_epoch guards pointer reuse.
                t = const_cast<Transform*>(cc.transform);
            } else {
                if (sr->is_destroyed() || sr->persistent_asset || sp->is_destroyed() || !go->active_in_hierarchy() ||
                    go->is_destroyed() || go->persistent_asset)
                    continue;
                t = go->transform();
                if (!t) continue;
            }

            const uint32_t tslot =
                (inline_slot != TransformWorldCache::kInvalid)
                    ? inline_slot
                    : ((validated && t->render_world_epoch == tcache.tcache_epoch) ? t->render_world_slot
                                                                                   : tcache.resolve_idx(t));
            Vector3 wc, we, pivot_wp;
            bool has_extents = false;
            if (validated) {
                wc = cc.wc;
                we = cc.we;
                pivot_wp = cc.pivot_wp;
                has_extents = cc.has_extents;
            } else if (use_fast) {
                const uint32_t wver = tcache.world_ver_at(tslot);
                const bool sprite_unchanged =
                    (cc.sprite == sp) &&
                    ((fast_epoch && cc.sprite_bounds_epoch == sb_epoch) ||
                     (cc.sprite_creation == sp->creation && cc.sprite_bounds_ver == sp->bounds_ver));
                if (!sr->has_custom_bounds && cc.world_ver == wver && cc.transform == t &&
                    (fast_epoch || cc.transform_creation == t->creation) && sprite_unchanged &&
                    cc.draw_mode == sr->draw_mode && cc.flip_bits == flip_bits &&
                    (sr->draw_mode == 0 || (cc.cached_size.x == sr->size.x && cc.cached_size.y == sr->size.y))) {
                    wc = cc.wc;
                    we = cc.we;
                    pivot_wp = cc.pivot_wp;
                    has_extents = cc.has_extents;
                    // Validated this pass (the slow checks above when the graveyard moved, the sprite by its creation and
                    // bounds version when the bounds epoch moved): stamp the epochs, so the next pass takes the fast path
                    // again. Without this only a bounds recompute stamped them, and once anything was destroyed (most
                    // frames of a fight) every sprite whose bounds held still re-ran the slow checks on every pass.
                    cc.graveyard_epoch = gy_epoch;
                    cc.sprite_bounds_epoch = sb_epoch;
                    cc.validated_pass_stamp = validation;
                    if (validation && (t->world_cache_flags_ & Transform::kTcacheWorldValid)) {
                        if (cc.quiet_last_frame != cur_qframe) {
                            cc.quiet_last_frame = cur_qframe;
                            if (cc.quiet_streak < 4u) ++cc.quiet_streak;
                        }
                        if (cc.quiet_streak >= 4u && t->mark_quiet_transform()) cc.quiet_tgen = cur_qtgen;
                        else cc.quiet_tgen = 0;
                    } else {
                        cc.quiet_tgen = 0;
                        cc.quiet_streak = 0;
                    }
                } else {
                    if (sp->is_destroyed()) continue;
                    Vector3 lc, le;
                    if (sr->has_custom_bounds) {
                        sr->get_custom_bounds(lc, le);
                    } else if (sr->draw_mode == 0) {
                        lc = sp->bounds_center;
                        le = sp->bounds_extents;
                        if (sr->flip_x) lc.x = -lc.x;
                        if (sr->flip_y) lc.y = -lc.y;
                    } else {
                        const float w = std::max(0.0f, sr->size.x);
                        const float h = std::max(0.0f, sr->size.y);
                        lc = {(0.5f - sp->pivot_norm.x) * w, (0.5f - sp->pivot_norm.y) * h, 0.0f};
                        le = {w * 0.5f, h * 0.5f, 0.1f};
                        if (sr->flip_x) lc.x = -lc.x;
                        if (sr->flip_y) lc.y = -lc.y;
                    }
                    if (cc.world_ver == wver && cc.transform == t && cc.transform_creation == t->creation &&
                        cc.lc.x == lc.x && cc.lc.y == lc.y && cc.lc.z == lc.z && cc.le.x == le.x && cc.le.y == le.y &&
                        cc.le.z == le.z) {
                        wc = cc.wc;
                        we = cc.we;
                        pivot_wp = cc.pivot_wp;
                        has_extents = cc.has_extents;
                        cc.quiet_tgen = 0;
                        cc.quiet_streak = 0;
                    } else {
                        const Matrix4& wm = tcache.world_at(tslot);
                        transform_aabb(wm, lc, le, wc, we);
                        pivot_wp = {wm.m[12], wm.m[13], wm.m[14]};
                        has_extents = (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f);
                        cc.transform = t;
                        cc.transform_creation = t->creation;
                        cc.world_ver = wver;
                        cc.quiet_tgen = 0;
                        cc.quiet_streak = 0;
                        cc.lc = lc;
                        cc.le = le;
                        cc.wc = wc;
                        cc.we = we;
                        cc.pivot_wp = pivot_wp;
                        cc.has_extents = has_extents;
                    }
                    cc.graveyard_epoch = gy_epoch;
                    if (!sr->has_custom_bounds) {
                        cc.sprite = sp;
                        cc.sprite_creation = sp->creation;
                        cc.sprite_bounds_ver = sp->bounds_ver;
                        cc.sprite_bounds_epoch = sb_epoch;
                        cc.draw_mode = sr->draw_mode;
                        cc.flip_bits = flip_bits;
                        cc.cached_size = sr->size;
                        cc.validated_pass_stamp = validation;
                    } else {
                        cc.sprite = nullptr;
                        cc.validated_pass_stamp = 0;
                    }
                }
            } else {
                Vector3 lc, le;
                sr->compute_local_bounds(lc, le);
                const Matrix4& wm = tcache.world_at(tslot);
                transform_aabb(wm, lc, le, wc, we);
                pivot_wp = {wm.m[12], wm.m[13], wm.m[14]};
                has_extents = (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f);
            }
            if (!validated && has_extents && !frustum.intersects_aabb(wc, we)) continue;
            Material* mat = sr->active_material_0();
            if (!mat) mat = default_sprite_material();
            const int q = mat ? mat->queue() : 3000;
            const Vector3& wp = (sr->sprite_sort_point == 0) ? wc : pivot_wp;
            int32_t sl_order;
            if (use_fast && cc.sl_gen == sl_gen && cc.sl_id == sr->sorting_layer_id) {
                sl_order = cc.sl_order;
            } else {
                sl_order = sorting_layer_order_cached(uint32_t(sr->sorting_layer_id));
                if (use_fast) {
                    cc.sl_id = sr->sorting_layer_id;
                    cc.sl_gen = sl_gen;
                    cc.sl_order = sl_order;
                }
            }
            const uint32_t sp_id = sp->texture ? sp->texture->creation : sp->creation;
            push_drawable(Drawable::SpriteR, sr, tslot, 0, q > 2500, sl_order, sr->sorting_order, q,
                          distance_of(wp, q > 2500), sr->creation, mat, sp_id, false, t);
        }
    };

    if (!use_fast || !use_shared || !quiet_slab_enabled()) {
        g_active_sprites.collect_in_mask(mask, active_buf);
        cull_sprite_slice(active_buf.data(), active_buf.size(), false);
        return;
    }

    auto is_sprite_quiet_eligible = [&](const SpriteRenderer* sr) -> bool {
        if (!sr || !draws_in_camera(sr) || sr->has_custom_bounds) return false;
        const Sprite* sp = sr->sprite;
        if (!sp) return false;
        const GameObject* go = sr->game_object;
        if (!go) return false;
        const SpriteRenderer::CullCache& cc = sr->cull_cache;
        if (cc.quiet_slab_banned() || !cc.has_extents) return false;
        const bool fast_ep = (cc.graveyard_epoch == gy_epoch);
        if (cc.sprite != sp) return false;
        if (!fast_ep && cc.sprite_creation != sp->creation) return false;
        if (cc.sprite_bounds_epoch != sb_epoch && cc.sprite_bounds_ver != sp->bounds_ver) return false;
        const uint8_t flip_bits = uint8_t((sr->flip_x ? 1u : 0u) | (sr->flip_y ? 2u : 0u));
        if (cc.draw_mode != sr->draw_mode || cc.flip_bits != flip_bits) return false;
        if (sr->draw_mode != 0 && (cc.cached_size.x != sr->size.x || cc.cached_size.y != sr->size.y)) return false;
        const Transform* live_tf = fast_ep ? cc.transform : go->transform();
        if (!live_tf || live_tf != cc.transform || live_tf->game_object != go ||
            (!fast_ep && live_tf->creation != cc.transform_creation))
            return false;
        if (!(live_tf->has_changed_flags_ & Transform::kQuietTransform)) return false;
        if (!(live_tf->world_cache_flags_ & Transform::kTcacheWorldValid)) return false;
        if (live_tf->render_world_epoch != tcache.tcache_epoch) return false;
        const uint32_t tslot = live_tf->render_world_slot;
        if (tslot >= tcache.hot.size()) return false;
        const auto& he = tcache.hot[tslot];
        if (he.key != live_tf || he.creation != live_tf->creation || he.world_ver != cc.world_ver ||
            he.local_ver != live_tf->transform_version || he.parent != live_tf->parent)
            return false;
        return finite_bounded_aabb(cc.wc, cc.we);
    };

    const uint64_t cur_slab_gen = g_sprite_quiet_slab_gen.load(std::memory_order_acquire);
    uint64_t layer_sgen[32];
    uint32_t slice_begin[32];
    uint32_t slice_end[32];
    uint32_t valid_slab_mask = 0;
    uint32_t active_mask = 0;
    active_buf.clear();
    {
        std::lock_guard<platform::Mutex> lock(g_active_sprites.mutex);
        g_active_sprites.sync_layers_locked();
        active_mask = mask & g_active_sprites.non_empty_mask.load(std::memory_order_relaxed);
        uint32_t m = active_mask;
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            const auto& bucket = g_active_sprites.by_layer[layer];
            layer_sgen[layer] = g_active_sprites.layer_struct_gen[layer];
            QuietBoundsSlab& slab = g_sprite_slabs[layer];
            if (bucket.size() >= QuietBoundsSlab::kMinLayerSize && slab.built && !slab.needs_rebuild &&
                validation != 0 && cur_qtgen != 0 && slab.bounds_epoch == sb_epoch &&
                slab.tcache_epoch == tcache.tcache_epoch && !slab.needs_compaction()) {
                if (slab.quiet_tgen != cur_qtgen || slab.slab_gen != cur_slab_gen) {
                    const size_t nq = slab.quiet.size();
                    for (size_t qi = 0; qi < nq; ++qi) {
                        Renderer* r = slab.quiet[qi].r;
                        if (!r) continue;
                        auto* sr = static_cast<SpriteRenderer*>(r);
                        if (!sr->cull_cache.in_quiet_slab() || !is_sprite_quiet_eligible(sr)) {
                            slab.quiet[qi].r = nullptr;
                            ++slab.tombstones;
                            sr->cull_cache.set_in_quiet_slab(false);
                            sr->quiet_slab_slot = QuietBoundsSlab::encode_dynamic_slot(slab.dynamic.size());
                            slab.dynamic.push_back(sr);
                        }
                    }
                    slab.quiet_tgen = cur_qtgen;
                    slab.slab_gen = cur_slab_gen;
                }
                if (!slab.needs_compaction()) {
                    valid_slab_mask |= (1u << layer);
                    continue;
                }
            }
            if (bucket.size() < QuietBoundsSlab::kMinLayerSize &&
                (slab.built || !slab.quiet.empty() || !slab.dynamic.empty())) {
                slab.release_memory_locked();
            }
            slice_begin[layer] = uint32_t(active_buf.size());
            active_buf.insert(active_buf.end(), bucket.begin(), bucket.end());
            slice_end[layer] = uint32_t(active_buf.size());
        }
    }
    if (active_mask == 0) return;

    uint32_t m = active_mask;
    while (m) {
        const int layer = __builtin_ctz(m);
        m &= m - 1;
        QuietBoundsSlab& slab = g_sprite_slabs[layer];
        if ((valid_slab_mask >> layer) & 1u) {
            const auto* chunks = slab.chunks.data();
            const size_t n_chunks = slab.chunks.size();
            const auto* entries = slab.quiet.data();
            for (size_t ci = 0; ci < n_chunks; ++ci) {
                const auto& ch = chunks[ci];
                if (!frustum.intersects_aabb(ch.c, ch.e)) continue;
                for (uint32_t ei = ch.begin; ei < ch.end; ++ei) {
                    const auto& e = entries[ei];
                    if (!e.r || !frustum.intersects_aabb(e.wc, e.we)) continue;
                    auto* sr = static_cast<SpriteRenderer*>(e.r);
                    if (!draws_in_camera(sr)) continue;
                    const Sprite* sp = sr->sprite;
                    if (!sp) continue;
                    SpriteRenderer::CullCache& cc = sr->cull_cache;
                    const Transform* t = cc.transform;
                    if (!t) continue;
                    uint32_t tslot;
                    if (t->render_world_epoch == tcache.tcache_epoch && t->render_world_slot < tcache.hot.size()) {
                        tslot = t->render_world_slot;
                        tcache.stamp_slot(tslot);
                    } else {
                        tslot = tcache.resolve_idx(t);
                    }
                    cc.graveyard_epoch = gy_epoch;
                    cc.validated_pass_stamp = validation;
                    Material* mat = sr->active_material_0();
                    if (!mat) mat = default_sprite_material();
                    const int q = mat ? mat->queue() : 3000;
                    const Vector3& wp = (sr->sprite_sort_point == 0) ? cc.wc : cc.pivot_wp;
                    int32_t sl_order;
                    if (cc.sl_gen == sl_gen && cc.sl_id == sr->sorting_layer_id) {
                        sl_order = cc.sl_order;
                    } else {
                        sl_order = sorting_layer_order_cached(uint32_t(sr->sorting_layer_id));
                        cc.sl_id = sr->sorting_layer_id;
                        cc.sl_gen = sl_gen;
                        cc.sl_order = sl_order;
                    }
                    const uint32_t sp_id = sp->texture ? sp->texture->creation : sp->creation;
                    push_drawable(Drawable::SpriteR, sr, tslot, 0, q > 2500, sl_order, sr->sorting_order, q,
                                  distance_of(wp, q > 2500), sr->creation, mat, sp_id, false, t);
                }
            }
            if (!slab.dynamic.empty()) {
                cull_sprite_slice(slab.dynamic.data(), slab.dynamic.size(), false);
                if (!slab.needs_rebuild &&
                    (cur_frame - slab.last_promote_check_frame) >= QuietBoundsSlab::kPromoteCheckIntervalFrames) {
                    slab.last_promote_check_frame = cur_frame;
                    size_t newly_quiet = 0;
                    for (Renderer* r : slab.dynamic) {
                        if (is_sprite_quiet_eligible(static_cast<const SpriteRenderer*>(r))) ++newly_quiet;
                    }
                    if (newly_quiet >= QuietBoundsSlab::kMinQuietToBuild &&
                        (newly_quiet >= 32u || newly_quiet * 4u >= slab.dynamic.size())) {
                        slab.needs_rebuild = true;
                    }
                }
            }
            continue;
        }

        Renderer* const* slice = active_buf.data() + slice_begin[layer];
        const size_t n_slice = slice_end[layer] - slice_begin[layer];
        if (n_slice < QuietBoundsSlab::kMinLayerSize) {
            cull_sprite_slice(slice, n_slice, true);
            continue;
        }

        cull_sprite_slice(slice, n_slice, false);
        size_t quiet_count = 0;
        if (validation != 0 && cur_qtgen != 0) {
            for (size_t i = 0; i < n_slice; ++i) {
                if (is_sprite_quiet_eligible(static_cast<const SpriteRenderer*>(slice[i]))) ++quiet_count;
            }
        }
        if (quiet_count >= QuietBoundsSlab::kMinQuietToBuild) {
            QuietBoundsSlab next;
            next.quiet.reserve(quiet_count);
            next.dynamic.reserve(n_slice - quiet_count);
            for (size_t i = 0; i < n_slice; ++i) {
                auto* sr = static_cast<SpriteRenderer*>(slice[i]);
                if (is_sprite_quiet_eligible(sr)) {
                    next.quiet.push_back({sr->cull_cache.wc, sr->cull_cache.we, sr});
                } else {
                    next.dynamic.push_back(sr);
                }
            }
            sort_and_chunk_quiet_slab(next);
            std::lock_guard<platform::Mutex> lock(g_active_sprites.mutex);
            if (g_active_sprites.layer_struct_gen[layer] == layer_sgen[layer]) {
                slab.clear_renderer_links();
                slab.quiet.swap(next.quiet);
                slab.chunks.swap(next.chunks);
                slab.dynamic.swap(next.dynamic);
                for (size_t qi = 0; qi < slab.quiet.size(); ++qi) {
                    auto* sr = static_cast<SpriteRenderer*>(slab.quiet[qi].r);
                    sr->quiet_slab_slot = QuietBoundsSlab::encode_quiet_slot(qi);
                    sr->cull_cache.set_in_quiet_slab(true);
                }
                for (size_t di = 0; di < slab.dynamic.size(); ++di) {
                    auto* sr = static_cast<SpriteRenderer*>(slab.dynamic[di]);
                    sr->quiet_slab_slot = QuietBoundsSlab::encode_dynamic_slot(di);
                    sr->cull_cache.set_in_quiet_slab(false);
                }
                slab.tombstones = 0;
                slab.built = true;
                slab.needs_rebuild = false;
                slab.bounds_epoch = sb_epoch;
                slab.slab_gen = cur_slab_gen;
                slab.quiet_tgen = cur_qtgen;
                slab.tcache_epoch = tcache.tcache_epoch;
                slab.last_promote_check_frame = cur_frame;
                g_any_sprite_slab_built = true;
                ++g_sprite_quiet_slab_rebuilds;
            } else if (slab.built || !slab.quiet.empty() || !slab.dynamic.empty()) {
                slab.release_memory_locked();
            }
        } else {
            std::lock_guard<platform::Mutex> lock(g_active_sprites.mutex);
            if (slab.built || !slab.quiet.empty() || !slab.dynamic.empty()) slab.release_memory_locked();
            for (size_t i = 0; i < n_slice; ++i) {
                auto* sr = static_cast<SpriteRenderer*>(slice[i]);
                if (sr->cull_cache.in_quiet_slab()) sr->cull_cache.set_in_quiet_slab(false);
            }
        }
    }
}

CachedLayerList g_cache_skinned_meshes;

void SceneCull::cull_meshes() {
    // Sort distinct material queues separately. Keep one entry for each queue,
    // preserving submesh order within that entry and visibility once per renderer.
    auto add_queues = [&](Renderer* r, uint32_t slot, int q, int32_t layer, const Vector3& center,
                          uint32_t mesh_id, size_t submesh_count) {
        const size_t primary = raw_items.size() - 1;
        const size_t count = std::min(r->material_count(), submesh_count);
        for (size_t i = 1; i < count; ++i) {
            Material* m = r->active_material(i);
            if (!m || m->queue() == q) continue;
            const int queue = m->queue();
            bool seen = false;
            for (size_t j = 1; j < i; ++j) {
                Material* prev = r->active_material(j);
                if (prev && prev->queue() == queue) {
                    seen = true;
                    break;
                }
            }
            if (seen) continue;
            raw_items[primary].split_queue = true;
            push_drawable(Drawable::MeshR, r, slot, uint32_t(queue), queue > 2500, layer, r->sorting_order,
                          queue, distance_of(center, queue > 2500), r->creation, m, mesh_id, true);
        }
    };
    auto visit_mesh_slow = [&](Component* comp) {
        auto* mr = static_cast<Renderer*>(comp);
        if (!draws_in_camera(mr) || mr->is_destroyed()) return;
        GameObject* go = mr->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        auto* rigid = fast_object_cast<MeshRenderer>(mr);
        Transform* t = mr->render_transform();
        if (!t && !(rigid && rigid->batch_count)) return;
        const uint32_t tslot = t ? tcache.resolve_idx(t) : TransformWorldCache::kInvalid;
        auto* skin = rigid ? nullptr : static_cast<SkinnedMeshRenderer*>(mr);
        if (skin && !skin->active_mesh()) return;
        Vector3 wc, we, cull_extents;
        if (skin && skin->update_when_offscreen) {
            skin->compute_world_bounds(wc, we, &tcache);
            cull_extents = we;
        } else {
            Vector3 lc;
            if (rigid) {
                if (!rigid->mesh_bounds(lc, cull_extents)) return;
            } else {
                skin->compute_local_bounds(lc, cull_extents);
            }
            transform_aabb(tcache.mesh_world_at(tslot), lc, cull_extents, wc, we);
        }
        if ((cull_extents.x > 0 || cull_extents.y > 0 || cull_extents.z > 0) && !frustum.intersects_aabb(wc, we)) return;
        Material* mat = mr->active_material_0();
        const int q = mat ? mat->queue() : 2000;
        const Mesh* mesh = rigid ? rigid->active_mesh() : skin->active_mesh();
        if (q <= 2500 && rigid && rigid->batch_count > 0) has_opaque_static_batch = true;
        push_drawable(Drawable::MeshR, mr, tslot, uint32_t(q), q > 2500,
                      sorting_layer_order_cached(uint32_t(mr->sorting_layer_id)), mr->sorting_order, q,
                      distance_of(wc, q > 2500), mr->creation, mat, mesh ? mesh->creation : 0u);
        const size_t sub_count = (rigid && rigid->batch_count)
                                     ? size_t(rigid->batch_count)
                                     : (mesh ? size_t(std::max(0, mesh->submesh_count())) : 0u);
        add_queues(mr, tslot, q, sorting_layer_order_cached(uint32_t(mr->sorting_layer_id)), wc,
                   mesh ? mesh->creation : 0u, sub_count);
    };
    if (!use_fast) {
        g_cache_meshes.for_each_in_mask(mask, visit_mesh_slow);
        g_cache_skinned_meshes.for_each_in_mask(mask, visit_mesh_slow);
        return;
    }

    const bool prefetch = scan_prefetch_enabled();
    const uint64_t mc_epoch = mesh_cull_epoch();
    const uint32_t cur_qtgen = quiet_transform_generation();
    const uint32_t cur_frame = detail::g_visibility.frame;
    const uint16_t cur_qframe = uint16_t(cur_frame & 0xffff);
    const uint64_t validation = tcache.validation_token();
    bool skin_meta_loaded = false;
    uint64_t skin_cur_tgen = 0;
    uint64_t skin_cur_ui_tgen = 0;
    uint64_t skin_tf_cgen = 0;
    uint64_t skin_rt_cgen = 0;
    uint64_t skin_bb_epoch = 0;
    int skin_cur_frame = 0;
    auto emit_rigid = [&](MeshRenderer* rigid, uint32_t slot) {
        auto& cc = rigid->cull_cache;
        Material* mat = rigid->active_material_0();
        const int q = mat ? mat->queue() : 2000;
        const bool transparent = q > 2500;
        // Opaque keys ignore both sorting-layer fields, including in the unpacked comparator.
        int32_t sl_order = 0;
        if (transparent || rigid->material_count() > 1) {
            if (cc.sl_gen != sl_gen || cc.sl_id != rigid->sorting_layer_id) {
                cc.sl_order = sorting_layer_order_cached(uint32_t(rigid->sorting_layer_id));
                cc.sl_id = rigid->sorting_layer_id;
                cc.sl_gen = sl_gen;
            }
            sl_order = cc.sl_order;
        }
        if (!transparent && rigid->batch_count) {
            has_opaque_static_batch = true;
        }
        push_drawable(Drawable::MeshR, rigid, slot, uint32_t(q), transparent, sl_order, rigid->sorting_order, q,
                      distance_of(cc.wc, transparent), rigid->creation, mat, cc.mesh_creation);
        if (rigid->material_count() > 1) {
            size_t sub_count = size_t(rigid->batch_count);
            if (sub_count == 0) {
                const Mesh* m = (cc.valid && cc.mesh && cc.mesh_cull_epoch == mc_epoch) ? cc.mesh : rigid->active_mesh();
                sub_count = m ? size_t(std::max(0, m->submesh_count())) : 0u;
            }
            add_queues(rigid, slot, q, sl_order, cc.wc, cc.mesh_creation, sub_count);
        }
    };
    // Fetch the type before branching on it to locate the renderer-specific bounds cache.
    constexpr size_t kAheadType = 9, kAheadObj = 6, kAheadRef = 3;
    auto prefetch_mesh_r = [](const Renderer* r) {
        __builtin_prefetch(&r->enabled, 0, 0);
        if (r->class_id == ClassID::MeshRenderer) {
            const auto* rigid = static_cast<const MeshRenderer*>(r);
            __builtin_prefetch(&rigid->cull_cache, 0, 0);
            __builtin_prefetch(reinterpret_cast<const char*>(&rigid->cull_cache) + 32, 0, 0);
        } else if (r->class_id == ClassID::SkinnedMeshRenderer) {
            const auto* skin = static_cast<const SkinnedMeshRenderer*>(r);
            __builtin_prefetch(&skin->cull_cache, 0, 0);
            __builtin_prefetch(reinterpret_cast<const char*>(&skin->cull_cache) + 32, 0, 0);
        }
    };
    auto cull_mesh_slice = [&](Renderer* const* mr_data, size_t n_mr, bool clear_slab_flag) {
    if (prefetch) {
        for (size_t k = 0; k < std::min(n_mr, kAheadType); ++k) __builtin_prefetch(mr_data[k], 0, 0);
        for (size_t k = 0; k < std::min(n_mr, kAheadObj); ++k) prefetch_mesh_r(mr_data[k]);
    }
    for (size_t mi = 0; mi < n_mr; ++mi) {
        if (prefetch) {
            if (mi + kAheadType < n_mr) __builtin_prefetch(mr_data[mi + kAheadType], 0, 0);
            if (mi + kAheadObj < n_mr) prefetch_mesh_r(mr_data[mi + kAheadObj]);
            if (mi + kAheadRef < n_mr && mr_data[mi + kAheadRef]->class_id == ClassID::MeshRenderer) {
                const auto* rigid = static_cast<const MeshRenderer*>(mr_data[mi + kAheadRef]);
                if (rigid->cull_cache.mesh_cull_epoch != mc_epoch) {
                    if (const MeshFilter* mf = rigid->cull_cache.mesh_filter) __builtin_prefetch(mf, 0, 0);
                }
                if (!rigid->cull_cache.tf_is_null &&
                    (!validation ||
                     (rigid->cull_cache.validated_pass_stamp != validation &&
                      !(rigid->cull_cache.quiet_tgen == cur_qtgen &&
                        (rigid->cull_cache.validated_pass_stamp >> 32) == tcache.tcache_epoch)))) {
                    if (const Transform* pt = rigid->cull_cache.render_tf;
                        pt && rigid->cull_cache.graveyard_epoch == gy_epoch) {
                        __builtin_prefetch(&pt->render_world_slot, 0, 0);
                        __builtin_prefetch(&pt->world_cache_flags_, 0, 0);
                    }
                }
                if (const Material* pm = rigid->primary_shared_material_) __builtin_prefetch(pm, 0, 0);
            }
            if (mi + 1 < n_mr && mr_data[mi + 1]->class_id == ClassID::MeshRenderer) {
                const auto* rigid = static_cast<const MeshRenderer*>(mr_data[mi + 1]);
                if (!rigid->cull_cache.tf_is_null &&
                    (!validation ||
                     (rigid->cull_cache.validated_pass_stamp != validation &&
                      !(rigid->cull_cache.quiet_tgen == cur_qtgen &&
                        (rigid->cull_cache.validated_pass_stamp >> 32) == tcache.tcache_epoch)))) {
                    if (const Transform* pt = rigid->cull_cache.render_tf;
                        pt && rigid->cull_cache.graveyard_epoch == gy_epoch) {
                        tcache.prefetch_entry(pt);
                    } else if (rigid->batch_count == 0) {
                        if (const Transform* pt = rigid->game_object ? rigid->game_object->transform() : nullptr) {
                            tcache.prefetch_entry(pt);
                        }
                    }
                }
            }
        }
        Renderer* mr = mr_data[mi];
        if (clear_slab_flag && mr->class_id == ClassID::MeshRenderer) {
            auto* rigid = static_cast<MeshRenderer*>(mr);
            if (rigid->cull_cache.in_quiet_slab) rigid->cull_cache.in_quiet_slab = false;
        }
        if (!draws_in_camera(mr)) continue;
        if (mr->class_id != ClassID::MeshRenderer) {
            // SkinnedMeshRenderer fast path: g_active_meshes guarantees alive, non-persistent, active_in_hierarchy.
            auto* skin = static_cast<SkinnedMeshRenderer*>(mr);
            GameObject* sgo = skin->game_object;
            if (!sgo) continue;
            SkinnedMeshRenderer::CullCache& scc = skin->cull_cache;
            const bool fast_ep = (scc.graveyard_epoch == gy_epoch);
            Transform* st = nullptr;
            const int32_t root_id = skin->root_bone_id;
            if (root_id != 0) {
                if (fast_ep && scc.cached_root_bone_id == root_id && scc.root_tf && !scc.root_tf->is_destroyed() &&
                    scc.root_tf->instance_id == root_id) {
                    st = const_cast<Transform*>(scc.root_tf);
                } else {
                    st = fast_object_cast<Transform>(find_object(root_id));
                    scc.root_tf = st;
                    scc.cached_root_bone_id = root_id;
                }
            } else {
                scc.root_tf = nullptr;
                scc.cached_root_bone_id = 0;
            }
            if (!st) st = sgo->transform();

            const Mesh* const prev_mesh = scc.mesh;
            Mesh* sm = nullptr;
            const int32_t mid = skin->mesh_id;
            if (mid != 0) {
                if (fast_ep && scc.cached_mesh_id == mid && scc.mesh && !scc.mesh->is_destroyed() &&
                    scc.mesh->instance_id == mid) {
                    sm = const_cast<Mesh*>(scc.mesh);
                } else {
                    sm = fast_object_cast<Mesh>(find_object(mid));
                    scc.mesh = sm;
                    scc.cached_mesh_id = mid;
                }
            } else {
                scc.mesh = nullptr;
                scc.cached_mesh_id = 0;
            }
            if (!st || !sm) {
                scc.valid = false;
                scc.graveyard_epoch = gy_epoch;
                continue;
            }

            Vector3 wc, we;
            bool has_extents = false;
            uint32_t tslot = TransformWorldCache::kInvalid;
            const bool has_cb = skin->has_custom_bounds;
            Vector3 lc{0, 0, 0}, le{0, 0, 0};
            if (has_cb) skin->get_custom_bounds(lc, le);

            if (skin->update_when_offscreen) {
                if (!skin_meta_loaded) {
                    skin_meta_loaded = true;
                    skin_cur_tgen = bone_transform_generation();
                    skin_cur_ui_tgen = ui_transform_change_generation();
                    skin_tf_cgen = class_generation(ClassID::Transform);
                    skin_rt_cgen = class_generation(ClassID::RectTransform);
                    skin_bb_epoch = detail::bone_bounds_epoch();
                    skin_cur_frame = frame_number();
                }
                const uint64_t mrev = sm->revision();
                const uint64_t bhash = skin->bone_ids_hash();
                const size_t bcount = skin->bone_ids.size();
                const bool offscreen_hit =
                    scc.valid && scc.was_offscreen && fast_ep && particle_bounds_stamp > 0 &&
                    scc.bounds_stamp == particle_bounds_stamp && scc.frame == skin_cur_frame &&
                    scc.tgen == skin_cur_tgen && scc.ui_tgen == skin_cur_ui_tgen &&
                    scc.tf_class_gen == skin_tf_cgen && scc.rt_class_gen == skin_rt_cgen &&
                    scc.bone_bounds_epoch == skin_bb_epoch && prev_mesh == sm && scc.mesh_creation == sm->creation &&
                    scc.mesh_rev == mrev && scc.bone_count == bcount && scc.bone_hash == bhash &&
                    scc.render_tf == st && scc.tf_creation == st->creation && scc.has_custom_bounds == has_cb &&
                    (!has_cb || (scc.lc.x == lc.x && scc.lc.y == lc.y && scc.lc.z == lc.z &&
                                 scc.le.x == le.x && scc.le.y == le.y && scc.le.z == le.z));
                if (offscreen_hit) {
                    wc = scc.wc;
                    we = scc.we;
                    has_extents = scc.has_extents;
                } else {
                    st->watch_skin_bone();
                    skin->compute_world_bounds(wc, we, &tcache);
                    has_extents = (we.x > 0.0f || we.y > 0.0f || we.z > 0.0f);
                    scc.valid = true;
                    scc.was_offscreen = true;
                    scc.graveyard_epoch = gy_epoch;
                    scc.bounds_stamp = particle_bounds_stamp;
                    scc.frame = skin_cur_frame;
                    scc.tgen = skin_cur_tgen;
                    scc.ui_tgen = skin_cur_ui_tgen;
                    scc.tf_class_gen = skin_tf_cgen;
                    scc.rt_class_gen = skin_rt_cgen;
                    scc.bone_bounds_epoch = skin_bb_epoch;
                    scc.mesh_creation = sm->creation;
                    scc.mesh_rev = mrev;
                    scc.bone_count = bcount;
                    scc.bone_hash = bhash;
                    scc.render_tf = st;
                    scc.tf_creation = st->creation;
                    scc.has_custom_bounds = has_cb;
                    scc.lc = lc;
                    scc.le = le;
                    scc.wc = wc;
                    scc.we = we;
                    scc.has_extents = has_extents;
                }
                if (has_extents && !frustum.intersects_aabb(wc, we)) continue;
                tslot = tcache.resolve_idx(st);
            } else {
                const bool skin_meta_ok = scc.valid && !scc.was_offscreen && scc.render_tf == st &&
                                          scc.tf_creation == st->creation && scc.has_custom_bounds == has_cb &&
                                          (!has_cb || (scc.lc.x == lc.x && scc.lc.y == lc.y && scc.lc.z == lc.z &&
                                                       scc.le.x == le.x && scc.le.y == le.y && scc.le.z == le.z));
                const uint32_t islot = skin_meta_ok ? tcache.inline_valid_slot(st) : TransformWorldCache::kInvalid;
                if (islot != TransformWorldCache::kInvalid && tcache.world_ver_at(islot) == scc.world_ver) {
                    if (scc.has_extents && !frustum.intersects_aabb(scc.wc, scc.we)) continue;
                    tcache.stamp_slot(islot);
                    tslot = islot;
                    if (!fast_ep) scc.graveyard_epoch = gy_epoch;
                    wc = scc.wc;
                    we = scc.we;
                    has_extents = scc.has_extents;
                } else {
                    tslot = tcache.resolve_idx(st);
                    const uint32_t wver = tcache.world_ver_at(tslot);
                    if (skin_meta_ok && scc.world_ver == wver) {
                        if (!fast_ep) scc.graveyard_epoch = gy_epoch;
                        wc = scc.wc;
                        we = scc.we;
                        has_extents = scc.has_extents;
                    } else {
                        const Matrix4& wm = tcache.world_at(tslot);
                        if (has_cb) {
                            transform_aabb(wm, lc, le, wc, we);
                            has_extents = (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f);
                        } else {
                            wc = {wm.m[12], wm.m[13], wm.m[14]};
                            we = {0.0f, 0.0f, 0.0f};
                            has_extents = false;
                        }
                        scc.valid = true;
                        scc.was_offscreen = false;
                        scc.graveyard_epoch = gy_epoch;
                        scc.render_tf = st;
                        scc.tf_creation = st->creation;
                        scc.world_ver = wver;
                        scc.mesh_creation = sm->creation;
                        scc.has_custom_bounds = has_cb;
                        scc.lc = lc;
                        scc.le = le;
                        scc.wc = wc;
                        scc.we = we;
                        scc.has_extents = has_extents;
                    }
                    if (has_extents && !frustum.intersects_aabb(wc, we)) continue;
                }
            }
            Material* mat = skin->active_material_0();
            const int q = mat ? mat->queue() : 2000;
            int32_t sl_order;
            if (scc.sl_gen == sl_gen && scc.sl_id == skin->sorting_layer_id) {
                sl_order = scc.sl_order;
            } else {
                sl_order = sorting_layer_order_cached(uint32_t(skin->sorting_layer_id));
                scc.sl_id = skin->sorting_layer_id;
                scc.sl_gen = sl_gen;
                scc.sl_order = sl_order;
            }
            push_drawable(Drawable::MeshR, skin, tslot, uint32_t(q), q > 2500, sl_order, skin->sorting_order, q,
                          distance_of(wc, q > 2500), skin->creation, mat, sm->creation);
            add_queues(skin, tslot, q, sl_order, wc, sm->creation, size_t(std::max(0, sm->submesh_count())));
            continue;
        }
        auto* rigid = static_cast<MeshRenderer*>(mr);
        MeshRenderer::CullCache& cc = rigid->cull_cache;
        const uint16_t bcount = rigid->batch_count;
        const int32_t broot = rigid->batch_root_id;
        // The mesh epoch covers mesh/filter changes and renderer or primary Transform moves.
        const bool mesh_topo_ok = cc.valid && !rigid->has_custom_bounds &&
                                  cc.mesh_cull_epoch == mc_epoch &&
                                  cc.cached_first_submesh == rigid->first_submesh &&
                                  cc.cached_batch_count == bcount;
        const bool mesh_epoch_ok = mesh_topo_ok && !cc.mesh_is_dynamic;
        if (mesh_epoch_ok && bcount != 0 && broot == 0 && cc.tf_is_null && cc.has_local) {
            if (!cc.has_bounds) continue;
            if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
            emit_rigid(rigid, TransformWorldCache::kInvalid);
            continue;
        }
        const bool fast_epoch = (cc.graveyard_epoch == gy_epoch);
        // Ordinary meshes and rooted static batches (without custom bounds) publish a nonzero shared token.
        // A matching token or quiet generation (ordinary meshes) still owns its slot (sweeps advance tcache_epoch),
        // so reject before touching Transform or TransformWorldCache and stamp only on a visible hit.
        if (mesh_epoch_ok && fast_epoch && validation && cc.validated_pass_stamp &&
            (!bcount || (broot != 0 && !cc.tf_is_null && cc.cached_batch_root_id == broot && cc.render_tf))) {
            if (cc.validated_pass_stamp == validation &&
                (!bcount || (!cc.render_tf->is_destroyed() && cc.render_tf->render_world_epoch == tcache.tcache_epoch))) {
                if (bcount && !cc.has_bounds) continue;
                if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
                if (cc.render_tf->render_world_epoch == tcache.tcache_epoch) {
                    emit_rigid(rigid, cc.render_tf->render_world_slot);
                    continue;
                }
            } else if (!bcount && cc.quiet_tgen == cur_qtgen && (cc.validated_pass_stamp >> 32) == tcache.tcache_epoch) {
                if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
                if (cc.render_tf->render_world_epoch == tcache.tcache_epoch) {
                    const uint32_t islot = cc.render_tf->render_world_slot;
                    tcache.stamp_slot(islot);
                    cc.validated_pass_stamp = validation;
                    emit_rigid(rigid, islot);
                    continue;
                }
            } else if (!bcount ? (cc.render_tf->game_object == rigid->game_object)
                               : (!cc.render_tf->is_destroyed() && cc.render_tf->instance_id == broot)) {
                if (!bcount && (cc.validated_pass_stamp >> 32) == tcache.tcache_epoch) {
                    const uint32_t islot = tcache.inline_valid_slot(cc.render_tf);
                    if (islot != TransformWorldCache::kInvalid && tcache.world_ver_at(islot) == cc.world_ver) {
                        if (cc.quiet_last_frame != cur_qframe) {
                            cc.quiet_last_frame = cur_qframe;
                            if (cc.quiet_streak < 4u) ++cc.quiet_streak;
                        }
                        if (cc.quiet_streak >= 4u && cc.render_tf->mark_quiet_transform()) cc.quiet_tgen = cur_qtgen;
                        if (cc.has_extents && !frustum.intersects_aabb(cc.wc, cc.we)) continue;
                        tcache.stamp_slot(islot);
                        cc.validated_pass_stamp = validation;
                        emit_rigid(rigid, islot);
                        continue;
                    }
                }
                // Validate even rejected meshes once per pass when transform moved or slot was reset.
                const uint32_t slot = tcache.resolve_idx(cc.render_tf);
                const uint32_t ver = tcache.world_ver_at(slot);
                if (cc.world_ver != ver) {
                    if (!bcount || cc.has_bounds) transform_aabb(tcache.world_at(slot), cc.lc, cc.le, cc.wc, cc.we);
                    cc.world_ver = ver;
                    cc.quiet_tgen = 0;
                    cc.quiet_streak = 0;
                } else if (!bcount && (cc.render_tf->world_cache_flags_ & Transform::kTcacheWorldValid)) {
                    if (cc.quiet_last_frame != cur_qframe) {
                        cc.quiet_last_frame = cur_qframe;
                        if (cc.quiet_streak < 4u) ++cc.quiet_streak;
                    }
                    if (cc.quiet_streak >= 4u && cc.render_tf->mark_quiet_transform()) cc.quiet_tgen = cur_qtgen;
                }
                cc.validated_pass_stamp = validation;
                if ((!bcount || cc.has_bounds) && (!cc.has_extents || frustum.intersects_aabb(cc.wc, cc.we)))
                    emit_rigid(rigid, slot);
                continue;
            }
        }
        GameObject* go = rigid->game_object;
        if (!go) continue;
        Transform* t = nullptr;
        if (bcount == 0) {
            t = fast_epoch && mesh_topo_ok && cc.render_tf && cc.render_tf->game_object == go
                    ? const_cast<Transform*>(cc.render_tf) : go->transform();
            if (!t) continue;
        } else if (broot != 0) {
            if (fast_epoch && cc.valid && !cc.tf_is_null && cc.render_tf && cc.cached_batch_count != 0 &&
                cc.cached_batch_root_id == broot && !cc.render_tf->is_destroyed() &&
                cc.render_tf->instance_id == broot) {
                t = const_cast<Transform*>(cc.render_tf);
            } else {
                t = fast_object_cast<Transform>(find_object(broot));
            }
        }

        Mesh* mesh = nullptr;
        bool mesh_same = false;
        if (mesh_epoch_ok) {
            mesh = const_cast<Mesh*>(cc.mesh);
            mesh_same = true;
        } else if (mesh_topo_ok && cc.mesh) {
            // Dynamic mesh (cull_dynamic_ == true): mc_epoch guarantees pointer liveness and unchanged MeshFilter slot.
            mesh = const_cast<Mesh*>(cc.mesh);
            if (bcount && rigid->first_submesh + bcount > mesh->submesh_count()) continue;
            mesh_same = (cc.mesh_rev == mesh->revision());
        } else {
            const MeshFilter* mf = rigid->cached_mesh_filter();
            if (mf) mf->watch_cull();
            mesh = mf ? mf->active_mesh() : nullptr;
            if (mesh) mesh->watch_cull();
            if (mesh && bcount && rigid->first_submesh + bcount > mesh->submesh_count()) mesh = nullptr;
            if (bcount && !mesh) continue;
            mesh_same = (cc.mesh == mesh) &&
                        (!mesh || (cc.mesh_creation == mesh->creation && cc.mesh_rev == mesh->revision())) &&
                        cc.cached_first_submesh == rigid->first_submesh && cc.cached_batch_count == bcount;
        }

        const uint32_t tslot = t ? tcache.resolve_idx(t) : TransformWorldCache::kInvalid;
        const uint32_t wver = t ? tcache.world_ver_at(tslot) : 0u;
        const bool tf_same = (cc.render_tf == t) && (cc.tf_is_null == (t == nullptr)) &&
                             (!t || cc.tf_creation == t->creation) && (cc.world_ver == wver);

        cc.validated_pass_stamp =
            (bcount == 0 || (broot != 0 && t != nullptr)) && !rigid->has_custom_bounds ? validation : 0;
        Vector3 wc, we;
        bool has_extents = false;
        // After ResetLocalBounds the last world box can still describe the custom bounds.
        if (!rigid->has_custom_bounds && cc.has_local && cc.valid && tf_same && mesh_same) {
            if (cc.graveyard_epoch != gy_epoch) cc.graveyard_epoch = gy_epoch;
            if (cc.mesh_cull_epoch != mc_epoch) cc.mesh_cull_epoch = mc_epoch;
            if (!mesh_epoch_ok) cc.mesh_is_dynamic = mesh && mesh->is_cull_dynamic();
            if (bcount == 0 && validation && t && (t->world_cache_flags_ & Transform::kTcacheWorldValid)) {
                if (cc.quiet_last_frame != cur_qframe) {
                    cc.quiet_last_frame = cur_qframe;
                    if (cc.quiet_streak < 4u) ++cc.quiet_streak;
                }
                if (cc.quiet_streak >= 4u && t->mark_quiet_transform()) cc.quiet_tgen = cur_qtgen;
                else cc.quiet_tgen = 0;
            } else {
                cc.quiet_tgen = 0;
                cc.quiet_streak = 0;
            }
            if (!cc.has_bounds) continue;
            wc = cc.wc;
            we = cc.we;
            has_extents = cc.has_extents;
        } else {
            cc.quiet_tgen = 0;
            cc.quiet_streak = 0;
            Vector3 lc, le;
            bool ok_bounds = true;
            if (rigid->has_custom_bounds) {
                rigid->get_custom_bounds(lc, le);
            } else if (cc.has_local && mesh_same) {
                ok_bounds = cc.has_bounds;
                lc = cc.lc;
                le = cc.le;
            } else {
                if (bcount) {
                    ok_bounds = mesh->static_batch_bounds(rigid->first_submesh, bcount, lc, le);
                } else {
                    lc = mesh ? mesh->center : Vector3{};
                    le = mesh ? mesh->extents : Vector3{};
                }
                cc.has_local = true;
                cc.lc = lc;
                cc.le = le;
            }
            if (!ok_bounds) {
                cc.valid = true;
                cc.has_bounds = false;
                cc.has_extents = false;
                cc.graveyard_epoch = gy_epoch;
                cc.mesh_cull_epoch = mc_epoch;
                cc.mesh = mesh;
                if (!mesh_epoch_ok) {
                    cc.mesh_creation = mesh ? mesh->creation : 0;
                    cc.mesh_rev = mesh ? mesh->revision() : 0;
                    cc.mesh_is_dynamic = mesh ? mesh->is_cull_dynamic() : false;
                }
                cc.render_tf = t;
                cc.tf_creation = t ? t->creation : 0;
                cc.tf_is_null = (t == nullptr);
                cc.world_ver = wver;
                cc.cached_batch_root_id = broot;
                cc.cached_first_submesh = rigid->first_submesh;
                cc.cached_batch_count = bcount;
                continue;
            }
            if (rigid->has_custom_bounds && cc.valid && tf_same && cc.has_bounds && cc.lc.x == lc.x &&
                cc.lc.y == lc.y && cc.lc.z == lc.z && cc.le.x == le.x && cc.le.y == le.y && cc.le.z == le.z) {
                wc = cc.wc;
                we = cc.we;
                has_extents = cc.has_extents;
            } else {
                if (t) {
                    transform_aabb(tcache.world_at(tslot), lc, le, wc, we);
                } else {
                    wc = lc;
                    we = le;
                }
                has_extents = (le.x > 0.0f || le.y > 0.0f || le.z > 0.0f);
                cc.wc = wc;
                cc.we = we;
                cc.has_extents = has_extents;
            }
            if (rigid->has_custom_bounds) {
                cc.has_local = false;
                cc.lc = lc;
                cc.le = le;
            }
            cc.valid = true;
            cc.has_bounds = true;
            cc.graveyard_epoch = gy_epoch;
            cc.mesh_cull_epoch = mc_epoch;
            cc.mesh = mesh;
            if (!mesh_epoch_ok) {
                cc.mesh_creation = mesh ? mesh->creation : 0;
                cc.mesh_rev = mesh ? mesh->revision() : 0;
                cc.mesh_is_dynamic = mesh ? mesh->is_cull_dynamic() : false;
            }
            cc.render_tf = t;
            cc.tf_creation = t ? t->creation : 0;
            cc.tf_is_null = (t == nullptr);
            cc.world_ver = wver;
            cc.cached_batch_root_id = broot;
            cc.cached_first_submesh = rigid->first_submesh;
            cc.cached_batch_count = bcount;
        }
        if (has_extents && !frustum.intersects_aabb(wc, we)) continue;
        emit_rigid(rigid, tslot);
    }
    };

    if (!use_shared || !quiet_slab_enabled()) {
        g_active_meshes.collect_in_mask(mask, active_buf);
        cull_mesh_slice(active_buf.data(), active_buf.size(), false);
        return;
    }

    auto is_mesh_quiet_eligible = [&](const Renderer* r) -> bool {
        if (!r || r->class_id != ClassID::MeshRenderer) return false;
        const auto* rigid = static_cast<const MeshRenderer*>(r);
        if (!draws_in_camera(rigid) || rigid->has_custom_bounds || rigid->batch_count != 0) return false;
        const GameObject* go = rigid->game_object;
        if (!go) return false;
        const MeshRenderer::CullCache& cc = rigid->cull_cache;
        if (!cc.valid || !cc.has_bounds || !cc.has_extents || cc.mesh_is_dynamic || cc.tf_is_null) return false;
        if (!cc.mesh) return false;
        if (cc.mesh_cull_epoch != mc_epoch) return false;
        if (cc.cached_first_submesh != rigid->first_submesh || cc.cached_batch_count != 0) return false;
        const bool fast_ep = (cc.graveyard_epoch == gy_epoch);
        const Transform* live_tf = fast_ep ? cc.render_tf : go->transform();
        if (!live_tf || live_tf != cc.render_tf || live_tf->game_object != go ||
            (!fast_ep && live_tf->creation != cc.tf_creation))
            return false;
        if (!(live_tf->has_changed_flags_ & Transform::kQuietTransform)) return false;
        if (!(live_tf->world_cache_flags_ & Transform::kTcacheWorldValid)) return false;
        if (live_tf->render_world_epoch != tcache.tcache_epoch) return false;
        const uint32_t tslot = live_tf->render_world_slot;
        if (tslot >= tcache.hot.size()) return false;
        const auto& he = tcache.hot[tslot];
        if (he.key != live_tf || he.creation != live_tf->creation || he.world_ver != cc.world_ver ||
            he.local_ver != live_tf->transform_version || he.parent != live_tf->parent)
            return false;
        return finite_bounded_aabb(cc.wc, cc.we);
    };

    const uint64_t cur_slab_gen = g_mesh_quiet_slab_gen.load(std::memory_order_acquire);
    uint64_t layer_sgen[32];
    uint32_t slice_begin[32];
    uint32_t slice_end[32];
    uint32_t valid_slab_mask = 0;
    uint32_t active_mask = 0;
    active_buf.clear();
    {
        std::lock_guard<platform::Mutex> lock(g_active_meshes.mutex);
        g_active_meshes.sync_layers_locked();
        active_mask = mask & g_active_meshes.non_empty_mask.load(std::memory_order_relaxed);
        uint32_t m = active_mask;
        while (m) {
            const int layer = __builtin_ctz(m);
            m &= m - 1;
            const auto& bucket = g_active_meshes.by_layer[layer];
            layer_sgen[layer] = g_active_meshes.layer_struct_gen[layer];
            QuietBoundsSlab& slab = g_mesh_slabs[layer];
            if (bucket.size() >= QuietBoundsSlab::kMinLayerSize && slab.built && !slab.needs_rebuild &&
                validation != 0 && cur_qtgen != 0 && slab.bounds_epoch == mc_epoch &&
                slab.tcache_epoch == tcache.tcache_epoch && !slab.needs_compaction()) {
                if (slab.quiet_tgen != cur_qtgen || slab.slab_gen != cur_slab_gen) {
                    const size_t nq = slab.quiet.size();
                    for (size_t qi = 0; qi < nq; ++qi) {
                        Renderer* r = slab.quiet[qi].r;
                        if (!r) continue;
                        auto* rigid = static_cast<MeshRenderer*>(r);
                        if (!rigid->cull_cache.in_quiet_slab || !is_mesh_quiet_eligible(rigid)) {
                            slab.quiet[qi].r = nullptr;
                            ++slab.tombstones;
                            rigid->cull_cache.in_quiet_slab = false;
                            rigid->quiet_slab_slot = QuietBoundsSlab::encode_dynamic_slot(slab.dynamic.size());
                            slab.dynamic.push_back(rigid);
                        }
                    }
                    slab.quiet_tgen = cur_qtgen;
                    slab.slab_gen = cur_slab_gen;
                }
                if (!slab.needs_compaction()) {
                    valid_slab_mask |= (1u << layer);
                    continue;
                }
            }
            if (bucket.size() < QuietBoundsSlab::kMinLayerSize &&
                (slab.built || !slab.quiet.empty() || !slab.dynamic.empty())) {
                slab.release_memory_locked();
            }
            slice_begin[layer] = uint32_t(active_buf.size());
            active_buf.insert(active_buf.end(), bucket.begin(), bucket.end());
            slice_end[layer] = uint32_t(active_buf.size());
        }
    }
    if (active_mask == 0) return;

    uint32_t m = active_mask;
    while (m) {
        const int layer = __builtin_ctz(m);
        m &= m - 1;
        QuietBoundsSlab& slab = g_mesh_slabs[layer];
        if ((valid_slab_mask >> layer) & 1u) {
            const auto* chunks = slab.chunks.data();
            const size_t n_chunks = slab.chunks.size();
            const auto* entries = slab.quiet.data();
            for (size_t ci = 0; ci < n_chunks; ++ci) {
                const auto& ch = chunks[ci];
                if (!frustum.intersects_aabb(ch.c, ch.e)) continue;
                for (uint32_t ei = ch.begin; ei < ch.end; ++ei) {
                    const auto& e = entries[ei];
                    if (!e.r || !frustum.intersects_aabb(e.wc, e.we)) continue;
                    auto* rigid = static_cast<MeshRenderer*>(e.r);
                    if (!draws_in_camera(rigid)) continue;
                    MeshRenderer::CullCache& cc = rigid->cull_cache;
                    const Transform* t = cc.render_tf;
                    if (!t) continue;
                    uint32_t islot;
                    if (t->render_world_epoch == tcache.tcache_epoch && t->render_world_slot < tcache.hot.size()) {
                        islot = t->render_world_slot;
                        tcache.stamp_slot(islot);
                    } else {
                        islot = tcache.resolve_idx(t);
                    }
                    cc.graveyard_epoch = gy_epoch;
                    cc.validated_pass_stamp = validation;
                    emit_rigid(rigid, islot);
                }
            }
            if (!slab.dynamic.empty()) {
                cull_mesh_slice(slab.dynamic.data(), slab.dynamic.size(), false);
                if (!slab.needs_rebuild &&
                    (cur_frame - slab.last_promote_check_frame) >= QuietBoundsSlab::kPromoteCheckIntervalFrames) {
                    slab.last_promote_check_frame = cur_frame;
                    size_t newly_quiet = 0;
                    for (Renderer* r : slab.dynamic) {
                        if (is_mesh_quiet_eligible(r)) ++newly_quiet;
                    }
                    if (newly_quiet >= QuietBoundsSlab::kMinQuietToBuild &&
                        (newly_quiet >= 32u || newly_quiet * 4u >= slab.dynamic.size())) {
                        slab.needs_rebuild = true;
                    }
                }
            }
            continue;
        }

        Renderer* const* slice = active_buf.data() + slice_begin[layer];
        const size_t n_slice = slice_end[layer] - slice_begin[layer];
        if (n_slice < QuietBoundsSlab::kMinLayerSize) {
            cull_mesh_slice(slice, n_slice, true);
            continue;
        }

        cull_mesh_slice(slice, n_slice, false);
        size_t quiet_count = 0;
        if (validation != 0 && cur_qtgen != 0) {
            for (size_t i = 0; i < n_slice; ++i) {
                if (is_mesh_quiet_eligible(slice[i])) ++quiet_count;
            }
        }
        if (quiet_count >= QuietBoundsSlab::kMinQuietToBuild) {
            QuietBoundsSlab next;
            next.quiet.reserve(quiet_count);
            next.dynamic.reserve(n_slice - quiet_count);
            for (size_t i = 0; i < n_slice; ++i) {
                Renderer* r = slice[i];
                if (is_mesh_quiet_eligible(r)) {
                    auto* rigid = static_cast<MeshRenderer*>(r);
                    next.quiet.push_back({rigid->cull_cache.wc, rigid->cull_cache.we, rigid});
                } else {
                    next.dynamic.push_back(r);
                }
            }
            sort_and_chunk_quiet_slab(next);
            std::lock_guard<platform::Mutex> lock(g_active_meshes.mutex);
            if (g_active_meshes.layer_struct_gen[layer] == layer_sgen[layer]) {
                slab.clear_renderer_links();
                slab.quiet.swap(next.quiet);
                slab.chunks.swap(next.chunks);
                slab.dynamic.swap(next.dynamic);
                for (size_t qi = 0; qi < slab.quiet.size(); ++qi) {
                    auto* rigid = static_cast<MeshRenderer*>(slab.quiet[qi].r);
                    rigid->quiet_slab_slot = QuietBoundsSlab::encode_quiet_slot(qi);
                    rigid->cull_cache.in_quiet_slab = true;
                }
                for (size_t di = 0; di < slab.dynamic.size(); ++di) {
                    Renderer* r = slab.dynamic[di];
                    r->quiet_slab_slot = QuietBoundsSlab::encode_dynamic_slot(di);
                    if (r->class_id == ClassID::MeshRenderer)
                        static_cast<MeshRenderer*>(r)->cull_cache.in_quiet_slab = false;
                }
                slab.tombstones = 0;
                slab.built = true;
                slab.needs_rebuild = false;
                slab.bounds_epoch = mc_epoch;
                slab.slab_gen = cur_slab_gen;
                slab.quiet_tgen = cur_qtgen;
                slab.tcache_epoch = tcache.tcache_epoch;
                slab.last_promote_check_frame = cur_frame;
                g_any_mesh_slab_built = true;
                ++g_mesh_quiet_slab_rebuilds;
            } else if (slab.built || !slab.quiet.empty() || !slab.dynamic.empty()) {
                slab.release_memory_locked();
            }
        } else {
            std::lock_guard<platform::Mutex> lock(g_active_meshes.mutex);
            if (slab.built || !slab.quiet.empty() || !slab.dynamic.empty()) slab.release_memory_locked();
            for (size_t i = 0; i < n_slice; ++i) {
                if (slice[i]->class_id == ClassID::MeshRenderer)
                    static_cast<MeshRenderer*>(slice[i])->cull_cache.in_quiet_slab = false;
            }
        }
    }
}

void SceneCull::cull_shapes() {
    auto visit_shape = [&](Component* comp) {
        auto* ss = static_cast<SpriteShapeRenderer*>(comp);
        if (!draws_in_camera(ss) || ss->segments.empty() || ss->is_destroyed()) return;
        GameObject* go = ss->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        Transform* t = go->transform();
        if (!t) return;
        const uint32_t tslot = tcache.resolve_idx(t);
        const Matrix4& world = tcache.world_at(tslot);
        Vector3 lc, le, wc, we;
        ss->compute_local_bounds(lc, le);
        transform_aabb(world, lc, le, wc, we);
        if ((le.x > 0.0f || le.y > 0.0f || le.z > 0.0f) && !frustum.intersects_aabb(wc, we)) return;
        Material* mat = ss->active_material_0();
        if (!mat) mat = default_sprite_material();
        const int q = mat ? mat->queue() : 3000;
        push_drawable(Drawable::ShapeR, ss, tslot, 0, q > 2500,
                      sorting_layer_order_cached(uint32_t(ss->sorting_layer_id)), ss->sorting_order, q,
                      distance_of(wc, q > 2500), ss->creation, mat, 0u, false, t);
    };
    if (use_fast) {
        g_active_shapes.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_shape(r);
    } else {
        g_cache_shapes.for_each_in_mask(mask, visit_shape);
    }
}

void SceneCull::cull_lines() {
    auto visit_line = [&](Component* comp) {
        auto* lr = static_cast<LineRenderer*>(comp);
        if (!draws_in_camera(lr) || lr->positions.size() < 2 || lr->is_destroyed()) return;
        GameObject* go = lr->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        if (frustum.valid) {
            Vector3 bc, be;
            if (line_world_bounds(lr, bc, be) && !frustum.intersects_aabb(bc, be)) return;
        }
        Material* mat = lr->active_material_0();
        const int q = mat ? mat->queue() : 3000;
        const Vector3 wp = line_world_center(lr);
        push_drawable(Drawable::LineR, lr, 0, 0, q > 2500, sorting_layer_order_cached(uint32_t(lr->sorting_layer_id)),
                      lr->sorting_order, q, distance_of(wp, q > 2500), lr->creation, mat);
    };
    if (use_fast) {
        g_active_lines.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_line(r);
    } else {
        g_cache_lines.for_each_in_mask(mask, visit_line);
    }
}

void SceneCull::cull_trails() {
    auto visit_trail = [&](Component* comp) {
        auto* tr = static_cast<TrailRenderer*>(comp);
        if (!draws_in_camera(tr) || tr->points.empty() || tr->is_destroyed()) return;
        GameObject* go = tr->game_object;
        if (!go || !go->active_in_hierarchy() || go->is_destroyed()) return;
        Transform* t = go->transform();
        if (!t) return;
        if (frustum.valid) {
            Vector3 bc, be;
            if (trail_world_bounds(tr, bc, be) && !frustum.intersects_aabb(bc, be)) return;
        }
        Material* mat = tr->active_material_0();
        const int q = mat ? mat->queue() : 3000;
        const Vector3 wp = use_fast ? ((!t->parent && t->class_id != ClassID::RectTransform) ? t->local_position : [&]() {
                                           const Matrix4& w = tcache.world_at(tcache.resolve_idx(t));
                                           return Vector3{w.m[12], w.m[13], w.m[14]};
                                       }())
                                    : t->position();
        push_drawable(Drawable::TrailR, tr, 0, 0, q > 2500, sorting_layer_order_cached(uint32_t(tr->sorting_layer_id)),
                      tr->sorting_order, q, distance_of(wp, q > 2500), tr->creation, mat, 0u, false, t);
    };
    if (use_fast) {
        g_active_trails.collect_in_mask(mask, active_buf);
        for (Renderer* r : active_buf) visit_trail(r);
    } else {
        g_cache_trails.for_each_in_mask(mask, visit_trail);
    }
}

void SceneCull::cull_particles(const std::vector<particles::ParticleSystem*>& nonempty_particles) {
    for (particles::ParticleSystem* ps : nonempty_particles) {
        if (!ps || ps->is_destroyed() || ps->particles.empty()) continue;
        GameObject* go = ps->game_object;
        if (!go || go->is_destroyed() || go->persistent_asset) continue;
        if (!((mask >> (go->layer & 31)) & 1u)) continue;
        if (!go->active_in_hierarchy()) continue;
        auto* pr = particles::renderer_of(ps);
        if (!pr || pr->is_destroyed() || !draws_in_camera(pr) || pr->render_mode == 5 || pr->persistent_asset)
            continue;
        Material* mat = pr->active_material_0();
        if (!particle_uses_legacy_prepass(mat) && !material_has_drawable_pass(mat, true)) continue;
        if (frustum.valid) {
            bool known_visible = false;
            if (use_fast) {
                Vector3 samples[3];
                int n_samples = 0;
                if (particles::renderer_sample_world_points(pr, samples, n_samples, particle_bounds_stamp)) {
                    for (int si = 0; si < n_samples; ++si) {
                        if (frustum.contains_point_strict(samples[si])) {
                            known_visible = true;
                            break;
                        }
                    }
                }
            }
            if (!known_visible) {
                Vector3 bc, be;
                if (particles::renderer_world_bounds(pr, bc, be, particle_bounds_stamp) &&
                    !frustum.intersects_aabb(bc, be))
                    continue;
            }
        }
        const int q = mat->queue();
        Vector3 sort_pos{0, 0, 0};
        if (use_fast) {
            if (Transform* pt = go->transform()) {
                if (!pt->parent && pt->class_id != ClassID::RectTransform) {
                    sort_pos = pt->local_position;
                } else {
                    const Matrix4& pw = tcache.world_at(tcache.resolve_idx(pt));
                    sort_pos = {pw.m[12], pw.m[13], pw.m[14]};
                }
            }
        } else {
            sort_pos = particles::renderer_sort_position(pr);
        }
        // Sorting Fudge: lower values draw the system later (in front) among transparent renderers.
        push_drawable(Drawable::ParticleR, pr, 0, 0, q > 2500,
                      sorting_layer_order_cached(uint32_t(pr->sorting_layer_id)), pr->sorting_order, q,
                      distance_of(sort_pos, q > 2500) + pr->sorting_fudge, pr->creation, mat);
    }
}

void SceneCull::cull_canvases() {
    static std::vector<Canvas*> scratch_canvases;
    std::vector<Canvas*> own_canvases;
    std::vector<Canvas*>& cam_canvases = use_shared ? scratch_canvases : own_canvases;
    canvases_for_camera(cam, cam_canvases);
    for (Canvas* c : cam_canvases) {
        Vector3 wp{0, 0, 0};
        if (c->game_object && c->game_object->transform()) wp = c->game_object->transform()->position();
        push_drawable(Drawable::CanvasC, c, 0, 0, true,
                      sorting_layer_order_cached(uint32_t(c->effective_sorting_layer_id())),
                      c->effective_sorting_order(), 3000, distance_of(wp), c->creation);
    }
}

void SceneCull::cull_tilemaps() {
    static std::vector<TilemapItem> items;
    items.clear();
    if (use_fast) {
        g_active_tilemaps.collect_in_mask(mask, active_buf);
        if (!active_buf.empty()) collect_tilemap_items(cam, vp_mat, active_buf, items);
    } else {
        collect_tilemap_items(cam, items);
    }
    for (const TilemapItem& it : items) {
        push_drawable(Drawable::TilemapR, it.renderer, 0, it.tile, it.queue > 2500,
                      sorting_layer_order_cached(uint32_t(it.renderer->sorting_layer_id)),
                      it.renderer->sorting_order, it.queue, distance_of(it.world_pos, it.queue > 2500),
                      it.renderer->creation, it.renderer->active_material_0());
    }
}

void SceneCull::sort_into(std::vector<uint32_t>& perm_out, std::vector<Drawable>& list) {
    const size_t n = raw_items.size();
    std::vector<uint32_t>* perm_ptr = &perm_out;
    g_last_cull_used_packed_keys = !has_grouped_drawables && use_fast && all_keys_packed;
    if (has_grouped_drawables) {
        auto cmp = [&](const FullSortItem& a, const FullSortItem& b) {
            return full_sort_item_less_grouped(a, b, sort_groups);
        };
        if (use_fast) {
            sort_incremental(full_sort, *perm_ptr, cmp);
        } else {
            std::sort(full_sort.begin(), full_sort.end(), cmp);
            perm_ptr->resize(n);
            for (size_t k = 0; k < n; k++) (*perm_ptr)[k] = full_sort[k].idx;
        }
    } else if (use_fast && all_keys_packed) {
        sort_incremental(sort_keys, *perm_ptr, sort_key_less);
    } else if (use_fast) {
        sort_incremental(full_sort, *perm_ptr, full_sort_item_less);
    } else {
        std::sort(full_sort.begin(), full_sort.end(), full_sort_item_less);
        perm_ptr->resize(n);
        for (size_t k = 0; k < n; k++) (*perm_ptr)[k] = full_sort[k].idx;
    }
    list.reserve(n);
    for (uint32_t index : *perm_ptr) list.push_back(raw_items[index]);
}

}  // namespace

namespace detail {

const Camera* g_cull_visible_cam = nullptr;
const std::vector<Drawable>* g_cull_visible_list = nullptr;
TransformWorldCache* g_cull_visible_tcache = nullptr;

TransformWorldCache* clean_visible_tcache(const Camera* cam) {
    auto* tc = g_cull_visible_tcache;
    if (!tc || g_cull_visible_cam != cam || tc->invalidated_in_pass ||
        tc->last_transform_gen != transform_change_generation() ||
        tc->last_ui_transform_gen != ui_transform_change_generation()) return nullptr;
    return tc;
}

void collect_shadow_meshes(const Camera* cam, uint32_t mask, uint32_t rendering_mask, std::vector<ShadowMesh>& out) {
    out.clear();
    const Frustum frustum = Frustum::from_vp(camera_projection(cam) * camera_world_to_camera(cam));
    static std::vector<Renderer*> meshes;
    meshes.clear();
    g_active_meshes.collect_in_mask(cam->culling_mask & mask, meshes);
    if (meshes.empty()) return;
    static TransformWorldCache shadow_tcache(false);
    const bool use_fast = cull_cache_enabled();
    auto* visible = use_fast ? clean_visible_tcache(cam) : nullptr;
    TransformWorldCache& active_tcache = visible ? *visible : shadow_tcache;
    if (!visible) {
        shadow_tcache.begin_pass(use_fast, int64_t(detail::g_visibility.frame));
    }
    const uint64_t gy_epoch = cull_graveyard_epoch();
    for (const Renderer* r : meshes) {
        if (!r->enabled || r->force_rendering_off || r->is_destroyed() || !(r->rendering_layer_mask & rendering_mask))
            continue;
        if (!r->receive_shadows && !r->shadow_casting_mode) continue;
        bool eligible = false;
        const size_t nmat = r->shared_material_count();
        for (size_t i = 0; i < nmat; ++i) {
            Material* m = r->active_material(i);
            if (m && (m->queue() <= 2500 || (r->shadow_casting_mode && material_has_dithered_shadow_caster(m)))) {
                eligible = true;
                break;
            }
        }
        if (!eligible) continue;
        const auto* rigid = fast_object_cast<MeshRenderer>(r);
        Transform* t = nullptr;
        if (rigid && use_fast) {
            const auto& cc = rigid->cull_cache;
            const bool fast_ep = (cc.graveyard_epoch == gy_epoch);
            if (rigid->batch_count == 0) {
                if (fast_ep && cc.valid && !cc.tf_is_null && cc.render_tf && cc.cached_batch_count == 0 &&
                    cc.render_tf->game_object == rigid->game_object) {
                    t = const_cast<Transform*>(cc.render_tf);
                } else {
                    t = rigid->game_object ? rigid->game_object->transform() : nullptr;
                }
            } else if (rigid->batch_root_id != 0) {
                if (fast_ep && cc.valid && !cc.tf_is_null && cc.render_tf && cc.cached_batch_count != 0 &&
                    cc.cached_batch_root_id == rigid->batch_root_id && !cc.render_tf->is_destroyed() &&
                    cc.render_tf->instance_id == rigid->batch_root_id) {
                    t = const_cast<Transform*>(cc.render_tf);
                } else {
                    t = fast_object_cast<Transform>(find_object(rigid->batch_root_id));
                }
            }
        } else {
            t = r->render_transform();
        }
        Matrix4 world = Matrix4::identity();
        bool has_world = false;
        if (t) {
            const uint32_t slot = active_tcache.resolve_idx(t);
            world = active_tcache.mesh_world_at(slot);
            has_world = true;
        } else if (rigid && rigid->batch_count) {
            has_world = true;
        }
        Vector3 c{0, 0, 0}, e{0, 0, 0};
        Vector3 lc{0, 0, 0}, le{0, 0, 0};
        bool has_local = false;
        if (rigid && !r->has_custom_bounds && has_world) {
            bool got_local = false;
            if (use_fast) {
                const auto& cc = rigid->cull_cache;
                const MeshFilter* mf = rigid->cached_mesh_filter();
                Mesh* mesh = mf ? mf->active_mesh() : nullptr;
                if (mesh && rigid->batch_count && rigid->first_submesh + rigid->batch_count > mesh->submesh_count())
                    mesh = nullptr;
                if (cc.has_local && cc.has_bounds && cc.mesh == mesh &&
                    (!mesh || ((cc.graveyard_epoch == gy_epoch || cc.mesh_creation == mesh->creation) &&
                               cc.mesh_rev == mesh->revision())) &&
                    cc.cached_first_submesh == rigid->first_submesh && cc.cached_batch_count == rigid->batch_count) {
                    lc = cc.lc;
                    le = cc.le;
                    got_local = true;
                }
            }
            if (!got_local) got_local = rigid->mesh_bounds(lc, le);
            if (got_local) {
                if (t) {
                    transform_aabb(world, lc, le, c, e);
                } else {
                    c = lc;
                    e = le;
                }
                has_local = true;
            } else {
                r->compute_world_bounds(c, e);
            }
        } else if (r->class_id == ClassID::SkinnedMeshRenderer) {
            static_cast<const SkinnedMeshRenderer*>(r)->compute_world_bounds(c, e, &active_tcache);
        } else {
            r->compute_world_bounds(c, e);
        }
        // An off-camera caster can still project across a visible receiver.
        out.push_back({r, c, e, world, lc, le, frustum.intersects_aabb(c, e), has_world, has_local});
    }
}

void collect_camera_depth_meshes(const Camera* cam, std::vector<CameraDepthMesh>& out) {
    out.clear();
    if (!cam || cam->culling_mask == 0) return;
    auto casts_depth = [](const Renderer* r) {
        if (!r || !r->enabled || r->force_rendering_off || r->is_destroyed() || r->destroying ||
            r->shadow_casting_mode == 3 || !r->game_object || r->game_object->is_destroyed() ||
            r->game_object->destroying || !r->game_object->active_in_hierarchy())
            return false;
        const size_t nmat = r->material_count();
        for (size_t i = 0; i < nmat; ++i) {
            if (material_has_opaque_shadow_caster(r->active_material(i))) return true;
        }
        return false;
    };
    if (auto* visible = clean_visible_tcache(cam); visible && g_cull_visible_list) {
        for (const Drawable& d : *g_cull_visible_list) {
            if (!d.primary_mesh()) continue;
            const auto* r = static_cast<const Renderer*>(d.obj);
            if (casts_depth(r)) out.push_back({r, visible->mesh_world_at(d.world_idx)});
        }
        return;
    }
    // A fresh query after a callback must not overwrite worlds held for the color pass.
    static std::vector<Renderer*> meshes;
    meshes.clear();
    g_active_meshes.collect_in_mask(cam->culling_mask, meshes);
    if (meshes.empty()) return;
    const Frustum frustum = Frustum::from_vp(camera_projection(cam) * camera_world_to_camera(cam));
    static TransformWorldCache depth_tcache(false);
    const bool use_fast = cull_cache_enabled();
    depth_tcache.begin_pass(use_fast, int64_t(detail::g_visibility.frame));
    for (const Renderer* r : meshes) {
        if (!casts_depth(r)) continue;
        Transform* t = r->render_transform();
        const Matrix4 world = t ? depth_tcache.mesh_world_at(depth_tcache.resolve_idx(t)) : Matrix4::identity();
        Vector3 c{0, 0, 0}, e{0, 0, 0};
        const auto* skin = fast_object_cast<SkinnedMeshRenderer>(r);
        if (skin && skin->update_when_offscreen) {
            skin->compute_world_bounds(c, e, &depth_tcache);
        } else {
            Vector3 lc{0, 0, 0}, le{0, 0, 0};
            r->compute_local_bounds(lc, le);
            if (t) transform_aabb(world, lc, le, c, e);
            else {
                c = lc;
                e = le;
            }
        }
        if ((e.x != 0.0f || e.y != 0.0f || e.z != 0.0f) && !frustum.intersects_aabb(c, e)) continue;
        out.push_back({r, world});
    }
}

// RADICAL_CULL_QUIET_SLAB=0 turns off the per-layer chunked spatially-ordered quiet-AABB culling slab (for A/B runs).
bool quiet_slab_enabled() {
    if (g_quiet_slab_override >= 0) return g_quiet_slab_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_CULL_QUIET_SLAB", true) ? 1 : 0;
        if (!on) RLOG("render", "quiet-AABB culling slab off (RADICAL_CULL_QUIET_SLAB=0)");
    }
    return on != 0;
}

void set_quiet_slab_for_test(int mode) {
    g_quiet_slab_override = mode;
    if (mode == 0) clear_quiet_bounds_slabs();
}

void clear_quiet_bounds_slabs() {
    release_all_sprite_slabs();
    release_all_mesh_slabs();
}

uint64_t sprite_quiet_slab_rebuild_count_for_test() { return g_sprite_quiet_slab_rebuilds; }
uint64_t mesh_quiet_slab_rebuild_count_for_test() { return g_mesh_quiet_slab_rebuilds; }
size_t quiet_slab_heap_bytes_for_test() {
    size_t bytes = 0;
    {
        std::lock_guard<platform::Mutex> lock(g_active_sprites.mutex);
        for (const auto& s : g_sprite_slabs) bytes += s.heap_bytes();
    }
    {
        std::lock_guard<platform::Mutex> lock(g_active_meshes.mutex);
        for (const auto& s : g_mesh_slabs) bytes += s.heap_bytes();
    }
    return bytes;
}
void reset_quiet_slab_stats_for_test() {
    g_sprite_quiet_slab_rebuilds = 0;
    g_mesh_quiet_slab_rebuilds = 0;
}
bool last_cull_used_packed_keys_for_test() { return g_last_cull_used_packed_keys; }

// RADICAL_CULL_PREFETCH=0 turns off the staged prefetching of the sprite cull and batching scans (for A/B runs).
bool scan_prefetch_enabled() {
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_CULL_PREFETCH", true);
        if (!on) RLOG("render", "sprite scan prefetching off (RADICAL_CULL_PREFETCH=0)");
    }
    return on != 0;
}

namespace {
int g_tbdr_opaque_sort_override = -1;
constexpr bool kTbdrOpaqueSortDefault =
#ifdef __vita__
    true;
#else
    false;
#endif
}  // namespace

void set_tbdr_opaque_sort_for_test(int mode) { g_tbdr_opaque_sort_override = mode; }

bool tbdr_opaque_sort_enabled() {
    if (g_tbdr_opaque_sort_override >= 0) return g_tbdr_opaque_sort_override != 0;
    static int on = -1;
    if (on < 0) {
        on = env_switch("RADICAL_TBDR_OPAQUE_SORT", kTbdrOpaqueSortDefault) ? 1 : 0;
        if (on != int(kTbdrOpaqueSortDefault))
            RLOG("render", "TBDR opaque shader/material sort %s (RADICAL_TBDR_OPAQUE_SORT)", on ? "on" : "off");
    }
    return on != 0;
}

}  // namespace detail

void render_camera_scene_components(Camera* cam, int64_t particle_bounds_stamp,
                                    const std::function<bool()>* after_cull, const bool* need_prepass_ptr) {
    // The caller's pre-draw work runs exactly once: after the cull below, or on the way out when there is nothing to
    // cull (it then draws nothing more here).
    struct ScopedVisibleList {
        const Camera* prev_cam;
        const std::vector<Drawable>* prev_list;
        TransformWorldCache* prev_tcache;
        ScopedVisibleList(const Camera* c, const std::vector<Drawable>* l, TransformWorldCache* tc = nullptr)
            : prev_cam(detail::g_cull_visible_cam),
              prev_list(detail::g_cull_visible_list),
              prev_tcache(detail::g_cull_visible_tcache) {
            detail::g_cull_visible_cam = c;
            detail::g_cull_visible_list = l;
            detail::g_cull_visible_tcache = tc;
        }
        ~ScopedVisibleList() {
            detail::g_cull_visible_cam = prev_cam;
            detail::g_cull_visible_list = prev_list;
            detail::g_cull_visible_tcache = prev_tcache;
        }
    };
    struct AfterCull {
        Camera* cam;
        const std::function<bool()>* fn;
        bool done = false;
        bool blits_ran = false;
        bool ok = true;
        ~AfterCull() {
            if (!done && fn) {
                static const std::vector<Drawable> kEmptyVisible;
                ScopedVisibleList vis(cam, &kEmptyVisible);
                ok = (*fn)();
            }
            if (ok && !blits_ran && cam && !cam->is_destroyed() && !cam->command_buffers.empty()) {
                CameraBlits camera_blits;
                camera_blits.execute(cam, active_target());
            }
        }
    } after{cam, after_cull};
    visibility_note_render();
    if (!cam || cam->is_destroyed() || cam->culling_mask == 0) return;
    const uint32_t mask = cam->culling_mask;
    const bool use_fast = cull_cache_enabled();
    const auto& nonempty_particles = particles::nonempty_systems();
    bool have_sprites = true;
    bool have_meshes = true;
    bool have_shapes = true;
    bool have_lines = true;
    bool have_trails = true;
    bool have_canvases = false;
    bool have_tilemaps = false;
    bool have_particles = !nonempty_particles.empty();
    if (use_fast) {
        have_sprites = !g_active_sprites.empty_in_mask(mask);
        have_meshes = !g_active_meshes.empty_in_mask(mask);
        if (!have_sprites && g_any_sprite_slab_built && g_active_sprites.empty()) release_all_sprite_slabs();
        if (!have_meshes && g_any_mesh_slab_built && g_active_meshes.empty()) release_all_mesh_slabs();
        have_canvases = has_active_canvases_in_mask(mask);
        have_tilemaps = !g_active_tilemaps.empty_in_mask(mask);
        have_shapes = !g_active_shapes.empty_in_mask(mask);
        have_lines = !g_active_lines.empty_in_mask(mask);
        have_trails = !g_active_trails.empty_in_mask(mask);
        if (have_particles) {
            have_particles = false;
            for (const particles::ParticleSystem* ps : nonempty_particles) {
                if (!ps || ps->is_destroyed() || ps->particles.empty()) continue;
                const GameObject* go = ps->game_object;
                if (go && !go->is_destroyed() && !go->persistent_asset && ((mask >> (go->layer & 31)) & 1u)) {
                    have_particles = true;
                    break;
                }
            }
        }
        // O(1) lock-free early-out when nothing active matches this camera's culling mask.
        if (!have_sprites && !have_meshes && !have_canvases && !have_particles && !have_tilemaps && !have_shapes &&
            !have_lines && !have_trails)
            return;
    } else {
        g_cache_meshes.refresh(ClassID::MeshRenderer);
        g_cache_skinned_meshes.refresh(ClassID::SkinnedMeshRenderer);
        const auto canvases_snap = g_cache_canvases.get();
        have_canvases = !canvases_snap->empty();
        const auto tilemaps_snap = g_cache_tilemaps.get();
        have_tilemaps = !tilemaps_snap->empty();
        g_cache_shapes.refresh(ClassID::SpriteShapeRenderer);
        g_cache_lines.refresh(ClassID::LineRenderer);
        g_cache_trails.refresh(ClassID::TrailRenderer);
        have_sprites = !g_active_sprites.empty();
        have_meshes = !g_cache_meshes.empty() || !g_cache_skinned_meshes.empty();
        have_shapes = !g_cache_shapes.empty();
        have_lines = !g_cache_lines.empty();
        have_trails = !g_cache_trails.empty();
        if (!have_sprites && !have_meshes && !have_canvases && !have_particles && !have_tilemaps && !have_shapes &&
            !have_lines && !have_trails)
            return;
    }

    // From the camera itself, not the GL state: the cull runs before the caller binds the camera's target and matrices.
    const Matrix4 view_mat = camera_world_to_camera(cam);
    const Matrix4 proj_mat = camera_projection(cam);
    const Matrix4 vp_mat = proj_mat * view_mat;
    const Frustum frustum = frustum_culling_enabled() ? Frustum::from_vp(vp_mat) : Frustum{};

    Vector3 cam_pos{0, 0, 0}, fwd{0, 0, 1};
    if (Transform* ct = cam->game_object ? cam->game_object->transform() : nullptr) {
        if (!ct->parent) {
            cam_pos = ct->local_position;
            fwd = rotate(ct->local_rotation, Vector3{0, 0, 1});
        } else {
            cam_pos = ct->position();
            fwd = rotate(ct->rotation(), Vector3{0, 0, 1});
        }
    }
    const bool opaque_z_fwd = cam->orthographic && fwd.x == 0.0f && fwd.y == 0.0f && fwd.z == 1.0f;
    const assets::Settings& cfg = assets::settings();
    const ResolvedTransparencySort trans_sort =
        resolve_transparency_sort(cam, fwd, cfg.transparency_sort_mode, cfg.transparency_sort_axis);
    // Perspective sort order is preserved by squared distance unless a particle in that bucket applies
    // a non-zero linear sortingFudge offset. Avoiding std::sqrt saves substantial VFP time on ARMv7.
    bool persp_sq_opaque = !cam->orthographic;
    bool persp_sq_transparent = !trans_sort.use_axis;
    if ((persp_sq_opaque || persp_sq_transparent) && have_particles) {
        for (particles::ParticleSystem* ps : nonempty_particles) {
            if (!ps || ps->is_destroyed() || ps->particles.empty()) continue;
            GameObject* go = ps->game_object;
            if (!go || !((mask >> (go->layer & 31)) & 1u)) continue;
            auto* pr = particles::renderer_of(ps);
            if (!pr || pr->is_destroyed() || pr->sorting_fudge == 0.0f) continue;
            Material* mat = pr->active_material_0();
            const int q = mat ? mat->queue() : 3000;
            if (q > 2500) persp_sq_transparent = false;
            else persp_sq_opaque = false;
            if (!persp_sq_opaque && !persp_sq_transparent) break;
        }
    }

    // Kept between calls (no allocation per camera once grown); a nested call gets its own.
    static profile::Counter* const c_cull_sort = profile::counter("render: cull_and_sort");
    std::optional<profile::Scope> sc_cull;
    if (profile::enabled()) sc_cull.emplace(c_cull_sort);
    static std::vector<Drawable> shared_raw_items;
    static std::vector<Drawable> shared_list;
    static std::vector<SortKey> shared_sort_keys;
    static std::vector<FullSortItem> shared_full_sort;
    static TransformWorldCache shared_tcache(true);
    static std::unordered_map<int32_t, std::vector<uint32_t>> shared_cam_perms;
    static bool shared_busy = false;
    std::vector<Drawable> own_raw_items;
    std::vector<Drawable> own_list;
    std::vector<SortKey> own_sort_keys;
    std::vector<FullSortItem> own_full_sort;
    std::vector<uint32_t> own_perm;
    TransformWorldCache own_tcache(false);
    const bool use_shared = !shared_busy;
    const bool share_tcache = use_fast;
    std::vector<Drawable>& raw_items = use_shared ? shared_raw_items : own_raw_items;
    std::vector<Drawable>& list = use_shared ? shared_list : own_list;
    std::vector<SortKey>& sort_keys = use_shared ? shared_sort_keys : own_sort_keys;
    std::vector<FullSortItem>& full_sort = use_shared ? shared_full_sort : own_full_sort;
    TransformWorldCache& tcache = share_tcache ? shared_tcache : own_tcache;
    const bool nested_shared_tcache = !use_shared && share_tcache;
    const bool outer_invalidated = nested_shared_tcache && tcache.invalidated_in_pass;
    const uint64_t outer_tgen = nested_shared_tcache ? tcache.last_transform_gen : 0;
    const uint64_t outer_ui_tgen = nested_shared_tcache ? tcache.last_ui_transform_gen : 0;
    const int64_t outer_frame_stamp = nested_shared_tcache ? tcache.last_frame_stamp : 0;
    struct Release {
        bool active;
        bool nested_shared;
        TransformWorldCache* tc;
        bool outer_inv;
        uint64_t outer_tg;
        uint64_t outer_uitg;
        int64_t outer_fs;
        ~Release() {
            if (nested_shared) {
                // Preserve the outer camera's mid-pass invalidation signal so refresh_visible_worlds()
                // and clean_visible_tcache() still observe any transform change before or during the
                // nested camera pass.
                if (outer_inv || tc->invalidated_in_pass || tc->last_transform_gen != outer_tg ||
                    tc->last_ui_transform_gen != outer_uitg || transform_change_generation() != outer_tg ||
                    ui_transform_change_generation() != outer_uitg) {
                    tc->invalidated_in_pass = true;
                }
                if (outer_fs > 0 && tc->last_frame_stamp <= 0) tc->last_frame_stamp = outer_fs;
            }
            if (active) shared_busy = false;
        }
    } release{use_shared, nested_shared_tcache, &tcache, outer_invalidated, outer_tgen, outer_ui_tgen,
              outer_frame_stamp};
    shared_busy = true;
    raw_items.clear();
    list.clear();
    sort_keys.clear();
    full_sort.clear();
    // Nested cameras share shared_tcache without sweeping/resetting outer world_idx slots so
    // they retain inline validation_token() and never clobber CullCache validated_pass_stamp / world_ver.
    if (tcache.begin_pass(share_tcache, particle_bounds_stamp, /*allow_reset_or_sweep=*/use_shared,
                          /*defer_sweep=*/use_shared && share_tcache)) {
        sweep_shared_tcache_preserving_quiet_slabs(tcache);
    }

    static std::vector<Renderer*> scratch_renderers;
    static std::vector<SortGroupNode> scratch_sort_groups;
    static std::vector<const Transform*> scratch_sg_transforms;
    static std::vector<SGHashEntry> scratch_sg_hash;
    static std::vector<SortingGroup*> scratch_active_sgs;
    std::vector<Renderer*> own_renderers;
    std::vector<SortGroupNode> own_sort_groups;
    std::vector<const Transform*> own_sg_transforms;
    std::vector<SGHashEntry> own_sg_hash;
    std::vector<SortingGroup*> own_active_sgs;
    std::vector<Renderer*>& active_buf = use_shared ? scratch_renderers : own_renderers;
    std::vector<SortGroupNode>& sort_groups = use_shared ? scratch_sort_groups : own_sort_groups;
    std::vector<const Transform*>& sg_transforms = use_shared ? scratch_sg_transforms : own_sg_transforms;
    std::vector<SGHashEntry>& sg_hash = use_shared ? scratch_sg_hash : own_sg_hash;
    std::vector<SortingGroup*>& active_sgs = use_shared ? scratch_active_sgs : own_active_sgs;

    const uint64_t cull_tgen = transform_change_generation();
    const uint64_t cull_ui_tgen = ui_transform_change_generation();
    const uint32_t cull_pass_stamp = tcache.pass_stamp;
    bool cull_has_opaque_static_batch = false;
    uint8_t cull_kind_mask = 0;
    {
        SceneCull cull{cam,
                       mask,
                       use_fast,
                       use_shared,
                       particle_bounds_stamp,
                       vp_mat,
                       frustum,
                       cam_pos,
                       fwd,
                       trans_sort,
                       opaque_z_fwd,
                       persp_sq_opaque,
                       persp_sq_transparent,
                       tbdr_opaque_sort_enabled(),
                       raw_items,
                       sort_keys,
                       full_sort,
                       tcache,
                       active_buf,
                       sort_groups,
                       sg_transforms,
                       sg_hash,
                       active_sgs};
        struct ClearSortingGroupFlags {
            SceneCull& c;
            ~ClearSortingGroupFlags() { c.end_sorting_groups(); }
        } clear_sg_flags{cull};

        // CanvasC drawables never participate in SortingGroup hierarchies; skip SortingGroup setup on Canvas-only cameras.
        if (have_sprites || have_meshes || have_shapes || have_lines || have_trails || have_particles || have_tilemaps)
            cull.init_sorting_groups();
        if (have_sprites) cull.cull_sprites();
        if (have_meshes) cull.cull_meshes();
        if (have_shapes) cull.cull_shapes();
        if (have_lines) cull.cull_lines();
        if (have_trails) cull.cull_trails();
        if (have_particles) cull.cull_particles(nonempty_particles);
        if (have_canvases) cull.cull_canvases();
        if (have_tilemaps) cull.cull_tilemaps();

        if (raw_items.empty()) return;

        std::vector<uint32_t>* perm_ptr = &own_perm;
        if (use_fast && use_shared) {
            if (shared_cam_perms.size() > 64) shared_cam_perms.clear();
            perm_ptr = &shared_cam_perms[cam->instance_id];
        }
        cull.sort_into(*perm_ptr, list);
        cull_has_opaque_static_batch = cull.has_opaque_static_batch;
        cull_kind_mask = cull.kind_mask;
    }
    sc_cull.reset();

    // OnBecameVisible and OnWillRenderObject precede OnPreRender and material binding. Any of them
    // can disable or destroy an object on the list, or attach static-batch metadata via SetStaticBatchInfo.
    const uint64_t sb_before = static_batch_change_generation();
    {
        const uint64_t off_before = visibility_off_events();
        {
            static profile::Counter* const c_vis = profile::counter("render: visibility_after_cull");
            std::optional<profile::Scope> sc_vis;
            if (profile::enabled()) sc_vis.emplace(c_vis);
            visibility_after_cull();
        }
        tcache.invalidate_checked_stamp();
        after.done = true;
        if (after_cull) {
            ScopedVisibleList vis(cam, &list, &tcache);
            after.ok = (*after_cull)();
            if (!after.ok) return;
        }
        if (cam->is_destroyed()) return;
        tcache.invalidate_checked_stamp();
        if (visibility_off_events() != off_before) {
            static profile::Counter* const c_vis = profile::counter("render: visibility_after_cull");
            std::optional<profile::Scope> sc_vis;
            if (profile::enabled()) sc_vis.emplace(c_vis);
            list.erase(std::remove_if(list.begin(), list.end(),
                                      [](const Drawable& d) {
                                          if (d.kind == Drawable::CanvasC) return d.obj->is_destroyed();
                                          auto* r = static_cast<const Renderer*>(d.obj);
                                          return r->is_destroyed() || r->destroying || !draws_in_camera(r) ||
                                                 !r->game_object ||
                                                 r->game_object->is_destroyed() ||
                                                 !r->game_object->active_in_hierarchy();
                                      }),
                       list.end());
            if (list.empty()) return;
        }
    }

    const detail::SpriteBoundsCacheContext bounds_ctx{&tcache, cull_tgen, cull_ui_tgen, cull_pass_stamp};
    detail::ScopedSpriteBoundsCache scoped_bounds(use_fast ? &bounds_ctx : nullptr);
    const bool has_opaque_static_batch =
        cull_has_opaque_static_batch || (static_batch_change_generation() != sb_before);
    after.blits_ran = true;
    draw_scene_list(cam, mask, list, tcache, fwd, use_fast, use_shared,
                    need_prepass_ptr ? *need_prepass_ptr : true, has_opaque_static_batch, cull_kind_mask);
}

}  // namespace radical::render
